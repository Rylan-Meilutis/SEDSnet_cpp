// Port of upstream src/tests/router_unit_tests.rs: router-level unit tests
// of queued costs and copy-on-write discovery growth.
#include "routing_support.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "config/registry.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::TopologyBoardNode;
using router::DiscoverySenderState;
using router::DiscoverySideState;
using router::RouterInner;
using router::TxQueued;

TEST(RoutingRouterUnitTests, CowDiscoveryRejectedGrowthKeepsOriginalGraphAndRoutes) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig{}.with_sender("GB"), zero_clock());
    const RouterSideId side =
        node->add_side_packed("can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const TopologyBoardNode peer_board{"PEER", {}, {}, {}};
    const Packet baseline = discovery::build_discovery_topology("PEER", 0, std::span<const TopologyBoardNode>(&peer_board, 1)).value();
    ASSERT_TRUE(node->rx_from_side(baseline, side).is_ok());
    ASSERT_TRUE(node->process_all_queues().is_ok());
    node->clear_queues();
    const auto before = node->export_topology();
    std::shared_ptr<std::vector<TopologyBoardNode>> original;
    {
        auto st = node->state.lock();
        original = st->discovery_routes.find(side)->announcers.at("PEER")->topology_boards;
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    const TopologyBoardNode grown{"PEER", {}, {"NEW_CLOCK"}, {"NEW_NEIGHBOR"}};
    const Packet update = discovery::build_discovery_topology_delta(
                              "PEER", 1, std::span<const TopologyBoardNode>(&grown, 1), std::span<const std::string>())
                              .value();
    {
        Result<void> r = node->rx_from_side(update, side);
        if (r.is_ok()) r = node->process_all_queues();
        EXPECT_TRUE(r.is_err()) << "growth must fail when no queue budget can be reclaimed";
    }
    EXPECT_EQ(node->export_topology().routes, before.routes);
    auto st = node->state.lock();
    EXPECT_EQ(original, st->discovery_routes.find(side)->announcers.at("PEER")->topology_boards);  // Arc::ptr_eq
    EXPECT_TRUE((*original)[0].connections.empty());
    EXPECT_TRUE((*original)[0].reachable_timesync_sources.empty());
}

#if SEDSNET_FEATURE_STD
TEST(RoutingRouterUnitTests, CanonicalQueuedCostPropagatesMaxWithoutOuterWrap) {
    const size_t overhead = sizeof(bool) + sizeof(uint8_t) + 2 * sizeof(uint64_t);
    EXPECT_EQ(TxQueued::cost_with_item(0), overhead);
    EXPECT_EQ(TxQueued::cost_with_item(512), 512 + overhead);
    EXPECT_EQ(TxQueued::cost_with_item(SIZE_MAX), SIZE_MAX);
    EXPECT_EQ(TxQueued::cost_with_item(SIZE_MAX - overhead), SIZE_MAX);
    EXPECT_EQ(TxQueued::cost_with_item(SIZE_MAX - overhead + 1), SIZE_MAX);
    EXPECT_EQ(TxQueued::cost_with_item(SIZE_MAX - overhead - 1), SIZE_MAX - 1);
}

TEST(RoutingRouterUnitTests, StringSortCapacityDuplicatesPreserveTrackedBudgetAndRelease) {
    auto text = [](const char* value, size_t capacity) {
        std::string out;
        out.reserve(capacity);
        out += value;
        return out;
    };
    auto boards = [&] {
        TopologyBoardNode n;
        n.sender_id = "sort-owner";
        n.reachable_timesync_sources = {text("same", 4096), text("\xC3\xA9", 32), text("same", 4), text("", 128),
                                        text("a", 1)};
        n.connections = {text("peer", 8192), text("peer", 4), text("sort-owner", 32), text("\xCE\xBB", 2)};
        return std::vector<TopologyBoardNode>{n};
    };
    ensure_common_test_schema();
    auto actual = boards();
    auto reference = boards();
    // Exact old pure-value behavior; record-key sorting remains untouched.
    auto& srcs = reference[0].reachable_timesync_sources;
    std::sort(srcs.begin(), srcs.end());
    srcs.erase(std::unique(srcs.begin(), srcs.end()), srcs.end());
    auto& conns = reference[0].connections;
    conns.erase(std::remove(conns.begin(), conns.end(), std::string("sort-owner")), conns.end());
    std::sort(conns.begin(), conns.end());
    conns.erase(std::unique(conns.begin(), conns.end()), conns.end());
    discovery::normalize_topology_boards(actual);
    EXPECT_EQ(actual, reference);
    auto expected_state = std::make_unique<DiscoverySenderState>();
    expected_state->topology_boards = std::make_shared<std::vector<TopologyBoardNode>>(reference);
    auto state = std::make_unique<DiscoverySenderState>();
    state->topology_boards = std::make_shared<std::vector<TopologyBoardNode>>(actual);
    std::weak_ptr<std::vector<TopologyBoardNode>> weak = state->topology_boards;
    DiscoverySideState route;
    route.announcers.insert_or_assign("sort-peer", std::move(state));
    DiscoverySideState expected_route;
    expected_route.announcers.insert_or_assign("sort-peer", std::move(expected_state));
    const size_t expected_charge = RouterInner::discovery_route_byte_cost(0, expected_route);
    auto r = Router::new_with_clock(RouterConfig::make({}).with_sender("sort-budget"), zero_clock());
    auto st = r->state.lock();
    auto schema = config::ordinary_schema_guard();
    ASSERT_TRUE(schema.has_value());
    const size_t baseline = st->queued_packet_budget_used(*schema);
    EXPECT_TRUE(st->discovery_routes.get().empty());
    st->discovery_routes.get_mut().insert_or_assign(0, std::move(route));
    EXPECT_EQ(st->queued_packet_budget_used(*schema), baseline + expected_charge);
    EXPECT_EQ(st->discovery_bytes_used(), expected_charge);
    // Upstream prints STRING_CAPACITY with the retained capacities here.
    st->discovery_routes.get_mut().erase(0);
    EXPECT_TRUE(weak.expired()) << "actual retained topology owner and its Strings released";
    EXPECT_EQ(st->queued_packet_budget_used(*schema), baseline);
}
#endif  // SEDSNET_FEATURE_STD

}  // namespace
}  // namespace sedsnet::routing_test
