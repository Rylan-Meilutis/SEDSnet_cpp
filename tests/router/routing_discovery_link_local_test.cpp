// Port of upstream src/tests/router_tests/discovery_tests/link_local_and_timesync.rs:
// relay topology, link-local scoping and timesync discovery routing.
//
// Not ported (the Relay facade, relay.rs, is not in the C++ port yet):
// relay_exports_aggregated_topology, relay_periodic_dispatches_discovery,
// relay_end_to_end_acked_holders_clear_when_discovered_holder_expires,
// relay_keeps_forwarding_to_unacked_destinations_after_reachability_changes,
// reliable_relay_state_stays_bounded_under_unacked_traffic,
// relay_link_local_routes_ignore_non_link_local_discovery_candidates.
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "routing_discovery_fixtures.hpp"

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
