// Port of upstream src/tests/router_tests/discovery_tests/ownership.rs:
// endpoint and managed-variable ownership across gateways, and topology
// requests.
#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

#include "routing_discovery_fixtures.hpp"
#include "routing_relay_support.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::TopologyBoardNode;
using Slot = std::shared_ptr<std::optional<RouterSideId>>;

Slot new_slot() { return std::make_shared<std::optional<RouterSideId>>(); }

// A packed side handler forwarding into `peer` on the side stored in `slot`
// (once it is known), optionally recording every frame.
ArcFn<Result<void>(std::span<const uint8_t>)> forward_to(std::shared_ptr<Router> peer, Slot slot,
                                                          std::optional<FrameLog> log = std::nullopt) {
    return [peer, slot, log](std::span<const uint8_t> bytes) -> Result<void> {
        if (log) {
            std::lock_guard<std::mutex> lock(*log->mu);
            log->frames->emplace_back(bytes.begin(), bytes.end());
        }
        if (*slot) SEDS_TRY(peer->rx_packed_from_side(bytes, **slot));
        return Ok();
    };
}

bool has_board(const std::vector<TopologyBoardNode>& boards, std::string_view sender) {
    return std::any_of(boards.begin(), boards.end(), [&](const auto& b) { return b.sender_id == sender; });
}

discovery::LinkCapabilities canonical_caps() {
    discovery::LinkCapabilities caps;
    caps.version = 1;
    caps.flags = 0;
    caps.profile = discovery::LINK_PROFILE_CANONICAL;
    return caps;
}

TopologyBoardNode board(std::string sender, std::vector<DataEndpoint> eps, std::vector<std::string> sources,
                        std::vector<std::string> connections) {
    TopologyBoardNode node;
    node.sender_id = std::move(sender);
    node.reachable_endpoints = std::move(eps);
    node.reachable_timesync_sources = std::move(sources);
    node.connections = std::move(connections);
    return node;
}

TEST(RoutingDiscoveryOwnership, DiscoveredEndpointRoutesReliablyBackAcrossATwoSidedGateway) {
    ensure_topology_test_schema();
    const DataType reliable_ty = ensure_reliable_overlap_test_schema();
    const DataEndpoint gs_endpoint = DataEndpoint::named("GROUND_STATION");
    PacketLog delivered;

    auto gs = Router::new_with_clock(
        config_with({EndpointHandler::new_packet_handler(gs_endpoint, delivered.handler())}).with_sender("GS"),
        zero_clock());
    // Gateway also owns this schema endpoint locally. The frozen destination
    // contract must still identify it as an intermediate hop and continue
    // toward GroundStation.
    auto gateway = Router::new_with_clock(config_with({noop_handler(gs_endpoint)}).with_sender("GW"), zero_clock());
    auto valve = Router::new_with_clock(RouterConfig{}.with_sender("VB"), zero_clock());

    Slot gs_from_gateway = new_slot();
    Slot gateway_from_gs = new_slot();
    Slot gateway_from_valve = new_slot();
    Slot valve_from_gateway = new_slot();
    const RouterSideOptions opts = reliable_side();
    RouterSideOptions best_effort_opts;
    best_effort_opts.reliable_enabled = false;

    const RouterSideId gs_side = gs->add_side_packed_with_options("GS_TO_GW", forward_to(gateway, gateway_from_gs), opts);
    const RouterSideId gateway_uplink =
        gateway->add_side_packed_with_options("GW_TO_GS", forward_to(gs, gs_from_gateway), best_effort_opts);
    *gs_from_gateway = gs_side;
    *gateway_from_gs = gateway_uplink;

    const RouterSideId gateway_downlink =
        gateway->add_side_packed_with_options("GW_TO_VB", forward_to(valve, valve_from_gateway), opts);
    const RouterSideId valve_side =
        valve->add_side_packed_with_options("VB_TO_GW", forward_to(gateway, gateway_from_valve), opts);
    *valve_from_gateway = valve_side;
    *gateway_from_valve = gateway_downlink;

    ASSERT_TRUE(gs->announce_discovery().is_ok());
    ASSERT_TRUE(gateway->announce_discovery().is_ok());
    ASSERT_TRUE(valve->announce_discovery().is_ok());
    pump_routers({gs.get(), gateway.get(), valve.get()}, 24);

    const auto valve_topology = valve->export_topology();
    EXPECT_TRUE(std::any_of(valve_topology.routes.begin(), valve_topology.routes.end(), [&](const auto& route) {
        return std::find(route.reachable_endpoints.begin(), route.reachable_endpoints.end(), gs_endpoint) !=
               route.reachable_endpoints.end();
    })) << "Valve must discover the GroundStation endpoint through Gateway";

    ASSERT_TRUE(valve->tx(f32_packet(reliable_ty, {1.0f}, {gs_endpoint}, 10)).is_ok());
    pump_routers({valve.get(), gateway.get(), gs.get()}, 24);
    EXPECT_EQ(delivered.snapshot().size(), 1u);
}

