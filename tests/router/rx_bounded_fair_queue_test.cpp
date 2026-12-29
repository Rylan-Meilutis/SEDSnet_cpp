// Port of upstream src/tests/bounded_fair_queue_tests.rs.
#include <gtest/gtest.h>

#include <array>
#include <string>
#include <vector>

#include "reliable_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]`.
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;

SharedSlice<uint8_t> filled(size_t n, uint8_t value) { return SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(n, value)); }

RouterItem packed_of(const Packet& packet) {
    return RouterItem::from_packed(shared_bytes::convert<SharedBytes>(wire_format::pack_packet(packet)));
}

RouterRxItem rx(RouterItem data) { return RouterRxItem{std::nullopt, std::move(data), 0}; }

TxQueued tx_item(RouterItem data) {
    return TxQueued{TX_DISPOSABLE, RouterTxItem(RouterTxItem::Broadcast{std::move(data)}), true, 0,
                    QueuedDelivery::Untracked, 0, 0, 0};
}

/// `order.into_iter().chain(repeat_n("FAST", 32))`.
std::vector<std::string> with_fast_tail(const std::array<const char*, 3>& order) {
    std::vector<std::string> out(order.begin(), order.end());
    for (int i = 0; i < 32; ++i) out.emplace_back("FAST");
    return out;
}

std::array<const char*, 3> order_for(bool slow_last) {
    return slow_last ? std::array<const char*, 3>{"FAST", "FAST", "SLOW"}
                     : std::array<const char*, 3>{"SLOW", "FAST", "FAST"};
}

std::unique_ptr<Clock> zero() { return sedsnet::test::reliable::zero_clock(); }

