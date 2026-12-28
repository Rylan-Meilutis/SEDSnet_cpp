// Port of upstream src/tests/router_tests/discovery_tests/identity_and_capabilities.rs:
// compact sender identity and side link-capability advertisement.
#include <algorithm>

#include "routing_discovery_helpers.hpp"

namespace sedsnet::routing_test {
namespace {

using namespace sedsnet::discovery;

const TopologySideRoute* route_for(const TopologySnapshot& topology, RouterSideId side) {
    for (const auto& route : topology.routes) {
        if (route.side_id == side) return &route;
    }
    return nullptr;
}

TEST(RoutingDiscoveryIdentity, CompactDiscoverySenderReusesHostnameLearnedFromAddressPacket) {
    ensure_topology_test_schema();
    PacketLog emitted;
    auto source = Router::new_with_clock(
        RouterConfig::make({noop_packet_handler(DataEndpoint::named("RADIO"))}).with_hostname("GB"), zero_clock());
    source->add_side_packet("wire", emitted.handler());
    ASSERT_TRUE(source->announce_discovery().is_ok());
    ASSERT_TRUE(source->process_all_queues().is_ok());

    std::optional<Packet> address;
    for (const Packet& pkt : emitted.snapshot()) {
        if (pkt.data_type() == DataType::DISCOVERY_ADDRESS) {
            address = pkt;
            break;
        }
    }
    ASSERT_TRUE(address.has_value()) << "source did not emit an address advertisement";
    const std::string wire_sender = "@addr:" + std::to_string(packet::sender_address_u32("GB"));
    auto compact_address = Packet::make(address->data_type(), address->endpoints(), wire_sender, address->timestamp(),
                                        sedsnet::SharedSlice<uint8_t>::copy_from(address->payload()));
    ASSERT_TRUE(compact_address.is_ok());

    auto relay = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId ingress = relay->add_side_packet("ingress", drop_packets());
    ASSERT_TRUE(relay->rx_from_side(compact_address.value(), ingress).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    auto resolved = relay->resolve_address(packet::sender_address_u32("GB"));
    ASSERT_TRUE(resolved.has_value()) << "compact wire address should resolve through the learned hostname";
    EXPECT_EQ(resolved->hostname.view(), "GB");
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto compact_announce = build_discovery_announce(wire_sender, 1, std::span<const DataEndpoint>(&radio, 1));
    ASSERT_TRUE(compact_announce.is_ok());
    ASSERT_TRUE(relay->rx_from_side(compact_announce.value(), ingress).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    const TopologySnapshot topology = relay->export_topology();
    const TopologySideRoute* route = route_for(topology, ingress);
    ASSERT_NE(route, nullptr);
    ASSERT_EQ(route->announcers.size(), 1u);
    EXPECT_EQ(route->announcers[0].sender_id, "GB");
    EXPECT_NE(std::find(route->reachable_endpoints.begin(), route->reachable_endpoints.end(), radio),
              route->reachable_endpoints.end());
}

TEST(RoutingDiscoveryIdentity, CompactTopologyIdentifiesSenderByEmbeddedBoardName) {
    ensure_topology_test_schema();
    const std::string wire_sender = "@addr:" + std::to_string(packet::sender_address_u32("RF"));
    const std::vector<TopologyBoardNode> boards = {
        TopologyBoardNode{"RF", {DataEndpoint::named("RADIO")}, {}, {"PB", "FC"}},
        TopologyBoardNode{"PB", {DataEndpoint::named("RADIO")}, {}, {"RF"}},
    };
    auto topology_packet = build_discovery_topology(wire_sender, 1, boards);
    ASSERT_TRUE(topology_packet.is_ok());

    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId ingress = router->add_side_packet("radio", drop_packets());
    ASSERT_TRUE(router->rx_from_side(topology_packet.value(), ingress).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());

    const TopologySnapshot topology = router->export_topology();
    const TopologySideRoute* route = route_for(topology, ingress);
    ASSERT_NE(route, nullptr);
    ASSERT_EQ(route->announcers.size(), 1u);
    EXPECT_EQ(route->announcers[0].sender_id, "RF");
    EXPECT_TRUE(std::any_of(route->announcers[0].routers.begin(), route->announcers[0].routers.end(),
                            [](const TopologyBoardNode& board) { return board.sender_id == "RF"; }));
    auto remote = router->resolve_address(packet::sender_address_u32("PB"));
    ASSERT_TRUE(remote.has_value()) << "topology-only compact sender should resolve";
    EXPECT_EQ(remote->hostname.view(), "PB");
}

TEST(RoutingDiscoveryIdentity, DiscoveryLinkCapabilitiesRoundtrip) {
    LinkCapabilities caps;
    caps.version = 1;
    caps.flags = LINK_CAPABILITY_HEADER_TEMPLATES | LINK_CAPABILITY_CHUNKING | LINK_CAPABILITY_RELIABILITY |
                 LINK_CAPABILITY_END_TO_END_RELIABILITY | LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS;
    caps.profile = LINK_PROFILE_IPV4_LIKE;
    caps.max_frame_bytes = 64;
    caps.compact_header_target_bytes = 20;
    caps.max_side_transport_templates = 8;
    auto pkt = build_discovery_link_capabilities("NODE_A", 42, caps);
    ASSERT_TRUE(pkt.is_ok());
    EXPECT_EQ(pkt->data_type(), DataType::DISCOVERY_LINK_CAPABILITIES);
    auto decoded = decode_discovery_link_capabilities(pkt.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value(), caps);
}

TEST(RoutingDiscoveryIdentity, RouterDiscoveryAdvertisesSideLinkCapabilities) {
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    RouterSideOptions opts = RouterSideOptions{}.with_ipv4_like_compact_header_target();
    opts.reliable_enabled = true;
    opts.max_frame_bytes = 64;
    opts.max_side_transport_templates = 8;
    router->add_side_packet_with_options("RADIO", seen.handler(), opts);

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());

    const std::vector<Packet> packets = seen.snapshot();
    const Packet* caps_pkt = nullptr;
    for (const Packet& pkt : packets) {
        if (pkt.data_type() == DataType::DISCOVERY_ADDRESS) {
            caps_pkt = &pkt;
            break;
        }
    }
    ASSERT_NE(caps_pkt, nullptr) << "missing unified address discovery packet";
    auto decoded = decode_discovery_address(*caps_pkt);
    ASSERT_TRUE(decoded.is_ok());
    const LinkCapabilities caps = decoded->link_capabilities;
    EXPECT_EQ(caps.version, 1);
    EXPECT_EQ(caps.profile, LINK_PROFILE_IPV4_LIKE);
    EXPECT_EQ(caps.max_frame_bytes, 64u);
    EXPECT_EQ(caps.compact_header_target_bytes, 20u);
    EXPECT_EQ(caps.max_side_transport_templates, 8u);
    EXPECT_NE(caps.flags & LINK_CAPABILITY_HEADER_TEMPLATES, 0u);
    EXPECT_NE(caps.flags & LINK_CAPABILITY_CHUNKING, 0u);
    EXPECT_NE(caps.flags & LINK_CAPABILITY_RELIABILITY, 0u);
    EXPECT_NE(caps.flags & LINK_CAPABILITY_END_TO_END_RELIABILITY, 0u);
    EXPECT_NE(caps.flags & LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS, 0u);
}

}  // namespace
}  // namespace sedsnet::routing_test
