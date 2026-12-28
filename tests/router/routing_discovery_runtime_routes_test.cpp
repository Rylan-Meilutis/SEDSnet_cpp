// Port of upstream src/tests/router_tests/discovery_tests/runtime_routes.rs:
// runtime, typed and weighted routes and network-variable segments.
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;
using router::NetworkVariablePermissions;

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

DataType ensure_reliable_overlap_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto gs = DataEndpoint::try_named("GROUND_STATION");
        if (!gs) {
            gs = config::register_endpoint_with_description("GROUND_STATION", "test ground station endpoint", false)
                     .value();
        }
        auto actuator = DataEndpoint::try_named("ACTUATOR_BOARD");
        if (!actuator) {
            actuator =
                config::register_endpoint_with_description("ACTUATOR_BOARD", "test actuator endpoint", false).value();
        }
        if (!DataType::try_named("RELIABLE_COMMAND_TEST")) {
            const std::array<DataEndpoint, 2> eps{*gs, *actuator};
            (void)config::register_data_type_with_description(
                      "RELIABLE_COMMAND_TEST", "test reliable command type",
                      MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps,
                      ReliableMode::Ordered, 1)
                .value();
        }
    });
    return DataType::named("RELIABLE_COMMAND_TEST");
}

DataType ensure_managed_variable_test_schema() {
    ensure_reliable_overlap_test_schema();
    const DataEndpoint actuator = DataEndpoint::named("ACTUATOR_BOARD");
    if (!DataType::try_named("MANAGED_VARIABLE_TEST")) {
        (void)config::register_data_type_with_description(
                  "MANAGED_VARIABLE_TEST",
                  "non-hop-reliable managed variable used to verify end-to-end ACK routing",
                  MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data),
                  std::span<const DataEndpoint>(&actuator, 1), ReliableMode::None, 1)
            .value();
    }
    return DataType::named("MANAGED_VARIABLE_TEST");
}

Packet f32_packet(DataType ty, std::vector<float> values, std::vector<DataEndpoint> eps, uint64_t ts) {
    return Packet::from_f32_slice(ty, values, eps, ts).value();
}

Packet announce(std::string_view sender, uint64_t ts, std::vector<DataEndpoint> eps) {
    return discovery::build_discovery_announce(sender, ts, eps).value();
}

discovery::TopologyBoardNode board(std::string sender, std::vector<DataEndpoint> eps,
                                   std::vector<std::string> connections) {
    discovery::TopologyBoardNode node;
    node.sender_id = std::move(sender);
    node.reachable_endpoints = std::move(eps);
    node.connections = std::move(connections);
    return node;
}

discovery::LinkCapabilities canonical_caps() {
    discovery::LinkCapabilities caps;
    caps.version = 1;
    caps.flags = 0;
    caps.profile = discovery::LINK_PROFILE_CANONICAL;
    return caps;
}

}  // namespace

TEST(RoutingDiscoveryRuntimeRoutes, RouterRuntimeRoutesSupportAsymmetricAndIngressOnlyLinks) {
    ensure_topology_test_schema();
    PacketLog seen_a, seen_b, seen_c;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());
    const RouterSideId side_c = router->add_side_packet("C", seen_c.handler());

    ASSERT_TRUE(router->set_route(std::nullopt, side_b, false).is_ok());
    ASSERT_TRUE(router->set_route(std::nullopt, side_c, false).is_ok());
    ASSERT_TRUE(router->set_route(side_a, side_b, true).is_ok());
    ASSERT_TRUE(router->set_route(side_b, side_a, false).is_ok());
    ASSERT_TRUE(router->set_side_egress_enabled(side_c, false).is_ok());

    const DataType gps = DataType::named("GPS_DATA");
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    ASSERT_TRUE(router->tx(f32_packet(gps, {1.0f, 2.0f, 3.0f}, {radio}, 1)).is_ok());
    EXPECT_EQ(count_packets_of_type(seen_a.snapshot(), gps), 1u);
    EXPECT_EQ(count_packets_of_type(seen_b.snapshot(), gps), 0u);
    EXPECT_EQ(count_packets_of_type(seen_c.snapshot(), gps), 0u);

    ASSERT_TRUE(router->rx_from_side(f32_packet(gps, {4.0f, 5.0f, 6.0f}, {radio}, 2), side_a).is_ok());
    EXPECT_EQ(count_packets_of_type(seen_b.snapshot(), gps), 1u);
    EXPECT_EQ(count_packets_of_type(seen_c.snapshot(), gps), 0u);

    ASSERT_TRUE(router->rx_from_side(f32_packet(gps, {7.0f, 8.0f, 9.0f}, {radio}, 3), side_b).is_ok());
    EXPECT_EQ(count_packets_of_type(seen_a.snapshot(), gps), 1u);

    ASSERT_TRUE(router->rx_from_side(f32_packet(gps, {10.0f, 11.0f, 12.0f}, {radio}, 4), side_c).is_ok());
    EXPECT_EQ(count_packets_of_type(seen_a.snapshot(), gps), 1u);
    EXPECT_EQ(count_packets_of_type(seen_b.snapshot(), gps), 1u);
    EXPECT_EQ(count_packets_of_type(seen_c.snapshot(), gps), 0u);
}

