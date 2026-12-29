// Port of upstream tests/managed_refresh_memory.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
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
using router::Router;
using router::RouterConfig;

bool contains(const std::vector<DataType>& v, DataType ty) { return std::find(v.begin(), v.end(), ty) != v.end(); }

TEST(ManagedRefreshMemory, RepeatedVariableRequestDoesNotCloneLearnedTopology) {
    auto endpoint = config::register_endpoint_with_description("REFRESH_MEMORY", "", false);
    ASSERT_TRUE(endpoint.is_ok());
    const DataEndpoint eps[] = {endpoint.value()};
    auto ty_r = config::register_data_type(
        "REFRESH_VALUE", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::None,
        0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig(), router::make_fn_clock([clock] {
                                             return clock->load(std::memory_order_relaxed);
                                         }));
    auto side = router->add_side_packet(
        "can", ArcFn<Result<void>(const Packet&)>([](const Packet&) -> Result<void> { return Ok(); }));
    std::vector<discovery::TopologyBoardNode> boards;
    for (int i = 0; i < 16; ++i) {
        discovery::TopologyBoardNode b;
        b.sender_id = "REFRESH_BOARD_" + std::to_string(i);
        b.reachable_endpoints = {endpoint.value()};
        b.reachable_timesync_sources = {"CLOCK_" + std::to_string(i)};
        b.connections = {"REFRESH_BRIDGE"};
        boards.push_back(std::move(b));
    }
    auto topology = discovery::build_discovery_topology("REFRESH_BRIDGE", 0, boards);
    ASSERT_TRUE(topology.is_ok());
    ASSERT_TRUE(router->rx_from_side(topology.value(), side).is_ok());
    auto first = discovery::build_managed_variable_request("CLIENT", 1, ty);
    ASSERT_TRUE(first.is_ok());
    ASSERT_TRUE(router->rx_from_side(first.value(), side).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    clock->store(2, std::memory_order_relaxed);
    auto refresh = discovery::build_managed_variable_request("CLIENT", 2, ty);
    ASSERT_TRUE(refresh.is_ok());
    COUNT = 0;
    auto refreshed = router->rx_from_side(refresh.value(), side);
    size_t allocations = *COUNT;
    COUNT.reset();
    ASSERT_TRUE(refreshed.is_ok());
    std::fprintf(stderr, "refresh allocations: %zu\n", allocations);
    EXPECT_LT(allocations, 50u) << "refresh cloned route storage: " << allocations << " allocations";
    auto routes = router->export_topology().routes;
    auto route = std::find_if(routes.begin(), routes.end(), [&](const auto& r) { return r.side_id == side; });
    ASSERT_NE(route, routes.end());
    EXPECT_TRUE(contains(route->reachable_network_variables, ty));
    EXPECT_TRUE(std::any_of(route->announcers.begin(), route->announcers.end(),
                            [](const auto& peer) { return peer.routers.size() == 16; }));
    clock->store(DISCOVERY_ROUTE_TTL_MS + 1, std::memory_order_relaxed);
    ASSERT_TRUE(router->poll_discovery().is_ok());
    auto after = router->export_topology().routes;
    EXPECT_TRUE(std::any_of(after.begin(), after.end(),
                            [&](const auto& r) { return contains(r.reachable_network_variables, ty); }))
        << "refresh did not extend subscriber lease";
}

}  // namespace
#endif