TEST(RoutingDiscoveryOwnership, ManagedVariableReachesEveryOwnerBehindATwoSidedRouter) {
    ensure_topology_test_schema();
    // Network variables use their frozen destination contract for end-to-end
    // delivery; they do not need to consume hop-reliable sequencing state on
    // every transport.
    const DataType ty = ensure_managed_variable_test_schema();
    // A network variable's schema endpoint is descriptive metadata; ownership
    // is advertised independently through discovery. No board registers this
    // endpoint as a normal packet handler.
    const DataEndpoint endpoint = DataEndpoint::named("SD_CARD");
    auto gs = Router::new_with_clock(RouterConfig{}.with_sender("GS"), zero_clock());
    auto rf = Router::new_with_clock(RouterConfig{}.with_sender("RF"), zero_clock());
    auto power = Router::new_with_clock(RouterConfig{}.with_sender("PB"), zero_clock());
    auto flight = Router::new_with_clock(RouterConfig{}.with_sender("FC"), zero_clock());

    auto observed = [&](const std::shared_ptr<Router>& router) {
        auto values = std::make_shared<std::vector<float>>();
        EXPECT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
        EXPECT_TRUE(router
                        ->on_network_variable_update(ty,
                                                     [values](const Packet& packet) -> Result<void> {
                                                         SEDS_TRY_ASSIGN(auto data, packet.data_as_f32());
                                                         values->push_back(data[0]);
                                                         return Ok();
                                                     })
                        .is_ok());
        return values;
    };
    auto rf_values = observed(rf);
    auto power_values = observed(power);
    auto flight_values = observed(flight);
    ASSERT_TRUE(gs->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    {
        const auto adv = rf->export_topology().advertised_endpoints;
        EXPECT_TRUE(std::find(adv.begin(), adv.end(), endpoint) == adv.end())
            << "managed-variable metadata endpoints must not become local endpoint claims";
    }

    const RouterSideOptions reliable = reliable_side();
    RouterSideOptions best_effort;
    best_effort.reliable_enabled = false;
    rf->add_side_packed_with_options(
        "radio", [gs](std::span<const uint8_t> bytes) { return gs->rx_packed_from_side(bytes, 0); }, reliable);
    rf->add_side_packed_with_options(
        "can",
        [power, flight](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY(power->rx_packed_from_side(bytes, 0));
            return flight->rx_packed_from_side(bytes, 0);
        },
        best_effort);
    (void)gs->add_side_packed_with_options(
        "radio", [rf](std::span<const uint8_t> bytes) { return rf->rx_packed_from_side(bytes, 0); }, reliable);
    power->add_side_packed_with_options(
        "can",
        [rf, flight](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY(rf->rx_packed_from_side(bytes, 1));
            return flight->rx_packed_from_side(bytes, 0);
        },
        best_effort);
    flight->add_side_packed_with_options(
        "can",
        [rf, power](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY(rf->rx_packed_from_side(bytes, 1));
            return power->rx_packed_from_side(bytes, 0);
        },
        best_effort);

    for (const auto& router : {gs, rf, power, flight}) ASSERT_TRUE(router->announce_discovery().is_ok());
    pump_routers({gs.get(), rf.get(), power.get(), flight.get()}, 96);
    // RF has now learned the two CAN-side owners; publish its aggregate
    // split-horizon snapshot back across the radio side.
    ASSERT_TRUE(rf->announce_discovery().is_ok());
    pump_routers({gs.get(), rf.get(), power.get(), flight.get()}, 96);
    // Queue a complete control burst before servicing any router.
    const float burst[] = {1.0f, 0.0f, 1.0f};
    for (size_t index = 0; index < 3; ++index) {
        Packet packet = f32_packet(ty, {burst[index]}, {endpoint}, 100 + index).with_nonce(static_cast<uint16_t>(index + 1));
        ASSERT_TRUE(gs->set_network_variable(std::move(packet)).is_ok());
    }
    pump_routers({gs.get(), rf.get(), power.get(), flight.get()}, 256);
    EXPECT_EQ(gs->export_runtime_stats().reliable.end_to_end_pending_destination_count, 0u)
        << "managed-variable callbacks must ACK every targeted owner in a control burst";

    const std::vector<float> expected = {1.0f, 0.0f, 1.0f};
    EXPECT_EQ(*rf_values, expected);
    EXPECT_EQ(*power_values, expected);
    EXPECT_EQ(*flight_values, expected);
}

TEST(RoutingDiscoveryOwnership, AddressSummaryDoesNotReplaceDetailedEndpointOwnership) {
    ensure_topology_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("SD_CARD");
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side = router->add_side_packet("gateway-link", [](const Packet&) -> Result<void> { return Ok(); });
    discovery::AddressAdvertisement summary;
    summary.hostname = "GB";
    summary.address = 42;
    summary.requested_address = 0;
    summary.mode = discovery::ADDRESS_MODE_DYNAMIC;
    summary.state = discovery::ADDRESS_STATE_APPROVED;
    summary.birth_ms = 0;
    summary.owner_hash = 42;
    summary.reachable_endpoints = {endpoint};
    summary.link_capabilities = canonical_caps();
    const Packet address = discovery::build_discovery_address("GB", 2, summary).value();
    ASSERT_TRUE(router->rx_from_side(address, side).is_ok());

    {
        const auto summarized_route = router->export_topology().routes.at(0);
        EXPECT_EQ(summarized_route.reachable_endpoints, std::vector<DataEndpoint>{endpoint});
        EXPECT_TRUE(summarized_route.announcers.at(0).routers.empty())
            << "an aggregate address summary must select the link without inventing an owner";
    }

    const std::vector<TopologyBoardNode> boards = {board("GB", {}, {}, {"GS"}), board("GS", {endpoint}, {}, {"GB"})};
    const Packet topology = discovery::build_discovery_topology("GB", 3, boards).value();
    ASSERT_TRUE(router->rx_from_side(topology, side).is_ok());

    const auto route = router->export_topology().routes.at(0).announcers.at(0);
    auto gateway = std::find_if(route.routers.begin(), route.routers.end(), [](const auto& b) { return b.sender_id == "GB"; });
    auto groundstation =
        std::find_if(route.routers.begin(), route.routers.end(), [](const auto& b) { return b.sender_id == "GS"; });
    ASSERT_NE(gateway, route.routers.end()) << "gateway topology node";
    ASSERT_NE(groundstation, route.routers.end()) << "groundstation topology node";
    EXPECT_TRUE(gateway->reachable_endpoints.empty());
    EXPECT_EQ(groundstation->reachable_endpoints, std::vector<DataEndpoint>{endpoint});
}

TEST(RoutingDiscoveryOwnership, MinimalDiscoveryPingPreservesOwnershipUntilExplicitWithdrawal) {
    ensure_topology_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side = router->add_side_packet("gs", [](const Packet&) -> Result<void> { return Ok(); });
    auto relay = new_relay(zero_clock());
    const RelaySideId relay_side = relay->add_side_packet("gs", [](const Packet&) -> Result<void> { return Ok(); });
    for (const std::vector<DataEndpoint>& endpoints : {std::vector<DataEndpoint>{endpoint}, std::vector<DataEndpoint>{}}) {
        const std::vector<TopologyBoardNode> boards = {board("GS", endpoints, {}, {})};
        const Packet topology = discovery::build_discovery_topology("GS", 1, boards).value();
        ASSERT_TRUE(router->rx_from_side(topology, side).is_ok());
        ASSERT_TRUE(relay->rx_from_side(relay_side, topology).is_ok());
        const Packet ping = discovery::build_discovery_announce("GS", 2, {}).value();
        ASSERT_TRUE(router->rx_from_side(ping, side).is_ok());
        ASSERT_TRUE(relay->rx_from_side(relay_side, ping).is_ok());
        ASSERT_TRUE(relay->process_all_queues().is_ok());
        for (const auto& snapshot : {router->export_topology(), relay->export_topology()}) {
            const auto& routers = snapshot.routes.at(0).announcers.at(0).routers;
            auto found = std::find_if(routers.begin(), routers.end(), [](const auto& b) { return b.sender_id == "GS"; });
            ASSERT_NE(found, routers.end());
            EXPECT_EQ(found->reachable_endpoints, endpoints)
                << "empty keepalive must not erase ownership; explicit topology must still withdraw it";
        }
    }
}

TEST(RoutingDiscoveryOwnership, TopologyRequestsUseElectedMasterAndLateJoinersGetFreshTopology) {
    ensure_topology_test_schema();
    const RouterSideOptions opts = reliable_side();

    auto a = Router::new_with_clock(RouterConfig{}.with_sender("A_NODE"), zero_clock());
    auto b = Router::new_with_clock(RouterConfig{}.with_sender("B_NODE"), zero_clock());
    auto c = Router::new_with_clock(RouterConfig{}.with_sender("C_NODE"), zero_clock());

    Slot a_ingress_from_b = new_slot();
    Slot b_ingress_from_a = new_slot();
    Slot b_ingress_from_c = new_slot();
    Slot c_ingress_from_b = new_slot();

    const RouterSideId a_to_b = a->add_side_packed_with_options("A_TO_B", forward_to(b, b_ingress_from_a), opts);
    const RouterSideId b_to_a = b->add_side_packed_with_options("B_TO_A", forward_to(a, a_ingress_from_b), opts);
    *b_ingress_from_a = b_to_a;
    *a_ingress_from_b = a_to_b;

    ASSERT_TRUE(a->announce_discovery().is_ok());
    ASSERT_TRUE(b->announce_discovery().is_ok());
    pump_routers({a.get(), b.get()}, 6);

    FrameLog b_to_c_frames;
    FrameLog c_to_b_frames;
    const RouterSideId b_to_c = b->add_side_packed_with_options("B_TO_C", forward_to(c, c_ingress_from_b, b_to_c_frames), opts);
    const RouterSideId c_to_b = c->add_side_packed_with_options("C_TO_B", forward_to(b, b_ingress_from_c, c_to_b_frames), opts);
    *c_ingress_from_b = c_to_b;
    *b_ingress_from_c = b_to_c;

    EXPECT_FALSE(has_board(c->export_topology().routers, "A_NODE"));
    b_to_c_frames.clear();
    c_to_b_frames.clear();

    ASSERT_TRUE(c->request_topology().is_ok());
    ASSERT_TRUE(c->request_schema().is_ok());
    pump_routers({c.get(), b.get(), a.get(), b.get(), c.get()}, 8);

    const auto c_topology = c->export_topology();
    EXPECT_TRUE(has_board(c_topology.routers, "A_NODE") && has_board(c_topology.routers, "B_NODE") &&
                has_board(c_topology.routers, "C_NODE"));

    EXPECT_TRUE(has_board(a->export_topology().routers, "C_NODE"))
        << "topology reply propagation should update routers along the path too";

    const auto request_frames = c_to_b_frames.snapshot();
    EXPECT_TRUE(std::any_of(request_frames.begin(), request_frames.end(), [](const auto& bytes) {
        auto frame = wire_format::peek_frame_info(bytes);
        return frame.is_ok() && frame->envelope.ty == DataType::DISCOVERY_TOPOLOGY_REQUEST && frame->reliable.has_value();
    }));

    const auto frames = b_to_c_frames.snapshot();
    std::string frame_summary;
    for (const auto& bytes : frames) {
        auto frame = wire_format::peek_frame_info(bytes);
        auto pkt = wire_format::unpack_packet(bytes);
        ASSERT_TRUE(frame.is_ok());
        ASSERT_TRUE(pkt.is_ok());
        frame_summary += "(" + frame->envelope.ty.debug_string() + ", " + std::string(pkt->sender()) + ", " +
                         (frame->reliable ? "true" : "false") + ") ";
    }
    auto has_reliable = [&](DataType ty) {
        return std::any_of(frames.begin(), frames.end(), [&](const auto& bytes) {
            auto frame = wire_format::peek_frame_info(bytes);
            return frame.is_ok() && frame->envelope.ty == ty && frame->reliable.has_value();
        });
    };
    EXPECT_TRUE(has_reliable(DataType::DISCOVERY_TOPOLOGY)) << frame_summary;
    EXPECT_TRUE(has_reliable(DataType::DISCOVERY_SCHEMA)) << frame_summary;
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(RoutingDiscoveryOwnership, TimesyncLeadershipIsSeparateFromDiscoveryMasterElection) {
    const std::vector<TopologyBoardNode> boards = {
        board("A_NODE", {}, {"A_NODE"}, {"B_NODE"}),
        board("B_NODE", {}, {"B_NODE"}, {"A_NODE", "C_NODE"}),
        board("C_NODE", {}, {}, {"B_NODE"}),
    };
    EXPECT_EQ(discovery::elect_discovery_master("C_NODE", boards), "B_NODE");

    timesync::TimeSyncConfig cfg;
    cfg.role = timesync::TimeSyncRole::Consumer;
    cfg.priority = 100;
    auto tracker = timesync::TimeSyncTracker::make(cfg);
    ASSERT_TRUE(tracker.handle_announce(timesync::build_timesync_announce_with_sender("A_NODE", 1, 1'000).value(), 0).is_ok());
    ASSERT_TRUE(tracker.handle_announce(timesync::build_timesync_announce_with_sender("B_NODE", 20, 1'000).value(), 0).is_ok());

    const auto leader = tracker.leader(0, false);
    ASSERT_TRUE(leader.has_value());
    EXPECT_EQ(leader->kind, timesync::TimeSyncLeader::Kind::Remote);
    EXPECT_EQ(leader->remote.sender, "A_NODE");
}
#endif

}  // namespace
}  // namespace sedsnet::routing_test