TEST(RoutingDiscoveryRuntimeRoutes, RouterTypedRoutesCanTargetOneOrManySides) {
    ensure_topology_test_schema();
    PacketLog seen_a, seen_b, seen_c;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());
    const RouterSideId side_c = router->add_side_packet("C", seen_c.handler());
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    const DataType gps = DataType::named("GPS_DATA");

    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_B", 0, {radio}), side_b).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_C", 1, {radio}), side_c).is_ok());
    seen_a.clear();
    seen_b.clear();
    seen_c.clear();

    ASSERT_TRUE(router->set_typed_route(std::nullopt, gps, side_b, true).is_ok());
    ASSERT_TRUE(router->set_typed_route(std::nullopt, gps, side_c, true).is_ok());
    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Fanout).is_ok());

    ASSERT_TRUE(router->tx(f32_packet(gps, {1.0f, 2.0f, 3.0f}, {radio}, 1)).is_ok());
    EXPECT_EQ(count_packets_of_type(seen_a.snapshot(), gps), 0u);
    const size_t first_b = count_packets_of_type(seen_b.snapshot(), gps);
    const size_t first_c = count_packets_of_type(seen_c.snapshot(), gps);
    EXPECT_EQ(first_b + first_c, 2u);

    ASSERT_TRUE(router->clear_typed_route(std::nullopt, gps, side_b).is_ok());
    ASSERT_TRUE(router->clear_typed_route(std::nullopt, gps, side_c).is_ok());

    ASSERT_TRUE(router->tx(f32_packet(gps, {7.0f, 8.0f, 9.0f}, {radio}, 2)).is_ok());
    EXPECT_EQ(count_packets_of_type(seen_a.snapshot(), gps), 0u);
    const size_t total_b = count_packets_of_type(seen_b.snapshot(), gps);
    const size_t total_c = count_packets_of_type(seen_c.snapshot(), gps);
    EXPECT_EQ(total_b + total_c, 4u) << "an explicit fanout policy remains active after typed routes are cleared";
    (void)side_a;
}

TEST(RoutingDiscoveryRuntimeRoutes, NetworkVariablesReachAllDiscoveredOwnerSegments) {
    ensure_topology_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    PacketLog seen_a, seen_b;
    auto owner_announcements = [&](std::string_view sender) {
        PacketLog captured;
        auto owner = Router::new_with_clock(
            RouterConfig::make({EndpointHandler::new_packet_handler(endpoint, [](const Packet&) -> Result<void> {
                return Ok();
            })}).with_sender(sender),
            zero_clock());
        EXPECT_TRUE(owner->enable_managed_variable(ty).is_ok());
        owner->add_side_packet("uplink", captured.handler());
        EXPECT_TRUE(owner->announce_discovery().is_ok());
        EXPECT_TRUE(owner->process_all_queues().is_ok());
        return captured.snapshot();
    };
    auto router = Router::new_with_clock(RouterConfig{}.with_reliable_enabled(true), zero_clock());
    const RouterSideId side_a = router->add_side_packet("rocket", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("fill", seen_b.handler());
    for (const Packet& packet : owner_announcements("RF")) ASSERT_TRUE(router->rx_from_side(packet, side_a).is_ok());
    for (const Packet& packet : owner_announcements("GATEWAY")) {
        ASSERT_TRUE(router->rx_from_side(packet, side_b).is_ok());
    }
    {
        const std::vector<discovery::TopologyBoardNode> boards{board("RF", {endpoint}, {})};
        ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_topology("RF", 1, boards).value(), side_a).is_ok());
    }
    {
        const std::vector<discovery::TopologyBoardNode> boards{board("GATEWAY", {}, {"FILL_OWNER"}),
                                                               board("FILL_OWNER", {endpoint}, {"GATEWAY"})};
        ASSERT_TRUE(
            router->rx_from_side(discovery::build_discovery_topology("GATEWAY", 1, boards).value(), side_b).is_ok());
    }
    seen_a.clear();
    seen_b.clear();
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Fanout).is_ok());
    ASSERT_TRUE(router->set_network_variable(f32_packet(ty, {1.0f, 2.0f, 3.0f}, {endpoint}, 2)).is_ok());
    EXPECT_EQ(count_packets_of_type(seen_a.snapshot(), ty), 1u);
    EXPECT_EQ(count_packets_of_type(seen_b.snapshot(), ty), 1u);

    ASSERT_TRUE(router->clear_source_route_mode(std::nullopt).is_ok());
    ASSERT_TRUE(router->set_network_variable(f32_packet(ty, {4.0f, 5.0f, 6.0f}, {endpoint}, 3)).is_ok());
    const size_t total = count_packets_of_type(seen_a.snapshot(), ty) + count_packets_of_type(seen_b.snapshot(), ty);
    EXPECT_EQ(total, 4u) << "discovered network-variable owners on independent segments must all receive state";
}

