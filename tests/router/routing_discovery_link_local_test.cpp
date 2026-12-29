// Port of upstream src/tests/router_tests/discovery_tests/link_local_and_timesync.rs:
// relay topology, link-local scoping and timesync discovery routing.
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "routing_discovery_fixtures.hpp"
#include "routing_relay_support.hpp"

namespace sedsnet::routing_test {
namespace {

RouterSideOptions link_local_side() {
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.link_local_enabled = true;
    return opts;
}

size_t count_type(const PacketLog& log, DataType ty) { return count_packets_of_type(log.snapshot(), ty); }

bool contains(const std::vector<DataEndpoint>& eps, DataEndpoint ep) {
    return std::find(eps.begin(), eps.end(), ep) != eps.end();
}

TEST(RoutingDiscoveryLinkLocal, RelayExportsAggregatedTopology) {
    ensure_topology_test_schema();

    auto relay = new_relay(zero_clock());
    const RelaySideId side_a = relay->add_side_packet("A", ignore_packets());
    relay->add_side_packet("B", ignore_packets());

    const DataEndpoint eps[] = {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")};
    ASSERT_TRUE(relay->rx_from_side(side_a, discovery::build_discovery_announce("NODE_A", 0, eps).value()).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    const auto snap = relay->export_topology();
    EXPECT_EQ(snap.advertised_endpoints,
              (std::vector<DataEndpoint>{DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}));
    EXPECT_TRUE(std::any_of(snap.routers.begin(), snap.routers.end(), [](const auto& board) {
        return board.sender_id == "RELAY" &&
               std::find(board.connections.begin(), board.connections.end(), "NODE_A") != board.connections.end();
    }));
    ASSERT_EQ(snap.routes.size(), 1u);
    EXPECT_EQ(snap.routes[0].side_name, "A");
    ASSERT_EQ(snap.routes[0].announcers.size(), 1u);
    EXPECT_EQ(snap.routes[0].announcers[0].sender_id, "NODE_A");
    const auto& boards = snap.routes[0].announcers[0].routers;
    EXPECT_TRUE(std::any_of(boards.begin(), boards.end(), [](const auto& board) { return board.sender_id == "NODE_A"; }));
}

TEST(RoutingDiscoveryLinkLocal, RelayPeriodicDispatchesDiscovery) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay(zero_clock());
    const RelaySideId side_a = relay->add_side_packet("A", seen_a.handler());
    relay->add_side_packet("B", seen_b.handler());

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    ASSERT_TRUE(relay
                    ->rx_from_side(side_a, discovery::build_discovery_announce(
                                               "NODE_A", 0, std::span<const DataEndpoint>(&radio, 1))
                                               .value())
                    .is_ok());
    ASSERT_TRUE(relay->periodic(0).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->periodic(0).is_ok());

    EXPECT_GT(count_type(seen_b, DataType::DISCOVERY_ANNOUNCE), 0u);
}

TEST(RoutingDiscoveryLinkLocal, RelayEndToEndAckedHoldersClearWhenDiscoveredHolderExpires) {
    ensure_common_test_schema();
    ManualClock now_ms;
    auto relay = new_relay(now_ms.boxed());
    const RelaySideId side = relay->add_side_packet("A", ignore_packets());

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    ASSERT_TRUE(relay
                    ->rx_from_side(side, discovery::build_discovery_announce(
                                             "DEST_A", 0, std::span<const DataEndpoint>(&radio, 1))
                                             .value())
                    .is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    const uint64_t packet_id = 77;
    ASSERT_TRUE(relay->rx_from_side(side, e2e_ack_packet("E2EACK:DEST_A", 0, packet_id)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_EQ(debug_end_to_end_acked_destination_count(relay->core, packet_id), std::optional<size_t>(1));

    now_ms.set(discovery::DISCOVERY_ROUTE_TTL_MS + 1);
    ASSERT_TRUE(relay->periodic(0).is_ok());
    EXPECT_EQ(debug_end_to_end_acked_destination_count(relay->core, packet_id), std::nullopt);
}

TEST(RoutingDiscoveryLinkLocal, RelayKeepsForwardingToUnackedDestinationsAfterReachabilityChanges) {
    ensure_common_test_schema();
    PacketLog seen;
    auto relay = new_relay(zero_clock());
    const RelaySideId ingress = relay->add_side_packet("INGRESS", ignore_packets());
    const RelaySideId link = relay->add_side_packet("LINK", seen.handler());

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    const DataEndpoint sd_card = DataEndpoint::named("SD_CARD");
    const auto radio_eps = std::span<const DataEndpoint>(&radio, 1);
    ASSERT_TRUE(relay->rx_from_side(link, discovery::build_discovery_announce("DEST_A", 0, radio_eps).value()).is_ok());
    ASSERT_TRUE(relay->rx_from_side(link, discovery::build_discovery_announce("DEST_B", 0, radio_eps).value()).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    const Packet pkt = f32_packet(DataType::named("GPS_DATA"), {31.0f, 0.0f, 0.0f}, {radio}, 31);
    const uint64_t packet_id = pkt.packet_id();
    ASSERT_TRUE(relay->rx_from_side(ingress, pkt).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    seen.clear();

    ASSERT_TRUE(relay->rx_from_side(link, e2e_ack_packet("E2EACK:DEST_A", 0, packet_id)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    ASSERT_TRUE(relay
                    ->rx_from_side(link, discovery::build_discovery_announce(
                                             "DEST_B", 1, std::span<const DataEndpoint>(&sd_card, 1))
                                             .value())
                    .is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    ASSERT_TRUE(relay->rx_from_side(ingress, pkt).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_GT(count_type(seen, DataType::named("GPS_DATA")), 0u);
}

TEST(RoutingDiscoveryLinkLocal, ReliableRelayStateStaysBoundedUnderUnackedTraffic) {
    ensure_common_test_schema();
    auto relay = new_relay(zero_clock());
    const RelaySideId side = relay->add_side_packet("A", ignore_packets());

    const size_t max_routes = std::max<size_t>(config::RELIABLE_MAX_RETURN_ROUTES, 1);
    for (size_t idx = 0; idx < max_routes + 4; ++idx) {
        ASSERT_TRUE(relay
                        ->rx_from_side(side, f32_packet(DataType::named("GPS_DATA"),
                                                        {static_cast<float>(idx), 2.0f, 0.0f},
                                                        {DataEndpoint::named("RADIO")}, idx))
                        .is_ok());
    }
    EXPECT_LE(debug_reliable_return_route_count(relay->core), max_routes);

    const uint64_t packet_id = 123;
    const size_t max_pending = std::max<size_t>(config::RELIABLE_MAX_END_TO_END_PENDING, 1);
    for (size_t idx = 0; idx < max_pending + 4; ++idx) {
        const std::string sender = "E2EACK:DEST_" + std::to_string(idx);
        ASSERT_TRUE(relay->rx_from_side(side, e2e_ack_packet(sender, idx, packet_id)).is_ok());
    }
    EXPECT_LE(debug_end_to_end_acked_destination_count(relay->core, packet_id).value_or(0), max_pending);

    const size_t max_cache = std::max<size_t>(config::RELIABLE_MAX_END_TO_END_ACK_CACHE, 1);
    for (size_t idx = 0; idx < max_cache + 4; ++idx) {
        ASSERT_TRUE(relay->rx_from_side(side, e2e_ack_packet("E2EACK:DEST_A", idx, 10'000u + idx)).is_ok());
    }
    EXPECT_LE(debug_end_to_end_acked_packet_count(relay->core), max_cache);
}

TEST(RoutingDiscoveryLinkLocal, LinkLocalOnlyPacketsStayOnSoftwareBusSides) {
    const auto software_bus = endpoint_by_name("SOFTWARE_BUS");
    if (!software_bus) return;
    const auto ipc_message = datatype_by_name("IPC_MESSAGE");
    if (!ipc_message) return;
    PacketLog seen_net;
    PacketLog seen_ll;

    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    router->add_side_packet("NET", seen_net.handler());
    router->add_side_packet_with_options("LL", seen_ll.handler(), link_local_side());

    ASSERT_TRUE(router->tx(raw_packet(*ipc_message, {*software_bus}, "IPC_NODE", 7, shared("hello-ipc"))).is_ok());

    EXPECT_EQ(count_type(seen_net, *ipc_message), 0u);
    EXPECT_EQ(count_type(seen_ll, *ipc_message), 1u);
}

TEST(RoutingDiscoveryLinkLocal, RuntimeRegisteredIpcStaysOffNetworkSides) {
    ensure_topology_test_schema();
    const std::string_view ep_name = "RUNTIME_IPC_EP_9901";
    const std::string_view ty_name = "RUNTIME_IPC_MSG_9901";
    (void)config::remove_data_type_by_name(ty_name);
    (void)config::remove_endpoint_by_name(ep_name);

    auto ep = config::register_endpoint_with_description(ep_name, "runtime ipc endpoint", true);
    ASSERT_TRUE(ep.is_ok()) << "register runtime ipc endpoint";
    const DataEndpoint runtime_ipc_ep = ep.value();
    auto ty = config::register_data_type_with_description(
        ty_name, "runtime ipc type", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data),
        std::span<const DataEndpoint>(&runtime_ipc_ep, 1), ReliableMode::None, 1);
    ASSERT_TRUE(ty.is_ok()) << "register runtime ipc type";
    const DataType runtime_ipc_ty = ty.value();

    PacketLog seen_net;
    PacketLog seen_ll;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    router->add_side_packet("NET", seen_net.handler());
    router->add_side_packet_with_options("IPC", seen_ll.handler(), link_local_side());

    ASSERT_TRUE(
        router->tx(raw_packet(runtime_ipc_ty, {runtime_ipc_ep}, "RUNTIME_IPC_NODE", 17, shared("runtime-ipc"))).is_ok());

    EXPECT_EQ(count_type(seen_net, runtime_ipc_ty), 0u);
    EXPECT_EQ(count_type(seen_ll, runtime_ipc_ty), 1u);

    EXPECT_TRUE(config::remove_data_type_by_name(ty_name).value());
    EXPECT_TRUE(config::remove_endpoint_by_name(ep_name).value());
}

TEST(RoutingDiscoveryLinkLocal, LinkLocalRoutesIgnoreNonLinkLocalDiscoveryCandidates) {
    const auto software_bus = endpoint_by_name("SOFTWARE_BUS");
    if (!software_bus) return;
    const auto ipc_message = datatype_by_name("IPC_MESSAGE");
    if (!ipc_message) return;
    PacketLog seen_net;
    PacketLog seen_ll;

    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_net = router->add_side_packet("NET", seen_net.handler());
    const RouterSideId side_ll = router->add_side_packet_with_options("LL", seen_ll.handler(), link_local_side());

    const DataEndpoint bus[] = {*software_bus};
    ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_announce("NET_NODE", 0, bus).value(), side_net).is_ok());
    ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_announce("LL_NODE", 0, bus).value(), side_ll).is_ok());
    seen_net.clear();
    seen_ll.clear();

    ASSERT_TRUE(router->tx(raw_packet(*ipc_message, {*software_bus}, "IPC_NODE", 8, shared("stay-local"))).is_ok());

    EXPECT_EQ(count_type(seen_net, *ipc_message), 0u);
    EXPECT_EQ(count_type(seen_ll, *ipc_message), 1u);
}

TEST(RoutingDiscoveryLinkLocal, RelayLinkLocalRoutesIgnoreNonLinkLocalDiscoveryCandidates) {
    const auto software_bus = endpoint_by_name("SOFTWARE_BUS");
    if (!software_bus) return;
    const auto ipc_message = datatype_by_name("IPC_MESSAGE");
    if (!ipc_message) return;
    PacketLog seen_net;
    PacketLog seen_ll;

    auto relay = new_relay(zero_clock());
    const RelaySideId side_net = relay->add_side_packet("NET", seen_net.handler());
    const RelaySideId side_ll = relay->add_side_packet_with_options("LL", seen_ll.handler(), link_local_side());
    const RelaySideId side_src = relay->add_side_packet("SRC", ignore_packets());

    const DataEndpoint bus[] = {*software_bus};
    ASSERT_TRUE(relay->rx_from_side(side_net, discovery::build_discovery_announce("NET_NODE", 0, bus).value()).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_ll, discovery::build_discovery_announce("LL_NODE", 0, bus).value()).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    seen_net.clear();
    seen_ll.clear();

    ASSERT_TRUE(
        relay->rx_from_side(side_src, raw_packet(*ipc_message, {*software_bus}, "IPC_NODE", 9, shared("relay-local")))
            .is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    EXPECT_EQ(count_type(seen_net, *ipc_message), 0u);
    EXPECT_EQ(count_type(seen_ll, *ipc_message), 1u);
}

TEST(RoutingDiscoveryLinkLocal, DiscoveryHidesLinkLocalEndpointsFromNetworkSides) {
    const auto software_bus = endpoint_by_name("SOFTWARE_BUS");
    if (!software_bus) return;
    PacketLog seen_net;
    PacketLog seen_ll;

    auto router = Router::new_with_clock(
        config_with({noop_handler(*software_bus), noop_handler(DataEndpoint::named("RADIO"))}), zero_clock());
    router->add_side_packet("NET", seen_net.handler());
    router->add_side_packet_with_options("LL", seen_ll.handler(), link_local_side());

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const auto net = seen_net.snapshot();
    const auto ll = seen_ll.snapshot();
    auto is_address = [](const Packet& pkt) { return pkt.data_type() == DataType::DISCOVERY_ADDRESS; };
    auto net_announce = std::find_if(net.begin(), net.end(), is_address);
    auto ll_announce = std::find_if(ll.begin(), ll.end(), is_address);
    ASSERT_NE(net_announce, net.end());
    ASSERT_NE(ll_announce, ll.end());
    const auto net_eps = discovery::decode_discovery_address(*net_announce).value().reachable_endpoints;
    const auto ll_eps = discovery::decode_discovery_address(*ll_announce).value().reachable_endpoints;
    EXPECT_FALSE(contains(net_eps, *software_bus));
    EXPECT_TRUE(contains(net_eps, DataEndpoint::named("RADIO")));
    EXPECT_TRUE(contains(ll_eps, *software_bus));
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(RoutingDiscoveryLinkLocal, DiscoveryKeepsTimesyncEndpointOutOfUserReachabilityWhenEnabled) {
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(timesync::TimeSyncConfig{}), zero_clock());
    router->add_side_packet("NET", seen.handler());

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const auto topo = router->export_topology();
    EXPECT_FALSE(contains(topo.advertised_endpoints, DataEndpoint::TIME_SYNC));
}

TEST(RoutingDiscoveryLinkLocal, TimesyncPacketsUseDiscoveryCandidatesInsteadOfFlooding) {
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(timesync::TimeSyncConfig{}), zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    const std::vector<std::string> sources = {"REMOTE_A"};
    ASSERT_TRUE(router
                    ->rx_from_side(discovery::build_discovery_timesync_sources("REMOTE_A", 0, std::span<const std::string>(sources))
                                       .value(),
                                   side_a)
                    .is_ok());
    ASSERT_TRUE(
        router->rx_from_side(timesync::build_timesync_announce_with_sender("REMOTE_A", 1, 1'000).value(), side_a).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->tx(timesync::build_timesync_request(1, 123).value()).is_ok());

    const auto a = seen_a.snapshot();
    ASSERT_EQ(a.size(), 1u);
    EXPECT_TRUE(seen_b.snapshot().empty());
    EXPECT_EQ(a[0].data_type(), DataType::TIME_SYNC_REQUEST);
}

TEST(RoutingDiscoveryLinkLocal, TimesyncAnnouncementsPropagateAwayFromTheSource) {
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = Router::new_with_clock(RouterConfig{}.with_sender("RELAY"), zero_clock());
    const RouterSideId side_a = relay->add_side_packet("source", seen_a.handler());
    relay->add_side_packet("downstream", seen_b.handler());

    ASSERT_TRUE(relay->rx_from_side(timesync::build_timesync_announce_with_sender("RF", 1, 1'000).value(), side_a).is_ok());

    EXPECT_TRUE(seen_a.snapshot().empty());
    EXPECT_EQ(count_type(seen_b, DataType::TIME_SYNC_ANNOUNCE), 1u);
}

TEST(RoutingDiscoveryLinkLocal, DiscoveryAdvertisesLocalTimesyncSourceIds) {
    PacketLog seen;
    timesync::TimeSyncConfig cfg;
    cfg.role = timesync::TimeSyncRole::Source;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(cfg), zero_clock());
    router->add_side_packet("NET", seen.handler());

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const auto pkts = seen.snapshot();
    auto src_pkt = std::find_if(pkts.begin(), pkts.end(),
                                [](const Packet& pkt) { return pkt.data_type() == DataType::DISCOVERY_ADDRESS; });
    ASSERT_NE(src_pkt, pkts.end());
    const auto sources = discovery::decode_discovery_address(*src_pkt).value().reachable_timesync_sources;
    EXPECT_NE(std::find(sources.begin(), sources.end(), std::string(config::DEVICE_IDENTIFIER)), sources.end());
}

TEST(RoutingDiscoveryLinkLocal, TimesyncRequestsPreferExactDiscoveredSourceRoute) {
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(timesync::TimeSyncConfig{}), zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());

    const DataEndpoint timesync_ep[] = {DataEndpoint::TIME_SYNC};
    ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_announce("SIDE_A", 0, timesync_ep).value(), side_a).is_ok());
    const std::vector<std::string> sources = {"SRC_BEST"};
    ASSERT_TRUE(router
                    ->rx_from_side(discovery::build_discovery_timesync_sources("SIDE_B", 0, std::span<const std::string>(sources))
                                       .value(),
                                   side_b)
                    .is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->rx(timesync::build_timesync_announce_with_sender("SRC_BEST", 1, 1000).value()).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->tx(timesync::build_timesync_request(1, 123).value()).is_ok());

    EXPECT_TRUE(seen_a.snapshot().empty());
    const auto b = seen_b.snapshot();
    ASSERT_EQ(b.size(), 1u);
    EXPECT_EQ(b[0].data_type(), DataType::TIME_SYNC_REQUEST);
}

TEST(RoutingDiscoveryLinkLocal, TimesyncResponsesReturnOnlyToRequestingSide) {
    PacketLog seen_a;
    PacketLog seen_b;
    timesync::TimeSyncConfig cfg;
    cfg.role = timesync::TimeSyncRole::Source;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(cfg), zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(timesync::build_timesync_request(7, 111).value(), side_a).is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    EXPECT_EQ(count_type(seen_a, DataType::TIME_SYNC_RESPONSE), 1u);
    EXPECT_EQ(count_type(seen_b, DataType::TIME_SYNC_RESPONSE), 0u);
}
#endif

}  // namespace
}  // namespace sedsnet::routing_test
