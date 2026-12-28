// Port of upstream src/tests/router_tests/discovery_tests/route_selection.rs:
// discovery-driven route selection for best-effort and reliable traffic.
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::build_discovery_announce;
using discovery::build_discovery_topology;
using discovery::TopologyBoardNode;
using router::EndpointHandler;

void ensure_topology_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto radio = DataEndpoint::try_named("RADIO");
        if (!radio) radio = config::register_endpoint_with_description("RADIO", "test radio endpoint", false).value();
        auto sd_card = DataEndpoint::try_named("SD_CARD");
        if (!sd_card) {
            sd_card = config::register_endpoint_with_description("SD_CARD", "test sd endpoint", false).value();
        }
        if (!DataType::try_named("GPS_DATA")) {
            const DataEndpoint eps[] = {*radio, *sd_card};
            ASSERT_TRUE(config::register_data_type_with_description(
                            "GPS_DATA", "test gps data type",
                            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps,
                            ReliableMode::None, 1)
                            .is_ok());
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
            const DataEndpoint eps[] = {*gs, *actuator};
            ASSERT_TRUE(config::register_data_type_with_description(
                            "RELIABLE_COMMAND_TEST", "test reliable command type",
                            MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps,
                            ReliableMode::Ordered, 1)
                            .is_ok());
        }
    });
    return DataType::named("RELIABLE_COMMAND_TEST");
}

/// `router.debug_end_to_end_pending_destination_count(packet_id)` (cfg(test)
/// upstream).
std::optional<size_t> pending_destination_count(const Router& router, uint64_t packet_id) {
    auto st = router.state.lock();
    auto it = st->end_to_end_reliable_tx.find(packet_id);
    if (it == st->end_to_end_reliable_tx.end()) return std::nullopt;
    return it->second->pending_destinations.size();
}

Packet announce(std::string_view sender, uint64_t ts, std::initializer_list<DataEndpoint> eps) {
    return build_discovery_announce(sender, ts, std::span<const DataEndpoint>(eps.begin(), eps.size())).value();
}

Packet gps(float a, float b, float c, uint64_t ts) {
    const float vals[] = {a, b, c};
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    return Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, ts).value();
}

Packet single(DataType ty, float v, std::initializer_list<DataEndpoint> eps, uint64_t ts) {
    const float vals[] = {v};
    return Packet::from_f32_slice(ty, vals, std::span<const DataEndpoint>(eps.begin(), eps.size()), ts).value();
}

TopologyBoardNode board(std::string_view id, std::vector<DataEndpoint> eps, std::vector<std::string> connections) {
    TopologyBoardNode node;
    node.sender_id = std::string(id);
    node.reachable_endpoints = std::move(eps);
    node.connections = std::move(connections);
    return node;
}

auto ok_packet = [](const Packet&) -> Result<void> { return Ok(); };

size_t gps_count(const PacketLog& log) { return count_packets_of_type(log.snapshot(), DataType::named("GPS_DATA")); }

}  // namespace

TEST(RoutingDiscoveryRouteSelection, RouterUsesDiscoveryRoutesForOutboundPackets) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_A", 0, {DataEndpoint::named("RADIO")}), side_a).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->tx(gps(1.0f, 2.0f, 3.0f, 1)).is_ok());

    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 0u);
}

