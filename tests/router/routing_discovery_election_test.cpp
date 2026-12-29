// Port of upstream src/tests/router_tests/discovery_tests/election_and_recovery.rs:
// discovery-master election, topology recovery and unknown-endpoint flooding.
#include <algorithm>

#include "routing_discovery_helpers.hpp"
#include "routing_relay_support.hpp"

namespace sedsnet::routing_test {
namespace {

using namespace sedsnet::discovery;

TopologyBoardNode board(std::string id, std::vector<std::string> connections,
                        std::vector<DataEndpoint> endpoints = {}) {
    return TopologyBoardNode{std::move(id), std::move(endpoints), {}, std::move(connections)};
}

bool any_topology_from(const std::vector<Packet>& packets, std::string_view sender) {
    return std::any_of(packets.begin(), packets.end(), [&](const Packet& pkt) {
        return pkt.data_type() == DataType::DISCOVERY_TOPOLOGY && pkt.sender() == sender;
    });
}

bool any_of_type(const std::vector<Packet>& packets, DataType ty) {
    return std::any_of(packets.begin(), packets.end(), [&](const Packet& pkt) { return pkt.data_type() == ty; });
}

const Packet* find_type(const std::vector<Packet>& packets, DataType ty) {
    for (const Packet& pkt : packets) {
        if (pkt.data_type() == ty) return &pkt;
    }
    return nullptr;
}

Packet gps_radio_packet() {
    const float vals[] = {1.0f, 2.0f, 3.0f};
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, std::span<const DataEndpoint>(&radio, 1), 42);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

TEST(RoutingDiscoveryElection, DiscoveryMasterElectionPrefersCentralLowHopRouter) {
    const std::vector<TopologyBoardNode> boards = {
        board("A_NODE", {"B_NODE"}),
        board("B_NODE", {"A_NODE", "C_NODE"}),
        board("C_NODE", {"B_NODE"}),
    };
    EXPECT_EQ(elect_discovery_master("A_NODE", boards), "B_NODE");
}

TEST(RoutingDiscoveryElection, PreferredDiscoveryMasterRestartRequestGetsAdjacentSnapshot) {
    ensure_topology_test_schema();
    PacketLog emitted;
    auto gateway = Router::new_with_clock(RouterConfig{}.with_sender("GB").with_preferred_discovery_master("GS"),
                                          zero_clock());
    const RouterSideId side = gateway->add_side_packet("pico_i2c", emitted.handler());

    auto request = build_discovery_topology_request("GS", 1);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(gateway->rx_from_side(request.value(), side).is_ok());
    ASSERT_TRUE(gateway->process_all_queues().is_ok());

    const auto preferred = gateway->preferred_discovery_master();
    ASSERT_TRUE(preferred.has_value());
    EXPECT_EQ(preferred->view(), "GS");
    EXPECT_TRUE(any_topology_from(emitted.snapshot(), "GB"));
}

TEST(RoutingDiscoveryElection, MissingPreferredDiscoveryMasterFallsBackToNormalElection) {
    ensure_topology_test_schema();
    PacketLog emitted;
    auto gateway = Router::new_with_clock(RouterConfig{}.with_sender("GB").with_preferred_discovery_master("GS"),
                                          zero_clock());
    const RouterSideId side = gateway->add_side_packet("isolated", emitted.handler());

    auto request = build_discovery_topology_request("CLIENT", 1);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(gateway->rx_from_side(request.value(), side).is_ok());
    ASSERT_TRUE(gateway->process_all_queues().is_ok());

    EXPECT_TRUE(any_topology_from(emitted.snapshot(), "GB"));
}

TEST(RoutingDiscoveryElection, TopologyRecoveryRequestIsAnsweredOnIngressWithoutMasterIdentity) {
    ensure_topology_test_schema();
    PacketLog returned;
    PacketLog unrelated;
    auto gateway = Router::new_with_clock(RouterConfig{}.with_sender("GB").with_preferred_discovery_master("GS"),
                                          zero_clock());
    const RouterSideId host = gateway->add_side_packet("pico", returned.handler());
    const RouterSideId can = gateway->add_side_packet("can", unrelated.handler());
    const std::vector<TopologyBoardNode> boards = {board("VB", {"GS"}, {DataEndpoint::named("RADIO")})};
    auto topology = build_discovery_topology("VB", 0, boards);
    ASSERT_TRUE(topology.is_ok());
    ASSERT_TRUE(gateway->rx_from_side(topology.value(), can).is_ok());
    ASSERT_TRUE(gateway->announce_discovery().is_ok());
    ASSERT_TRUE(gateway->process_all_queues().is_ok());
    returned.clear();
    unrelated.clear();

    // The incumbent master is known, but this recovering neighbor's identity
    // advertisement was lost. A request cannot depend on already knowing it.
    auto request = build_discovery_topology_request("@addr:1234567", 1);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(gateway->rx_from_side(request.value(), host).is_ok());
    ASSERT_TRUE(gateway->process_all_queues().is_ok());
    const std::vector<Packet> packets = returned.snapshot();
    const Packet* response = find_type(packets, DataType::DISCOVERY_TOPOLOGY);
    ASSERT_NE(response, nullptr) << "adjacent router must answer recovery even when it is not master";
    auto update = decode_discovery_topology_update(*response);
    ASSERT_TRUE(update.is_ok());
    EXPECT_FALSE(update->incremental) << "a restarted receiver needs the full baseline";
    EXPECT_TRUE(std::any_of(update->boards.begin(), update->boards.end(),
                            [](const TopologyBoardNode& b) { return b.sender_id == "VB"; }));
    EXPECT_FALSE(any_of_type(unrelated.snapshot(), DataType::DISCOVERY_TOPOLOGY))
        << "recovery response must not flood the CAN side";
}

TEST(RoutingDiscoveryElection, CompactSenderResolvesFromBridgeConnectionOnlyTopology) {
    const std::vector<TopologyBoardNode> boards = {board("GB", {"AB", "DAQ", "VB"})};
    auto topology_packet = build_discovery_topology("GB", 1, boards);
    ASSERT_TRUE(topology_packet.is_ok());

    auto router = Router::new_with_clock(RouterConfig{}.with_hostname("GS"), zero_clock());
    const RouterSideId ingress = router->add_side_packet("pico_i2c", drop_packets());
    ASSERT_TRUE(router->rx_from_side(topology_packet.value(), ingress).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());

    for (const char* sender : {"AB", "DAQ", "VB"}) {
        const uint32_t address = packet::sender_address_u32(sender);
        auto resolved = router->resolve_address(address);
        ASSERT_TRUE(resolved.has_value()) << "missing compact identity for " << sender;
        EXPECT_EQ(resolved->hostname.view(), sender);
    }
}

TEST(RoutingDiscoveryElection, MissingTopologyBaselineRetriesBoundedRecoveryUntilFullSnapshotArrives) {
    ensure_topology_test_schema();
    PacketLog sent;
    auto source = Router::new_with_clock(RouterConfig{}.with_sender("GB"), zero_clock());
    source->add_side_packet("pico", sent.handler());
    const RouterSideId can = source->add_side_packet("can", drop_packets());
    {
        const std::vector<TopologyBoardNode> boards = {board("VB", {"AB", "DAQ"}, {DataEndpoint::named("RADIO")})};
        auto topology = build_discovery_topology("VB", 0, boards);
        ASSERT_TRUE(topology.is_ok());
        ASSERT_TRUE(source->rx_from_side(topology.value(), can).is_ok());
    }
    ASSERT_TRUE(source->announce_discovery().is_ok());
    ASSERT_TRUE(source->process_all_queues().is_ok());
    const std::vector<Packet> packets = sent.snapshot();
    const Packet* address_ptr = find_type(packets, DataType::DISCOVERY_ADDRESS);
    const Packet* full_ptr = find_type(packets, DataType::DISCOVERY_TOPOLOGY);
    ASSERT_NE(address_ptr, nullptr);
    ASSERT_NE(full_ptr, nullptr);
    const Packet address = *address_ptr;
    const Packet full = *full_ptr;

    SharedClock now_ms;
    auto requests = std::make_shared<std::atomic<size_t>>(0);
    auto relay_requests = std::make_shared<std::atomic<size_t>>(0);
    auto receiver = Router::new_with_clock(RouterConfig{}.with_sender("GS"), now_ms.boxed());
    auto relay = new_relay(now_ms.boxed());
    const RouterSideId side = receiver->add_side_packet("pico", [requests](const Packet& p) -> Result<void> {
        if (p.data_type() == DataType::DISCOVERY_TOPOLOGY_REQUEST) requests->fetch_add(1);
        return Ok();
    });
    const RelaySideId relay_side = relay->add_side_packet("pico", [relay_requests](const Packet& p) -> Result<void> {
        if (p.data_type() == DataType::DISCOVERY_TOPOLOGY_REQUEST) relay_requests->fetch_add(1);
        return Ok();
    });
    // Drop the initial full topology but deliver the aggregate address. The
    // bridge is alive; its downstream identities are not yet a valid baseline.
    ASSERT_TRUE(receiver->rx_from_side(address, side).is_ok());
    ASSERT_TRUE(relay->rx_from_side(relay_side, address).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    ASSERT_TRUE(receiver->poll_discovery().is_ok());
    ASSERT_TRUE(relay->poll_discovery().is_ok());
    for (size_t expected : {size_t{1}, size_t{2}}) {
        now_ms.set(1'000 + (static_cast<uint64_t>(expected) - 1) * 5'000);
        ASSERT_TRUE(receiver->poll_discovery().is_ok());
        ASSERT_TRUE(relay->poll_discovery().is_ok());
        ASSERT_TRUE(receiver->process_all_queues().is_ok());
        ASSERT_TRUE(relay->process_all_queues().is_ok());
        EXPECT_EQ(requests->load(), expected) << "router must repair missing baseline";
        EXPECT_EQ(relay_requests->load(), expected) << "relay must repair missing baseline";
        for (int i = 0; i < 10; ++i) {
            ASSERT_TRUE(receiver->poll_discovery().is_ok());
            ASSERT_TRUE(relay->poll_discovery().is_ok());
            ASSERT_TRUE(receiver->process_all_queues().is_ok());
            ASSERT_TRUE(relay->process_all_queues().is_ok());
        }
        EXPECT_EQ(requests->load(), expected) << "polling must not flood requests";
        EXPECT_EQ(relay_requests->load(), expected);
    }
    ASSERT_TRUE(receiver->rx_from_side(full, side).is_ok());
    ASSERT_TRUE(relay->rx_from_side(relay_side, full).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    now_ms.set(11'000);
    ASSERT_TRUE(receiver->poll_discovery().is_ok());
    ASSERT_TRUE(relay->poll_discovery().is_ok());
    ASSERT_TRUE(receiver->process_all_queues().is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_EQ(requests->load(), 2u) << "recovery must stop after full snapshot";
    EXPECT_EQ(relay_requests->load(), 2u);
    for (const char* name : {"VB", "AB", "DAQ"}) {
        auto resolved = receiver->resolve_address(packet::sender_address_u32(name));
        ASSERT_TRUE(resolved.has_value());
        EXPECT_EQ(resolved->hostname.view(), name)
            << "recovery must restore downstream packet attribution, not just bridge liveness";
    }
}

TEST(RoutingDiscoveryElection, RelayAnswersRecoveryRequestWithFullIngressSnapshot) {
    ensure_topology_test_schema();
    PacketLog returned;
    PacketLog unrelated;
    auto relay = new_relay(zero_clock());
    const RelaySideId host = relay->add_side_packet("pico", returned.handler());
    const RelaySideId can = relay->add_side_packet("can", unrelated.handler());
    {
        const std::vector<TopologyBoardNode> boards = {board("VB", {}, {DataEndpoint::named("RADIO")})};
        auto topology = build_discovery_topology("VB", 0, boards);
        ASSERT_TRUE(topology.is_ok());
        ASSERT_TRUE(relay->rx_from_side(can, topology.value()).is_ok());
    }
    ASSERT_TRUE(relay->announce_discovery().is_ok());
    // Drain both the queued ingress and its normal incremental announcements
    // before observing traffic caused by the explicit recovery request.
    for (int i = 0; i < 8; ++i) ASSERT_TRUE(relay->process_all_queues().is_ok());
    returned.clear();
    unrelated.clear();
    auto request = build_discovery_topology_request("GS", 1);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(relay->rx_from_side(host, request.value()).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    const std::vector<Packet> packets = returned.snapshot();
    const Packet* reply = find_type(packets, DataType::DISCOVERY_TOPOLOGY);
    ASSERT_NE(reply, nullptr);
    auto update = decode_discovery_topology_update(*reply);
    ASSERT_TRUE(update.is_ok());
    EXPECT_FALSE(update->incremental);
    EXPECT_TRUE(std::any_of(update->boards.begin(), update->boards.end(),
                            [](const TopologyBoardNode& b) { return b.sender_id == "VB"; }));
    EXPECT_FALSE(any_of_type(unrelated.snapshot(), DataType::DISCOVERY_TOPOLOGY));
}

TEST(RoutingDiscoveryElection, RelayDiscoveryKeepsDownstreamNodesBehindTheBridge) {
    ensure_topology_test_schema();
    PacketLog sent;
    auto relay = new_relay(zero_clock());
    relay->set_sender("GB");
    relay->add_side_packet("pico", sent.handler());
    const RelaySideId can = relay->add_side_packet("can", drop_packets());
    {
        const std::vector<TopologyBoardNode> boards = {board("VB", {}, {DataEndpoint::named("RADIO")})};
        auto topology = build_discovery_topology("VB", 0, boards);
        ASSERT_TRUE(topology.is_ok());
        ASSERT_TRUE(relay->rx_from_side(can, topology.value()).is_ok());
    }
    for (int i = 0; i < 8; ++i) ASSERT_TRUE(relay->process_all_queues().is_ok());
    const std::vector<Packet> packets = sent.snapshot();
    EXPECT_FALSE(any_topology_from(packets, "VB"))
        << "forwarding a downstream advertisement makes it falsely appear directly attached";
    bool advertised = false;
    for (const Packet& p : packets) {
        if (p.data_type() != DataType::DISCOVERY_TOPOLOGY || p.sender() != "GB") continue;
        auto update = decode_discovery_topology_update(p);
        ASSERT_TRUE(update.is_ok());
        advertised = advertised || std::any_of(update->boards.begin(), update->boards.end(),
                                               [](const TopologyBoardNode& b) { return b.sender_id == "VB"; });
    }
    EXPECT_TRUE(advertised) << "the bridge must advertise its retained downstream topology instead";
}

TEST(RoutingDiscoveryElection, DiscoveryMasterElectionUsesDeterministicTiebreaksAndFailsOver) {
    const std::vector<TopologyBoardNode> symmetric_ring = {
        board("A_NODE", {"B_NODE", "D_NODE"}),
        board("B_NODE", {"A_NODE", "C_NODE"}),
        board("C_NODE", {"B_NODE", "D_NODE"}),
        board("D_NODE", {"A_NODE", "C_NODE"}),
    };
    EXPECT_EQ(elect_discovery_master("D_NODE", symmetric_ring), "A_NODE");

    const std::vector<TopologyBoardNode> failed_over_ring = {
        board("B_NODE", {"C_NODE"}),
        board("C_NODE", {"B_NODE", "D_NODE"}),
        board("D_NODE", {"C_NODE"}),
    };
    EXPECT_EQ(elect_discovery_master("D_NODE", failed_over_ring), "C_NODE");
}

TEST(RoutingDiscoveryElection, UnknownRemoteEndpointDoesNotFloodWithoutDiscoveryRoute) {
    ensure_common_test_schema();
    ensure_topology_test_schema();

    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    EXPECT_TRUE(router->tx(gps_radio_packet()).is_err());

    EXPECT_TRUE(seen_a.snapshot().empty());
    EXPECT_TRUE(seen_b.snapshot().empty());
}

TEST(RoutingDiscoveryElection, UnknownRemoteEndpointDoesNotFallbackToSingleSideAfterTopologyExists) {
    ensure_common_test_schema();
    ensure_topology_test_schema();

    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side = router->add_side_packet("RADIO", seen.handler());
    const DataEndpoint sd = DataEndpoint::named("SD_CARD");
    auto announce = build_discovery_announce("REMOTE_SD", 0, std::span<const DataEndpoint>(&sd, 1));
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(router->rx_from_side(announce.value(), side).is_ok());

    EXPECT_TRUE(router->tx(gps_radio_packet()).is_err());

    EXPECT_TRUE(seen.snapshot().empty());
}

}  // namespace
}  // namespace sedsnet::routing_test
