// Port of upstream tests/discovery_idle_memory.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"

// Upstream counts this thread's allocations while COUNT is Some.
namespace {
thread_local std::optional<size_t> COUNT;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t, std::size_t) {
    if (COUNT) ++*COUNT;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using discovery::DISCOVERY_ROUTE_TTL_MS;
using relay::Relay;
using router::Router;
using router::RouterConfig;

template <class F>
size_t measured(F poll) {
    COUNT = 0;
    for (int i = 0; i < 1000; ++i) poll();
    size_t n = *COUNT;
    COUNT.reset();
    return n;
}

TEST(DiscoveryIdleMemory, UnchangedDiscoveryPollingDoesNotAllocateOrLoseRoutes) {
    auto endpoint = config::register_endpoint_with_description("SOAK_MEMORY", "soak test", false);
    ASSERT_TRUE(endpoint.is_ok());
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig(), router::make_fn_clock([clock] {
                                             return clock->load(std::memory_order_relaxed);
                                         }));
    Relay relay(router::make_fn_clock([clock] { return clock->load(std::memory_order_relaxed); }));
    auto router_side = router->add_side_packet(
        "can", ArcFn<Result<void>(const Packet&)>([](const Packet&) -> Result<void> { return Ok(); }));
    auto relay_side = relay.add_side_packet(
        "can", ArcFn<Result<void>(const Packet&)>([](const Packet&) -> Result<void> { return Ok(); }));
    std::vector<discovery::TopologyBoardNode> boards;
    for (int i = 0; i < 7; ++i) {
        discovery::TopologyBoardNode b;
        b.sender_id = "BOARD_" + std::to_string(i);
        b.reachable_endpoints = {endpoint.value()};
        b.reachable_timesync_sources = {"BOARD_" + std::to_string(i)};
        b.connections = {"BRIDGE"};
        boards.push_back(std::move(b));
    }
    auto packet = discovery::build_discovery_topology("BRIDGE", 0, boards);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(router->rx_from_side(packet.value(), router_side).is_ok());
    ASSERT_TRUE(relay.rx_from_side(relay_side, packet.value()).is_ok());
    // Initial advertisements may allocate. Only idle maintenance is measured.
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(router->poll_discovery().is_ok());
        ASSERT_TRUE(relay.poll_discovery().is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
        ASSERT_TRUE(relay.process_all_queues().is_ok());
    }
    EXPECT_FALSE(router->export_topology().routes.empty());
    EXPECT_FALSE(relay.export_topology().routes.empty());
    bool ok = true;
    size_t router_allocations = measured([&] { ok &= router->poll_discovery().is_ok(); });
    size_t relay_allocations = measured([&] { ok &= relay.poll_discovery().is_ok(); });
    EXPECT_TRUE(ok);
    EXPECT_EQ(router_allocations, 0u) << "unchanged router discovery allocated";
    EXPECT_EQ(relay_allocations, 0u) << "unchanged relay discovery allocated";
    EXPECT_FALSE(router->export_topology().routes.empty());
    EXPECT_FALSE(relay.export_topology().routes.empty());
    clock->store(DISCOVERY_ROUTE_TTL_MS, std::memory_order_relaxed);
    EXPECT_FALSE(router->export_topology().routes.empty()) << "peer expired at the inclusive TTL boundary";
    EXPECT_FALSE(relay.export_topology().routes.empty()) << "peer expired at the inclusive TTL boundary";
    clock->store(DISCOVERY_ROUTE_TTL_MS + 1, std::memory_order_relaxed);
    ASSERT_TRUE(router->poll_discovery().is_ok());
    ASSERT_TRUE(relay.poll_discovery().is_ok());
    EXPECT_TRUE(router->export_topology().routes.empty()) << "expired peer survived";
    EXPECT_TRUE(relay.export_topology().routes.empty()) << "expired peer survived";
}

}  // namespace
#endif
