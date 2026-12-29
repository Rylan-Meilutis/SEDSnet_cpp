// Port of upstream src/tests/relay_legacy_contracts/bounded_fair_queue_tests.rs:
// a fast producer cannot displace slow reports from relay queues (a
// relay_legacy_contracts.rs submodule, gated on `std`).
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::rust_size::ROUTER_RX_ITEM;
using router::rust_size::TX_QUEUED;

DataEndpoint endpoint(const char* name) {
    auto reg = config::register_endpoint(name, false);
    if (reg.is_err()) std::abort();
    return reg.value();
}

DataType u8_type(const char* name, size_t len, DataEndpoint ep) {
    auto reg = config::register_data_type_with_description(
        name, "", MessageElement::Static(len, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 0);
    if (reg.is_err()) std::abort();
    return reg.value();
}

Packet make_packet(DataType ty, DataEndpoint ep, std::string_view sender, size_t len) {
    auto p = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, 1, filled(len, 1));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

RouterItem packed(const Packet& p) {
    return RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(p)));
}

RouterRxItem rx(RouterItem data) { return RouterRxItem{0, std::move(data), 0}; }
RelayTxItem tx_item(RouterItem data) { return RelayTxItem{std::nullopt, 1, std::move(data), 0, 0}; }

/// `order.into_iter().chain(core::iter::repeat_n("FAST", 32))`.
std::vector<std::string_view> with_fast_burst(const std::array<std::string_view, 3>& order) {
    std::vector<std::string_view> out(order.begin(), order.end());
    out.insert(out.end(), 32, "FAST");
    return out;
}

std::array<std::string_view, 3> order_for(bool slow_last) {
    if (slow_last) return {"FAST", "FAST", "SLOW"};
    return {"SLOW", "FAST", "FAST"};
}

}  // namespace

TEST(RelayBoundedFairQueue, SmallCanonicalReportsSurviveFastSendersFixedRingBursts) {
    const DataEndpoint ep = endpoint("RELAY_SMALL_QUEUE_DEST");
    const DataType ty = u8_type("RELAY_SMALL_QUEUE_REPORT", 4, ep);
    for (bool tx : {false, true}) {
        for (bool slow_last : {false, true}) {
            Relay node(router::make_fn_clock([] { return uint64_t{0}; }));
            auto make = [&](std::string_view sender) { return packed(make_packet(ty, ep, sender, 4)); };
            auto st = node.core.state.lock();
            st->memory.max_queue_budget = std::numeric_limits<size_t>::max();
            if (tx) {
                st->transmit_queue = BoundedDeque<TxQueued>::make(8192, 3 * TX_QUEUED, 1.0);
            } else {
                st->received_queue = BoundedDeque<RouterRxItem>::make(8192, 3 * ROUTER_RX_ITEM, 1.0);
            }
            for (auto sender : with_fast_burst(order_for(slow_last))) {
                if (tx) {
                    ASSERT_TRUE(push_tx(*st, tx_item(make(sender))).is_ok());
                } else {
                    ASSERT_TRUE(push_rx(*st, rx(make(sender))).is_ok());
                }
            }
            const uint32_t slow = wire_format::source_address_for_sender("SLOW");
            bool retained = false;
            if (tx) {
                for (const auto& item : st->transmit_queue.iter()) {
                    retained = retained || RouterInner::fair_bulk_owner(queued_data(item), item.priority) == slow;
                }
            } else {
                for (const auto& item : st->received_queue.iter()) {
                    retained = retained || RouterInner::fair_bulk_owner(item.data, item.priority) == slow;
                }
            }
            EXPECT_TRUE(retained) << "small report was displaced: tx=" << tx << ", slow_last=" << slow_last;
        }
    }
}

