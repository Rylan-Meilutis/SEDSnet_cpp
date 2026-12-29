// Port of upstream src/tests/mod.rs: its router/relay #[test] functions
// (recent-RX cache reservation, runtime sender updates and side-slot churn).
// Its packet helper tests and
// scheduler_reserves_discovery_and_shared_state_priority_bands are in
// tests/unit/packet_test.cpp.
#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "routing_relay_support.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

TEST(RoutingTestsMod, RecentRxCachePreallocatesAndReservesSharedBudget) {
    auto router = Router::make(RouterConfig{});
    const auto [capacity, max_bytes] = debug_recent_rx_capacity(*router);

    EXPECT_EQ(max_bytes, std::max<size_t>(config::RECENT_RX_QUEUE_BYTES, 1));
    EXPECT_EQ(capacity, std::max<size_t>(std::max<size_t>(config::RECENT_RX_QUEUE_BYTES, 1) / sizeof(uint64_t), 1));
    EXPECT_LE(capacity, std::max<size_t>(config::MAX_RECENT_RX_IDS, 1));
    EXPECT_LE(debug_shared_queue_bytes_used(*router), config::MAX_QUEUE_BUDGET)
        << "reserved recent ID memory must fit inside the shared queue budget";
    EXPECT_GE(debug_shared_queue_bytes_used(*router), max_bytes)
        << "recent ID reservation should count against the shared queue budget immediately";
}

TEST(RoutingTestsMod, RouterSenderIdCanBeUpdatedAtRuntimeForEmittedPackets) {
    auto mu = std::make_shared<std::mutex>();
    auto seen = std::make_shared<std::vector<std::string>>();
    auto router = Router::make(RouterConfig{}.with_sender("OLD_SENDER"));
    router->add_side_packet("tx", [mu, seen](const Packet& pkt) -> Result<void> {
        std::lock_guard<std::mutex> lock(*mu);
        seen->emplace_back(pkt.sender());
        return Ok();
    });

    router->set_sender("NEW_SENDER");
    EXPECT_EQ(router->sender().view(), "NEW_SENDER");

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    std::lock_guard<std::mutex> lock(*mu);
    EXPECT_TRUE(std::any_of(seen->begin(), seen->end(), [](const std::string& s) { return s == "NEW_SENDER"; }));
}

TEST(RoutingTestsMod, RuntimeSenderIdUpdatesAreReflectedInTopologyExports) {
    auto router = Router::make(RouterConfig{}.with_sender("ROUTER_OLD"));
    router->set_sender("ROUTER_NEW");
    const auto router_topology = router->export_topology();
    EXPECT_TRUE(std::any_of(router_topology.routers.begin(), router_topology.routers.end(),
                            [](const auto& board) { return board.sender_id == "ROUTER_NEW"; }));

    auto relay = new_relay(std::make_unique<StepClock>(0, 0));
    relay->set_sender("RELAY_NEW");
    const auto relay_topology = relay->export_topology();
    EXPECT_TRUE(std::any_of(relay_topology.routers.begin(), relay_topology.routers.end(),
                            [](const auto& board) { return board.sender_id == "RELAY_NEW"; }));
}

TEST(RoutingTestsMod, RouterAndRelaySideChurnReclaimsNamesAndReusesSlots) {
    auto router = Router::make(RouterConfig{});
    auto relay = new_relay(StepClock::new_default_box());
    std::optional<size_t> router_capacity;
    std::optional<size_t> relay_capacity;
    const auto ok = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };

    for (int index = 0; index < 256; ++index) {
        const RouterSideId router_side = router->add_side_packed("router-side-" + std::to_string(index), ok);
        ASSERT_EQ(router_side, 0u);
        ASSERT_TRUE(router->remove_side(router_side).is_ok());
        const auto router_storage = debug_side_storage(*router);
        ASSERT_EQ(router_storage.first, 0u);
        if (router_capacity) {
            ASSERT_EQ(router_storage.second, *router_capacity);
        } else {
            router_capacity = router_storage.second;
        }

        const RelaySideId relay_side = relay->add_side_packed("relay-side-" + std::to_string(index), ok);
        ASSERT_EQ(relay_side, 0u);
        ASSERT_TRUE(relay->remove_side(relay_side).is_ok());
        const auto relay_storage = debug_side_storage(relay->core);
        ASSERT_EQ(relay_storage.first, 0u);
        if (relay_capacity) {
            ASSERT_EQ(relay_storage.second, *relay_capacity);
        } else {
            relay_capacity = relay_storage.second;
        }
    }

    EXPECT_TRUE(router_capacity && *router_capacity > 0 && *router_capacity <= 4);
    EXPECT_TRUE(relay_capacity && *relay_capacity > 0 && *relay_capacity <= 4);
}

}  // namespace
}  // namespace sedsnet::routing_test