TEST(RxBoundedFairQueue, SmallCanonicalReportsSurviveFastSendersFixedRingBursts) {
    auto ep_r = config::register_endpoint("ROUTER_SMALL_QUEUE_DEST", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "ROUTER_SMALL_QUEUE_REPORT", "", MessageElement::Static(4, MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    for (bool tx : {false, true}) {
        for (bool slow_last : {false, true}) {
            auto node = Router::new_with_clock(RouterConfig{}, zero());
            auto make = [&](const std::string& sender) {
                auto packet = Packet::make(ty, eps, sender, 1, filled(4, 1));
                if (packet.is_err()) std::abort();
                return packed_of(packet.value());
            };
            auto st = node->state.lock();
            st->memory.max_queue_budget = SIZE_MAX;
            if (tx) {
                st->transmit_queue = BoundedDeque<TxQueued>::make(8192, 3 * rust_size::TX_QUEUED, 1.0);
            } else {
                st->received_queue = BoundedDeque<RouterRxItem>::make(8192, 3 * rust_size::ROUTER_RX_ITEM, 1.0);
            }
            for (const std::string& sender : with_fast_tail(order_for(slow_last))) {
                if (tx) {
                    ASSERT_TRUE(st->push_transmit(tx_item(make(sender))).is_ok());
                } else {
                    ASSERT_TRUE(st->push_received(rx(make(sender))).is_ok());
                }
            }
            const uint32_t slow = wire_format::source_address_for_sender("SLOW");
            bool retained = false;
            if (tx) {
                for (const TxQueued& item : st->transmit_queue.iter()) {
                    retained = retained || RouterInner::tx_bulk_owner(item) == std::optional<uint32_t>(slow);
                }
            } else {
                for (const RouterRxItem& item : st->received_queue.iter()) {
                    retained = retained ||
                               RouterInner::fair_bulk_owner(item.data, item.priority) == std::optional<uint32_t>(slow);
                }
            }
            EXPECT_TRUE(retained) << "small report was displaced: tx=" << tx << ", slow_last=" << slow_last;
        }
    }
}

TEST(RxBoundedFairQueue, SlowStreamSurvivesSameBoardFastStreamBursts) {
    auto ep_r = config::register_endpoint("ROUTER_STREAM_QUEUE_DEST", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "ROUTER_STREAM_QUEUE_FAST", "", MessageElement::Static(64, MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto slow_r = config::register_data_type_with_description(
        "ROUTER_STREAM_QUEUE_SLOW", "", MessageElement::Static(64, MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(slow_r.is_ok());
    const DataType slow_ty = slow_r.value();
    for (int mode = 0; mode < 3; ++mode) {
        for (bool tx : {false, true}) {
            for (bool slow_last : {false, true}) {
                auto node = Router::new_with_clock(RouterConfig{}, zero());
                auto make = [&](const std::string& sender) {
                    auto packet = Packet::make(sender == "SLOW" ? slow_ty : ty, eps, "SAME_BOARD", 1, filled(64, 1));
                    if (packet.is_err()) std::abort();
                    if (mode == 1) return RouterItem::from_packet(std::move(packet).value());
                    return packed_of(packet.value());
                };
                auto st = node->state.lock();
                st->memory.max_queue_budget = SIZE_MAX;
                if (mode == 0) {
                    if (tx) {
                        st->transmit_queue = BoundedDeque<TxQueued>::make(8192, 3 * rust_size::TX_QUEUED, 1.0);
                    } else {
                        st->received_queue =
                            BoundedDeque<RouterRxItem>::make(8192, 3 * rust_size::ROUTER_RX_ITEM, 1.0);
                    }
                } else if (mode == 1) {
                    const size_t cost =
                        tx ? tx_item(make("SLOW")).byte_cost() + 2 * tx_item(make("FAST")).byte_cost()
                           : rx(make("SLOW")).byte_cost() + 2 * rx(make("FAST")).byte_cost();
                    if (tx) {
                        st->transmit_queue = BoundedDeque<TxQueued>::make(cost, cost, 2.0);
                    } else {
                        st->received_queue = BoundedDeque<RouterRxItem>::make(cost, cost, 2.0);
                    }
                }
                const std::vector<std::string> senders = with_fast_tail(order_for(slow_last));
                for (size_t index = 0; index < senders.size(); ++index) {
                    if (mode == 2 && index == 3) st->memory.max_queue_budget = st->shared_queue_bytes_used();
                    if (tx) {
                        ASSERT_TRUE(st->push_transmit(tx_item(make(senders[index]))).is_ok());
                    } else {
                        ASSERT_TRUE(st->push_received(rx(make(senders[index]))).is_ok());
                    }
                }
                auto is_slow = [&](const RouterItem& data) {
                    if (const Packet* p = data.as_packet()) return p->data_type() == slow_ty;
                    return wire_format::scheduling_type(data.as_packed()->span()) == std::optional<DataType>(slow_ty);
                };
                bool retained = false;
                if (tx) {
                    for (const TxQueued& item : st->transmit_queue.iter()) {
                        const RouterItem* data = nullptr;
                        if (const auto* b = item.item.as_broadcast()) {
                            data = &b->data;
                        } else if (const auto* s = item.item.as_to_side()) {
                            data = &s->data;
                        }
                        retained = retained || (data != nullptr && is_slow(*data));
                    }
                } else {
                    for (const RouterRxItem& item : st->received_queue.iter()) retained = retained || is_slow(item.data);
                }
                EXPECT_TRUE(retained) << "slow stream displaced: mode=" << mode << ", tx=" << tx
                                      << ", slow_last=" << slow_last;
            }
        }
    }
}

TEST(RxBoundedFairQueue, FastProducerPreservesSlowReportsAtEachQueueBoundary) {
    auto ep_r = config::register_endpoint("QUEUE_FAIR_DEST", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "QUEUE_FAIR_REPORT", "", MessageElement::Static(64, MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    for (int mode = 0; mode < 3; ++mode) {
        for (bool tx : {false, true}) {
            for (bool slow_last : {false, true}) {
                for (const char* next_sender : {"FAST", "NEW_SLOW"}) {
                    auto router = Router::new_with_clock(RouterConfig{}, zero());
                    auto make = [&](const std::string& sender) {
                        auto packet = Packet::make(ty, eps, sender, 1, filled(64, 1));
                        if (packet.is_err()) std::abort();
                        return RouterItem::from_packet(std::move(packet).value());
                    };
                    const auto order = order_for(slow_last);
                    auto st = router->state.lock();
                    st->memory.max_queue_budget = SIZE_MAX;
                    size_t cost = 0;
                    for (const char* s : order) cost += tx ? tx_item(make(s)).byte_cost() : rx(make(s)).byte_cost();
                    if (mode == 0) {
                        if (tx) {
                            st->transmit_queue = BoundedDeque<TxQueued>::make(cost, cost, 2.0);
                        } else {
                            st->received_queue = BoundedDeque<RouterRxItem>::make(cost, cost, 2.0);
                        }
                    } else if (mode == 1) {
                        if (tx) {
                            st->transmit_queue = BoundedDeque<TxQueued>::make(cost * 10, 3 * rust_size::TX_QUEUED, 1.0);
                        } else {
                            st->received_queue =
                                BoundedDeque<RouterRxItem>::make(cost * 10, 3 * rust_size::ROUTER_RX_ITEM, 1.0);
                        }
                    }
                    for (const char* sender : order) {
                        if (tx) {
                            ASSERT_TRUE(st->push_transmit(tx_item(make(sender))).is_ok());
                        } else {
                            ASSERT_TRUE(st->push_received(rx(make(sender))).is_ok());
                        }
                    }
                    if (mode == 2) st->memory.max_queue_budget = st->shared_queue_bytes_used();
                    const Result<void> admitted =
                        tx ? st->push_transmit(tx_item(make(next_sender))) : st->push_received(rx(make(next_sender)));
                    ASSERT_TRUE(admitted.is_ok())
                        << "admit error " << admitted.error().to_string() << ": mode=" << mode << " tx=" << tx
                        << " slow_last=" << slow_last << " incoming=" << next_sender;
                    const uint32_t slow = wire_format::source_address_for_sender("SLOW");
                    bool retained = false;
                    if (tx) {
                        for (const TxQueued& item : st->transmit_queue.iter()) {
                            retained = retained || RouterInner::tx_bulk_owner(item) == std::optional<uint32_t>(slow);
                        }
                    } else {
                        for (const RouterRxItem& item : st->received_queue.iter()) {
                            retained = retained || RouterInner::fair_bulk_owner(item.data, item.priority) ==
                                                       std::optional<uint32_t>(slow);
                        }
                    }
                    EXPECT_TRUE(retained) << "slow report evicted: mode=" << mode << " tx=" << tx
                                          << " slow_last=" << slow_last << " incoming=" << next_sender;
                }
            }
        }
    }
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