TEST(RoutingDiscoveryRouteSelection, RouterPrefersDirectTopologyPathOverReflectedRoute) {
    ensure_topology_test_schema();
    PacketLog direct_seen;
    PacketLog reflected_seen;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId direct = router->add_side_packet("UMBILICAL", direct_seen.handler());
    const RouterSideId reflected = router->add_side_packet("ROCKET", reflected_seen.handler());
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");

    struct Announcer {
        RouterSideId side;
        std::string_view name;
        std::vector<TopologyBoardNode> boards;
    };
    const std::vector<Announcer> announcers = {
        {direct,
         "GATEWAY",
         {board("GATEWAY", {}, {"VALVE"}), board("VALVE", {endpoint}, {"GATEWAY"})}},
        {reflected,
         "RF",
         {board("RF", {}, {"GROUND"}), board("GROUND", {}, {"RF", "GATEWAY"}),
          board("GATEWAY", {}, {"GROUND", "VALVE"}), board("VALVE", {endpoint}, {"GATEWAY"})}},
    };
    for (const Announcer& a : announcers) {
        ASSERT_TRUE(router->rx_from_side(announce(a.name, 1, {endpoint}), a.side).is_ok());
        ASSERT_TRUE(router->rx_from_side(build_discovery_topology(a.name, 2, a.boards).value(), a.side).is_ok());
    }
    direct_seen.clear();
    reflected_seen.clear();

    const std::vector<uint8_t> payload(12, 0);
    ASSERT_TRUE(router
                    ->tx(Packet::make(DataType::named("GPS_DATA"), std::span<const DataEndpoint>(&endpoint, 1),
                                      "GROUND", 3, sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)))
                             .value())
                    .is_ok());

    EXPECT_EQ(gps_count(direct_seen), 1u);
    EXPECT_EQ(gps_count(reflected_seen), 0u);
}

TEST(RoutingDiscoveryRouteSelection, DiscoveryUsesSplitHorizonForReachableEndpoints) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_A", 0, {DataEndpoint::named("RADIO")}), side_a).is_ok());
    seen_a.clear();
    seen_b.clear();
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());

    auto decode_address = [](const PacketLog& log) {
        for (const Packet& pkt : log.snapshot()) {
            if (pkt.data_type() == DataType::DISCOVERY_ADDRESS) return discovery::decode_discovery_address(pkt).value();
        }
        ADD_FAILURE() << "no DiscoveryAddress";
        return discovery::AddressAdvertisement{};
    };
    auto contains_radio = [](const discovery::AddressAdvertisement& ad) {
        const auto& eps = ad.reachable_endpoints;
        return std::find(eps.begin(), eps.end(), DataEndpoint::named("RADIO")) != eps.end();
    };
    EXPECT_FALSE(contains_radio(decode_address(seen_a)));
    EXPECT_TRUE(contains_radio(decode_address(seen_b)));
}

TEST(RoutingDiscoveryRouteSelection, DiscoveryAdvertisementsAreRepublishedHopByHop) {
    ensure_topology_test_schema();
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("BRIDGE"), zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", ok_packet);
    router->add_side_packet("B", seen_b.handler());
    const std::vector<TopologyBoardNode> remote_topology = {board("REMOTE_A", {DataEndpoint::named("RADIO")}, {})};

    ASSERT_TRUE(
        router->rx_from_side(build_discovery_topology("REMOTE_A", 1, remote_topology).value(), side_a).is_ok());
    for (const Packet& packet : seen_b.snapshot()) {
        EXPECT_TRUE(packet.data_type() != DataType::DISCOVERY_TOPOLOGY || packet.sender() != "REMOTE_A")
            << "an original remote advertisement must not be reflected as adjacent";
    }

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    const std::vector<Packet> seen = seen_b.snapshot();
    const Packet* aggregate = nullptr;
    for (const Packet& packet : seen) {
        if (packet.data_type() == DataType::DISCOVERY_TOPOLOGY) {
            aggregate = &packet;
            break;
        }
    }
    ASSERT_NE(aggregate, nullptr) << "bridge did not publish its aggregate topology";
    EXPECT_EQ(aggregate->sender(), "BRIDGE");
    bool has_remote = false;
    // Bind the decoded boards to a local: range-for over `temporary.value()` would
    // iterate a reference into the destroyed Result (no lifetime extension).
    const std::vector<TopologyBoardNode> boards = discovery::decode_discovery_topology(*aggregate).value();
    for (const auto& b : boards) {
        has_remote = has_remote || b.sender_id == "REMOTE_A";
    }
    EXPECT_TRUE(has_remote);
}

