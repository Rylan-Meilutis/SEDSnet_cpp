// Port of upstream src/tests/router_tests/discovery_tests/snapshots.rs:
// topology export, unacked snapshots and router side removal.
#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <vector>

#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;

void ensure_topology_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto radio = DataEndpoint::try_named("RADIO");
        if (!radio) radio = config::register_endpoint_with_description("RADIO", "test radio endpoint", false).value();
        auto sd_card = DataEndpoint::try_named("SD_CARD");
        if (!sd_card) sd_card = config::register_endpoint_with_description("SD_CARD", "test sd endpoint", false).value();
        if (!DataType::try_named("GPS_DATA")) {
            const std::array<DataEndpoint, 2> eps{*radio, *sd_card};
            (void)config::register_data_type_with_description(
                      "GPS_DATA", "test gps data type",
                      MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps,
                      ReliableMode::None, 1)
                .value();
        }
    });
}

EndpointHandler noop_handler(DataEndpoint ep) {
    return EndpointHandler::new_packet_handler(ep, [](const Packet&) -> Result<void> { return Ok(); });
}

Packet announce(std::string_view sender, uint64_t ts, std::vector<DataEndpoint> eps) {
    return discovery::build_discovery_announce(sender, ts, eps).value();
}

const Packet* find_of_type(const std::vector<Packet>& pkts, DataType ty) {
    for (const Packet& pkt : pkts) {
        if (pkt.data_type() == ty) return &pkt;
    }
    return nullptr;
}

ArcFn<Result<void>(const Packet&)> noop_side() {
    return [](const Packet&) -> Result<void> { return Ok(); };
}

}  // namespace

TEST(RoutingDiscoverySnapshots, RouterExportsTopologyAndAdaptiveDiscoverySchedule) {
    ensure_topology_test_schema();
    auto router = Router::new_with_clock(RouterConfig::make({noop_handler(DataEndpoint::named("RADIO"))}),
                                         StepClock::new_box(0, 0));
    const RouterSideId side_a = router->add_side_packet("A", noop_side());

    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_A", 0, {DataEndpoint::named("SD_CARD")}), side_a).is_ok());

    const auto snap_before = router->export_topology();
    EXPECT_EQ(snap_before.advertised_endpoints,
              (std::vector<DataEndpoint>{DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}));
    ASSERT_EQ(snap_before.routes.size(), 1u);
    EXPECT_EQ(snap_before.routes[0].side_name, "A");
    EXPECT_EQ(snap_before.current_announce_interval_ms, discovery::DISCOVERY_FAST_INTERVAL_MS);

    auto polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());

    const auto snap_after = router->export_topology();
    EXPECT_EQ(snap_after.next_announce_ms, discovery::DISCOVERY_FAST_INTERVAL_MS);
    EXPECT_GE(snap_after.current_announce_interval_ms, discovery::DISCOVERY_FAST_INTERVAL_MS);
}

TEST(RoutingDiscoverySnapshots, RouterDoesNotStackPeriodicDiscoveryBehindAnUnackedSnapshot) {
    ensure_topology_test_schema();
    ManualClock clock;
    FrameLog sent;
    auto router = Router::new_with_clock(RouterConfig{}, clock.boxed());
    router->add_side_packed_with_options("radio", sent.handler(), reliable_side());

    auto polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    EXPECT_GT(sent.len(), 0u);

    clock.set(discovery::DISCOVERY_FAST_INTERVAL_MS);
    polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_FALSE(polled.value());
}

// Not ported: router_unacked_schema_blocks_only_the_affected_side needs the
// #[cfg(test)] hooks Router::test_hold_schema_owner /
// test_schema_owner_current (router/reliable_tx.rs, built on the test-only
// send_reliable_to_side), which the C++ library does not provide.

// Not ported: relay_does_not_stack_periodic_discovery_behind_an_unacked_snapshot
// and relay_unacked_schema_blocks_only_the_affected_side (the Relay role is
// not part of this port yet).

TEST(RoutingDiscoverySnapshots, RouterExportsBoardGraphAndTracksTransitiveEndpointHolders) {
    ensure_topology_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", noop_side());

    std::vector<discovery::TopologyBoardNode> topology(2);
    topology[0].sender_id = "REMOTE_A";
    topology[0].reachable_endpoints = {DataEndpoint::named("SD_CARD"), DataEndpoint::TIME_SYNC,
                                       DataEndpoint::TELEMETRY_ERROR};
    topology[0].connections = {"SENSOR_B"};
    topology[1].sender_id = "SENSOR_B";
    topology[1].reachable_endpoints = {DataEndpoint::named("RADIO")};
    topology[1].connections = {"REMOTE_A"};
    ASSERT_TRUE(
        router->rx_from_side(discovery::build_discovery_topology("REMOTE_A", 0, topology).value(), side_a).is_ok());

    const auto snap = router->export_topology();
    ASSERT_EQ(snap.routes.size(), 1u);
    ASSERT_EQ(snap.routes[0].announcers.size(), 1u);
    EXPECT_EQ(snap.routes[0].announcers[0].sender_id, "REMOTE_A");
    const auto& routers = snap.routes[0].announcers[0].routers;
    EXPECT_TRUE(std::any_of(routers.begin(), routers.end(), [](const auto& board) {
        return board.sender_id == "SENSOR_B" &&
               board.reachable_endpoints == std::vector<DataEndpoint>{DataEndpoint::named("RADIO")};
    }));
    EXPECT_TRUE(std::any_of(snap.routers.begin(), snap.routers.end(), [](const auto& board) {
        return board.sender_id == "SENSOR_B" &&
               std::find(board.connections.begin(), board.connections.end(), "REMOTE_A") != board.connections.end();
    }));
    EXPECT_TRUE(std::any_of(snap.links.begin(), snap.links.end(), [](const auto& link) {
        return link.source == "REMOTE_A" && link.target == "SENSOR_B";
    }));

    const auto& eps = snap.advertised_endpoints;
    EXPECT_NE(std::find(eps.begin(), eps.end(), DataEndpoint::named("RADIO")), eps.end())
        << "transitive endpoint holders should contribute to exported reachability";
    EXPECT_EQ(std::find(eps.begin(), eps.end(), DataEndpoint::TIME_SYNC), eps.end());
    EXPECT_EQ(std::find(eps.begin(), eps.end(), DataEndpoint::TELEMETRY_ERROR), eps.end());
}