TEST(RelayBoundedFairQueue, SlowStreamSurvivesSameBoardFastStreamBursts) {
    const DataEndpoint ep = endpoint("RELAY_STREAM_QUEUE_DEST");
    const DataType ty = u8_type("RELAY_STREAM_QUEUE_FAST", 64, ep);
    const DataType slow_ty = u8_type("RELAY_STREAM_QUEUE_SLOW", 64, ep);
    for (int mode = 0; mode < 3; ++mode) {
        for (bool tx : {false, true}) {
            for (bool slow_last : {false, true}) {
                Relay node(router::make_fn_clock([] { return uint64_t{0}; }));
                auto make = [&](std::string_view sender) {
                    Packet p = make_packet(sender == "SLOW" ? slow_ty : ty, ep, "SAME_BOARD", 64);
                    return mode == 1 ? RouterItem::from_packet(std::move(p)) : packed(p);
                };
                auto st = node.core.state.lock();
                st->memory.max_queue_budget = std::numeric_limits<size_t>::max();
                if (mode == 0) {
                    if (tx) {
                        st->transmit_queue = BoundedDeque<TxQueued>::make(8192, 3 * TX_QUEUED, 1.0);
                    } else {
                        st->received_queue = BoundedDeque<RouterRxItem>::make(8192, 3 * ROUTER_RX_ITEM, 1.0);
                    }
                } else if (mode == 1) {
                    const size_t cost = tx ? tx_item(make("SLOW")).byte_cost() + 2 * tx_item(make("FAST")).byte_cost()
                                           : rx(make("SLOW")).byte_cost() + 2 * rx(make("FAST")).byte_cost();
                    if (tx) {
                        st->transmit_queue = BoundedDeque<TxQueued>::make(cost, cost, 2.0);
                    } else {
                        st->received_queue = BoundedDeque<RouterRxItem>::make(cost, cost, 2.0);
                    }
                }
                size_t index = 0;
                for (auto sender : with_fast_burst(order_for(slow_last))) {
                    if (mode == 2 && index == 3) {
                        st->memory.max_queue_budget = st->shared_queue_bytes_used();
                    }
                    if (tx) {
                        ASSERT_TRUE(push_tx(*st, tx_item(make(sender))).is_ok());
                    } else {
                        ASSERT_TRUE(push_rx(*st, rx(make(sender))).is_ok());
                    }
                    ++index;
                }
                auto is_slow = [&](const RouterItem& data) {
                    if (const Packet* p = data.as_packet()) return p->data_type() == slow_ty;
                    return wire_format::scheduling_type(data.as_packed()->span()) == slow_ty;
                };
                bool retained = false;
                if (tx) {
                    for (const auto& item : st->transmit_queue.iter()) retained = retained || is_slow(queued_data(item));
                } else {
                    for (const auto& item : st->received_queue.iter()) retained = retained || is_slow(item.data);
                }
                EXPECT_TRUE(retained) << "slow stream displaced: mode=" << mode << ", tx=" << tx
                                      << ", slow_last=" << slow_last;
            }
        }
    }
}

TEST(RelayBoundedFairQueue, FastProducerPreservesSlowReportsAtEachQueueBoundary) {
    const DataEndpoint ep = endpoint("RELAY_QUEUE_FAIR_DEST");
    const DataType ty = u8_type("RELAY_QUEUE_FAIR_REPORT", 64, ep);
    for (int mode = 0; mode < 3; ++mode) {
        for (bool tx : {false, true}) {
            for (bool slow_last : {false, true}) {
                for (std::string_view next_sender : {"FAST", "NEW_SLOW"}) {
                    Relay relay_router(router::make_fn_clock([] { return uint64_t{0}; }));
                    auto make = [&](std::string_view sender) {
                        return RouterItem::from_packet(make_packet(ty, ep, sender, 64));
                    };
                    const auto order = order_for(slow_last);
                    auto st = relay_router.core.state.lock();
                    st->memory.max_queue_budget = std::numeric_limits<size_t>::max();
                    size_t cost = 0;
                    for (auto s : order) cost += tx ? tx_item(make(s)).byte_cost() : rx(make(s)).byte_cost();
                    if (mode == 0) {
                        if (tx) {
                            st->transmit_queue = BoundedDeque<TxQueued>::make(cost, cost, 2.0);
                        } else {
                            st->received_queue = BoundedDeque<RouterRxItem>::make(cost, cost, 2.0);
                        }
                    } else if (mode == 1) {
                        if (tx) {
                            st->transmit_queue = BoundedDeque<TxQueued>::make(cost * 10, 3 * TX_QUEUED, 1.0);
                        } else {
                            st->received_queue = BoundedDeque<RouterRxItem>::make(cost * 10, 3 * ROUTER_RX_ITEM, 1.0);
                        }
                    }
                    for (auto sender : order) {
                        if (tx) {
                            ASSERT_TRUE(push_tx(*st, tx_item(make(sender))).is_ok());
                        } else {
                            ASSERT_TRUE(push_rx(*st, rx(make(sender))).is_ok());
                        }
                    }
                    if (mode == 2) {
                        st->memory.max_queue_budget = st->shared_queue_bytes_used();
                    }
                    auto admitted = tx ? push_tx(*st, tx_item(make(next_sender))) : push_rx(*st, rx(make(next_sender)));
                    ASSERT_TRUE(admitted.is_ok()) << "admit error: mode=" << mode << " tx=" << tx
                                                  << " slow_last=" << slow_last << " incoming=" << next_sender;
                    const uint32_t slow = wire_format::source_address_for_sender("SLOW");
                    bool retained = false;
                    if (tx) {
                        for (const auto& item : st->transmit_queue.iter()) {
                            retained =
                                retained || RouterInner::fair_bulk_owner(queued_data(item), item.priority) == slow;
                        }
                    } else {
                        for (const auto& item : st->received_queue.iter()) {
                            retained = retained || RouterInner::fair_bulk_owner(item.data, item.priority) == slow;
                        }
                    }
                    EXPECT_TRUE(retained) << "slow report evicted: mode=" << mode << " tx=" << tx
                                          << " slow_last=" << slow_last << " incoming=" << next_sender;
                }
            }
        }
    }
}

#endif  // SEDSNET_FEATURE_STD