TEST(RoutingDiscoveryRouteSelection, DiscoveredNetworkVariableOwnerAvoidsEndpointFanout) {
    ensure_topology_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");

    PacketLog owner_announcements;
    auto owner = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(ep, ok_packet)}).with_sender("OWNER"), zero_clock());
    ASSERT_TRUE(owner->enable_managed_variable(ty).is_ok());
    owner->add_side_packet("uplink", owner_announcements.handler());
    ASSERT_TRUE(owner->announce_discovery().is_ok());
    ASSERT_TRUE(owner->process_all_queues().is_ok());

    PacketLog non_owner_announcements;
    auto non_owner = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(ep, ok_packet)}).with_sender("NON_OWNER"),
        zero_clock());
    non_owner->add_side_packet("uplink", non_owner_announcements.handler());
    ASSERT_TRUE(non_owner->announce_discovery().is_ok());
    ASSERT_TRUE(non_owner->process_all_queues().is_ok());

    PacketLog owner_tx;
    PacketLog other_tx;
    auto source = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId owner_side = source->add_side_packet("owner", owner_tx.handler());
    const RouterSideId other_side = source->add_side_packet("other", other_tx.handler());
    for (const Packet& packet : owner_announcements.snapshot()) {
        ASSERT_TRUE(source->rx_from_side(packet, owner_side).is_ok());
    }
    for (const Packet& packet : non_owner_announcements.snapshot()) {
        ASSERT_TRUE(source->rx_from_side(packet, other_side).is_ok());
    }
    owner_tx.clear();
    other_tx.clear();

    ASSERT_TRUE(source->enable_managed_variable(ty).is_ok());
    const float vals[] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(source->set_network_variable(Packet::from_f32_slice(ty, vals, std::span<const DataEndpoint>(&ep, 1), 1)
                                                 .value())
                    .is_ok());
    EXPECT_EQ(count_packets_of_type(owner_tx.snapshot(), ty), 1u);
    EXPECT_EQ(count_packets_of_type(other_tx.snapshot(), ty), 0u);
}

TEST(RoutingDiscoveryRouteSelection, QueuedDiscoveryIsProcessedBeforeQueuedTelemetryRouting) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_queue_from_side(announce("REMOTE_A", 0, {DataEndpoint::named("RADIO")}), side_a).is_ok());
    ASSERT_TRUE(router->tx_queue(gps(1.0f, 2.0f, 3.0f, 1)).is_ok());

    ASSERT_TRUE(router->process_tx_queue().is_ok());

    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 0u);
}

namespace {

struct OverlapFixture {
    DataType reliable_ty;
    DataEndpoint gs;
    DataEndpoint actuator;
    PacketLog seen_a;
    PacketLog seen_b;
    PacketLog seen_c;
    std::shared_ptr<Router> router;

    OverlapFixture() {
        ensure_topology_test_schema();
        reliable_ty = ensure_reliable_overlap_test_schema();
        gs = DataEndpoint::named("GROUND_STATION");
        actuator = DataEndpoint::named("ACTUATOR_BOARD");
        const DataEndpoint radio = DataEndpoint::named("RADIO");
        router = Router::new_with_clock(RouterConfig{}, zero_clock());
        const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
        const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());
        const RouterSideId side_c = router->add_side_packet("C", seen_c.handler());
        EXPECT_TRUE(router->rx_from_side(announce("GS_ONLY", 0, {gs}), side_a).is_ok());
        EXPECT_TRUE(router->rx_from_side(announce("BEST_HOLDER", 0, {gs, actuator}), side_b).is_ok());
        EXPECT_TRUE(router->rx_from_side(announce("UNRELATED", 0, {radio}), side_c).is_ok());
        seen_a.clear();
        seen_b.clear();
        seen_c.clear();
    }

    void expect_best_holder_only() const {
        EXPECT_EQ(count_packets_of_type(seen_a.snapshot(), reliable_ty), 0u);
        EXPECT_EQ(count_packets_of_type(seen_b.snapshot(), reliable_ty), 1u);
        EXPECT_EQ(count_packets_of_type(seen_c.snapshot(), reliable_ty), 0u);
    }
};

}  // namespace