TEST(RoutingDiscoveryRuntimeRoutes, DetailedEndpointTopologyCannotNarrowManagedVariableSegments) {
    ensure_topology_test_schema();
    const DataType ty = ensure_managed_variable_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("SD_CARD");
    PacketLog rocket_seen, fill_seen;
    auto router = Router::new_with_clock(RouterConfig{}.with_reliable_enabled(true), zero_clock());
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    const RouterSideId rocket = router->add_side_packet("rocket", rocket_seen.handler());
    const RouterSideId fill = router->add_side_packet("fill", fill_seen.handler());

    auto owner_address = [&](std::string_view sender, uint32_t address) {
        discovery::AddressAdvertisement ad;
        ad.hostname = std::string(sender);
        ad.address = address;
        ad.requested_address = address;
        ad.mode = discovery::ADDRESS_MODE_STATIC;
        ad.state = discovery::ADDRESS_STATE_APPROVED;
        ad.birth_ms = 0;
        ad.owner_hash = address;
        ad.reachable_network_variables = {ty};
        ad.link_capabilities = canonical_caps();
        return discovery::build_discovery_address(sender, address, ad).value();
    };
    ASSERT_TRUE(router->rx_from_side(owner_address("RF", 1), rocket).is_ok());
    ASSERT_TRUE(router->rx_from_side(owner_address("GB", 2), fill).is_ok());

    // Only the fill segment advertises FLIGHT_STATE as an ordinary endpoint.
    // That endpoint detail must not erase the independent managed-variable
    // owner learned on the rocket segment.
    {
        const std::vector<discovery::TopologyBoardNode> boards{board("FC", {}, {"RF"})};
        ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_topology("RF", 3, boards).value(), rocket).is_ok());
    }
    {
        const std::vector<discovery::TopologyBoardNode> boards{board("VB", {endpoint}, {"GB"})};
        ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_topology("GB", 4, boards).value(), fill).is_ok());
    }
    rocket_seen.clear();
    fill_seen.clear();

    const std::array<std::pair<uint64_t, float>, 3> writes{{{1, 1.0f}, {2, 0.0f}, {3, 1.0f}}};
    for (const auto& [nonce, value] : writes) {
        ASSERT_TRUE(router
                        ->set_network_variable(f32_packet(ty, {value}, {endpoint}, nonce)
                                                   .with_nonce(static_cast<uint16_t>(nonce)))
                        .is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
    }
    EXPECT_EQ(count_packets_of_type(rocket_seen.snapshot(), ty), 3u);
    EXPECT_EQ(count_packets_of_type(fill_seen.snapshot(), ty), 3u);
}

TEST(RoutingDiscoveryRuntimeRoutes, ExplicitIngressFanoutCrossesBothRouterEgressSides) {
    ensure_topology_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    auto seen_left = std::make_shared<std::atomic<size_t>>(0);
    auto seen_right = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId ingress = router->add_side_packet("can", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterSideId left = router->add_side_packet("radio-a", [seen_left, ty](const Packet& packet) -> Result<void> {
        if (packet.data_type() == ty) seen_left->fetch_add(1);
        return Ok();
    });
    const RouterSideId right =
        router->add_side_packet("radio-b", [seen_right, ty](const Packet& packet) -> Result<void> {
            if (packet.data_type() == ty) seen_right->fetch_add(1);
            return Ok();
        });
    ASSERT_TRUE(router->rx_from_side(announce("LEFT", 1, {endpoint}), left).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("RIGHT", 1, {endpoint}), right).is_ok());
    ASSERT_TRUE(router->set_source_route_mode(ingress, RouteSelectionMode::Fanout).is_ok());
    ASSERT_TRUE(router->rx_from_side(f32_packet(ty, {1.0f, 2.0f, 3.0f}, {endpoint}, 2), ingress).is_ok());
    EXPECT_EQ(seen_left->load(), 1u);
    EXPECT_EQ(seen_right->load(), 1u);
}