TEST(RoutingDiscoverySnapshots, DiscoveryLeavePrunesClientTopologyAndStatsImmediately) {
    ensure_topology_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", noop_side());

    ASSERT_TRUE(router->rx_from_side(announce("LEAVING_NODE", 0, {DataEndpoint::named("RADIO")}), side_a).is_ok());
    const auto stats = router->client_stats("LEAVING_NODE");
    ASSERT_TRUE(stats.has_value());
    EXPECT_TRUE(stats->connected);
    EXPECT_EQ(stats->side_names, (std::vector<std::string>{"A"}));
    EXPECT_EQ(stats->reachable_endpoints, (std::vector<DataEndpoint>{DataEndpoint::named("RADIO")}));

    ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_leave("LEAVING_NODE", 1).value(), side_a).is_ok());

    EXPECT_FALSE(router->client_stats("LEAVING_NODE").has_value());
    const auto routers = router->export_topology().routers;
    EXPECT_FALSE(std::any_of(routers.begin(), routers.end(),
                             [](const auto& board) { return board.sender_id == "LEAVING_NODE"; }));
}

TEST(RoutingDiscoverySnapshots, RouterRemoveSideStopsTransmitAndRejectsRemovedIngress) {
    ensure_common_test_schema();
    PacketLog seen_a, seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->remove_side(side_a).is_ok());

    const std::array<float, 3> values{1.0f, 2.0f, 3.0f};
    const std::array<DataEndpoint, 1> eps{DataEndpoint::named("RADIO")};
    const Packet msg = Packet::from_f32_slice(DataType::named("GPS_DATA"), values, eps, 1).value();
    ASSERT_TRUE(router->tx(msg).is_ok());

    EXPECT_TRUE(seen_a.snapshot().empty());
    EXPECT_EQ(seen_b.snapshot().size(), 1u);
    const Result<void> result = router->rx_from_side(msg, side_a);
    ASSERT_TRUE(result.is_err()) << "expected invalid removed side error";
    ASSERT_EQ(result.error().kind(), TelemetryError::Kind::HandlerError)
        << "expected invalid removed side error, got " << result.error().to_string();
    EXPECT_NE(result.error().message().find("invalid side id"), std::string_view::npos);
}

TEST(RoutingDiscoverySnapshots, RouterRemoveSideUpdatesDiscoveryRoutesAndAnnouncesRemainingTopology) {
    ensure_common_test_schema();
    PacketLog seen_a, seen_b;
    auto router = Router::new_with_clock(RouterConfig::make({noop_handler(DataEndpoint::named("RADIO"))}),
                                         zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_A", 0, {DataEndpoint::named("SD_CARD")}), side_a).is_ok());
    EXPECT_EQ(router->export_topology().routes.size(), 1u);

    // Publish the addition first so the remaining side has a precise baseline
    // from which to emit a removal delta.
    auto polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    seen_a.clear();
    seen_b.clear();
    ASSERT_TRUE(router->remove_side(side_a).is_ok());

    const auto snap = router->export_topology();
    EXPECT_TRUE(snap.routes.empty());
    EXPECT_EQ(snap.advertised_endpoints, (std::vector<DataEndpoint>{DataEndpoint::named("RADIO")}));
    polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    EXPECT_TRUE(seen_a.snapshot().empty());
    const auto b_pkts = seen_b.snapshot();
    const Packet* address = find_of_type(b_pkts, DataType::DISCOVERY_ADDRESS);
    ASSERT_NE(address, nullptr);
    const auto eps = discovery::decode_discovery_address(*address).value().reachable_endpoints;
    EXPECT_EQ(eps, (std::vector<DataEndpoint>{DataEndpoint::named("RADIO")}));
    const Packet* topology = find_of_type(b_pkts, DataType::DISCOVERY_TOPOLOGY);
    ASSERT_NE(topology, nullptr) << "removal must emit an incremental topology update";
    const auto update = discovery::decode_discovery_topology_update(*topology).value();
    EXPECT_TRUE(update.incremental);
    EXPECT_NE(std::find(update.removed.begin(), update.removed.end(), "REMOTE_A"), update.removed.end());
}

TEST(RoutingDiscoverySnapshots, RouterCanSuppressDetailedTopologyOnAConstrainedSide) {
    ensure_topology_test_schema();
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig::make({noop_handler(DataEndpoint::named("RADIO"))}),
                                         zero_clock());
    const RouterSideId side = router->add_side_packet("constrained", seen.handler());
    ASSERT_TRUE(router->set_typed_route(std::nullopt, DataType::DISCOVERY_TOPOLOGY, side, false).is_ok());

    auto polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const auto packets = seen.snapshot();
    EXPECT_NE(find_of_type(packets, DataType::DISCOVERY_ADDRESS), nullptr);
    EXPECT_EQ(find_of_type(packets, DataType::DISCOVERY_TOPOLOGY), nullptr);
}

}  // namespace sedsnet::routing_test