TEST(RoutingDiscoveryRouteSelection, ReliableImmediateTxPrefersHighestOverlapDiscoveredHolder) {
    OverlapFixture f;
    ASSERT_TRUE(f.router->tx(single(f.reliable_ty, 9.0f, {f.gs, f.actuator}, 1)).is_ok());
    f.expect_best_holder_only();
}

TEST(RoutingDiscoveryRouteSelection, ReliableQueuedTxPrefersHighestOverlapDiscoveredHolder) {
    OverlapFixture f;
    ASSERT_TRUE(f.router->tx_queue(single(f.reliable_ty, 7.0f, {f.gs, f.actuator}, 2)).is_ok());
    ASSERT_TRUE(f.router->process_tx_queue().is_ok());
    f.expect_best_holder_only();
}

TEST(RoutingDiscoveryRouteSelection, ReliableTrackingIgnoresLocalEndpointOnlyDiscoveryAnnouncers) {
    ensure_topology_test_schema();
    const DataType reliable_ty = ensure_reliable_overlap_test_schema();
    const DataEndpoint gs = DataEndpoint::named("GROUND_STATION");
    const DataEndpoint actuator = DataEndpoint::named("ACTUATOR_BOARD");

    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(gs, ok_packet)}).with_sender("SRC"),
        StepClock::new_box(0, 0));
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = false;
    const RouterSideId side =
        router->add_side_packed_with_options("link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);

    ASSERT_TRUE(router->rx_from_side(announce("GS_ONLY", 0, {gs}), side).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("ACTUATOR_ONLY", 0, {actuator}), side).is_ok());

    const Packet pkt = single(reliable_ty, 3.0f, {gs, actuator}, 10);
    const uint64_t packet_id = pkt.packet_id();
    ASSERT_TRUE(router->tx(pkt).is_ok());

    EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(1))
        << "local-only endpoint announcers must not create phantom end-to-end ack expectations";
}

TEST(RoutingDiscoveryRouteSelection, ReliableCommandReResolvesAtAnAggregatedDiscoveryNextHop) {
    ensure_topology_test_schema();
    const DataType reliable_ty = ensure_reliable_overlap_test_schema();
    const DataEndpoint gs = DataEndpoint::named("GROUND_STATION");
    const DataEndpoint actuator = DataEndpoint::named("ACTUATOR_BOARD");

    FrameLog source_to_gateway;
    PacketLog delivered;

    auto source = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(gs, ok_packet)}).with_sender("GS"), zero_clock());
    auto gateway = Router::new_with_clock(RouterConfig{}.with_sender("GW"), zero_clock());
    const RouterSideId source_side = source->add_side_packed("gateway", source_to_gateway.handler());
    const RouterSideId gateway_uplink =
        gateway->add_side_packed("source", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const RouterSideId gateway_child = gateway->add_side_packet("child", delivered.handler());

    ASSERT_TRUE(source->rx_from_side(announce("GW", 0, {actuator}), source_side).is_ok());
    discovery::AddressAdvertisement child_address;
    child_address.hostname = "AB";
    child_address.address = 42;
    child_address.requested_address = 0;
    child_address.mode = discovery::ADDRESS_MODE_DYNAMIC;
    child_address.state = discovery::ADDRESS_STATE_APPROVED;
    child_address.birth_ms = 0;
    child_address.owner_hash = 42;
    child_address.reachable_endpoints = {actuator};
    child_address.link_capabilities = discovery::LinkCapabilities{1, 0, discovery::LINK_PROFILE_CANONICAL, 0, 0, 0};
    ASSERT_TRUE(
        gateway->rx_from_side(discovery::build_discovery_address("AB", 0, child_address).value(), gateway_child)
            .is_ok());
    source_to_gateway.clear();
    delivered.clear();

    ASSERT_TRUE(source->tx(single(reliable_ty, 1.0f, {gs, actuator}, 1)).is_ok());
    for (const auto& frame : source_to_gateway.take()) {
        ASSERT_TRUE(gateway->rx_packed_from_side(frame, gateway_uplink).is_ok());
    }

    EXPECT_EQ(count_packets_of_type(delivered.snapshot(), reliable_ty), 1u);
}

}  // namespace sedsnet::routing_test