TEST(RoutingDiscoveryRuntimeRoutes, RouterTypedRoutesStillRespectBaseRouteDisables) {
    ensure_common_test_schema();
    PacketLog seen_a, seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());
    const DataType gps = DataType::named("GPS_DATA");

    ASSERT_TRUE(router->set_typed_route(std::nullopt, gps, side_b, true).is_ok());
    ASSERT_TRUE(router->set_route(std::nullopt, side_b, false).is_ok());

    EXPECT_TRUE(router->tx(f32_packet(gps, {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("RADIO")}, 1)).is_err());
    EXPECT_TRUE(seen_a.snapshot().empty());
    EXPECT_TRUE(seen_b.snapshot().empty());
    (void)side_a;
}

TEST(RoutingDiscoveryRuntimeRoutes, RouterWeightedRouteModeSplitsDiscoveredPathsByWeight) {
    ensure_common_test_schema();
    PacketLog seen_a, seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());
    const DataEndpoint radio = DataEndpoint::named("RADIO");

    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_A", 0, {radio}), side_a).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_B", 1, {radio}), side_b).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_a, 2).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_b, 1).is_ok());

    for (uint64_t seq = 0; seq < 6; ++seq) {
        const float s = static_cast<float>(seq);
        ASSERT_TRUE(
            router->tx(f32_packet(DataType::named("IMU_DATA"), {s, s + 1, s + 2, s + 3, s + 4, s + 5}, {radio}, seq))
                .is_ok());
    }
    EXPECT_EQ(seen_a.snapshot().size(), 4u);
    EXPECT_EQ(seen_b.snapshot().size(), 2u);
}

TEST(RoutingDiscoveryRuntimeRoutes, RouterDiscoveryDefaultsToAdaptiveLoadBalancing) {
    ensure_common_test_schema();
    ensure_topology_test_schema();

    ManualClock clock;
    auto armed = std::make_shared<std::atomic<bool>>(false);
    auto seen_a = std::make_shared<std::atomic<size_t>>(0);
    auto seen_b = std::make_shared<std::atomic<size_t>>(0);
    const DataType imu = DataType::named("IMU_DATA");

    auto router = Router::new_with_clock(RouterConfig{}, clock.boxed());
    const RouterSideId side_a = router->add_side_packet("A", [seen_a, clock, imu](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == imu) seen_a->fetch_add(1);
        clock.advance(1);
        return Ok();
    });
    const RouterSideId side_b =
        router->add_side_packet("B", [seen_b, clock, armed, imu](const Packet& pkt) -> Result<void> {
            if (pkt.data_type() == imu) seen_b->fetch_add(1);
            const uint64_t delay_ms = (armed->load() && pkt.data_type() == imu) ? 4 : 1;
            clock.advance(delay_ms);
            return Ok();
        });
    ASSERT_TRUE(router->set_side_egress_enabled(side_a, false).is_ok());
    ASSERT_TRUE(router->set_side_egress_enabled(side_b, false).is_ok());

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_A", 0, {radio}), side_a).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_B", 1, {radio}), side_b).is_ok());
    ASSERT_TRUE(router->set_side_egress_enabled(side_a, true).is_ok());
    ASSERT_TRUE(router->set_side_egress_enabled(side_b, true).is_ok());
    seen_a->store(0);
    seen_b->store(0);
    armed->store(true);

    for (uint64_t seq = 0; seq < 24; ++seq) {
        const float s = static_cast<float>(seq);
        ASSERT_TRUE(router->tx(f32_packet(imu, {s, s + 1, s + 2, s + 3, s + 4, s + 5}, {radio}, seq)).is_ok());
    }

    const size_t a = seen_a->load();
    const size_t b = seen_b->load();
    EXPECT_EQ(a + b, 24u);
    EXPECT_GT(a, b) << "expected faster side to receive more traffic: a=" << a << ", b=" << b;
    EXPECT_GT(b, 0u) << "expected adaptive balancing instead of failover";

    const diagnostics::RuntimeStatsSnapshot stats = router->export_runtime_stats();
    const diagnostics::RuntimeSideStats* side_a_stats = nullptr;
    const diagnostics::RuntimeSideStats* side_b_stats = nullptr;
    for (const auto& side : stats.sides) {
        if (side.side_name == "A") side_a_stats = &side;
        if (side.side_name == "B") side_b_stats = &side;
    }
    ASSERT_NE(side_a_stats, nullptr);
    ASSERT_NE(side_b_stats, nullptr);
    EXPECT_GT(side_a_stats->adaptive.estimated_capacity_bps, side_b_stats->adaptive.estimated_capacity_bps)
        << "expected adaptive capacity estimate to favor faster side";
}

}  // namespace sedsnet::routing_test
