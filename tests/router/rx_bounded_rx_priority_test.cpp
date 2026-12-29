// Port of upstream src/tests/bounded_rx_priority_tests.rs.
#include <gtest/gtest.h>

#include <vector>

#include "reliable_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]`.
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;

TEST(RxBoundedRxPriority, RetainedSlowReportCannotStarveBehindContinuousFastData) {
    auto ep_r = config::register_endpoint("RouterRxItem_FAIR_EP_RouterInner", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "RouterRxItem_FAIR_DATA_RouterInner", "", MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data),
        eps, ReliableMode::None, 0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto node = Router::new_with_clock(RouterConfig{}, sedsnet::test::reliable::zero_clock());
    std::optional<decltype(node->state.lock())> guard;
    guard.emplace(node->state.lock());
    auto& st = *guard;
    st->memory.max_queue_budget = 65536;
    st->received_queue = BoundedDeque<RouterRxItem>::make(32768, 16 * rust_size::ROUTER_RX_ITEM, 1.0);
    auto make = [&](const char* sender, uint64_t stamp, uint8_t priority) {
        auto packet = Packet::make(ty, eps, sender, stamp, SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(4, 0)));
        if (packet.is_err()) std::abort();
        return RouterRxItem{std::nullopt, RouterItem::from_packet(std::move(packet).value()), priority};
    };
    ASSERT_TRUE(st->push_received(make("VALVE", 0, 0)).is_ok());
    bool delivered = false;
    for (uint64_t tick = 1; tick <= 32; ++tick) {
        for (uint64_t index = 0; index < 3; ++index) {
            ASSERT_TRUE(st->push_received(make("DAQ", tick * 3 + index, 16)).is_ok());
        }
        std::optional<RouterRxItem> item = st->pop_received_fair();
        ASSERT_TRUE(item.has_value());
        const Packet* packet = item->data.as_packet();
        ASSERT_NE(packet, nullptr) << "expected packet";
        if (packet->sender() == "VALVE") {
            delivered = true;
            EXPECT_LE(tick, uint64_t{MAX_PRIORITY_BURST} + 1);
            break;
        }
    }
    ASSERT_TRUE(delivered)
        << "retention alone does not deliver low-rate reports under a continuous higher-priority source";
    st->received_queue.clear();
    st->rx_priority_burst = MAX_PRIORITY_BURST;
    ASSERT_TRUE(st->push_received(make("VALVE", 100, 0)).is_ok());
    ASSERT_TRUE(st->push_received(make("VALVE", 101, 0)).is_ok());
    ASSERT_TRUE(st->push_received(make("DAQ", 102, 16)).is_ok());
    ASSERT_TRUE(st->push_received(make("COMMAND", 103, 254)).is_ok());
    {
        std::optional<RouterRxItem> item = st->pop_received_fair();
        ASSERT_TRUE(item.has_value());
        EXPECT_EQ(item->priority, 254) << "a fairness turn must never delay protected control";
    }
    std::optional<uint64_t> first_slow;
    for (uint8_t tick = 0; tick <= MAX_PRIORITY_BURST; ++tick) {
        ASSERT_TRUE(st->push_received(make("DAQ", 200 + uint64_t{tick}, 16)).is_ok());
        std::optional<RouterRxItem> item = st->pop_received_fair();
        ASSERT_TRUE(item.has_value());
        if (const Packet* packet = item->data.as_packet(); packet != nullptr && packet->sender() == "VALVE") {
            first_slow = packet->timestamp();
            break;
        }
    }
    EXPECT_EQ(first_slow, std::optional<uint64_t>(100)) << "fairness preserves same-priority FIFO order";
    st->rx_priority_burst = MAX_PRIORITY_BURST;
    guard.reset();  // drop(st)
    node->clear_rx_queue();
    EXPECT_EQ(node->state.lock()->rx_priority_burst, 0);
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
