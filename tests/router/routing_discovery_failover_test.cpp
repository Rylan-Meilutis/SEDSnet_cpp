// Port of upstream src/tests/router_tests/discovery_tests/failover_and_periodic.rs:
// failover/weighted route modes, periodic dispatch and control priority.
#include <algorithm>

#include "routing_discovery_helpers.hpp"
#include "routing_relay_support.hpp"
#if SEDSNET_FEATURE_TIMESYNC
#include "timesync.hpp"
#include "timesync/protocol.hpp"
#endif

namespace sedsnet::routing_test {
namespace {

using discovery::build_discovery_announce;
using discovery::DISCOVERY_ROUTE_TTL_MS;

Packet gps(std::array<float, 3> vals, uint64_t ts) {
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, std::span<const DataEndpoint>(&radio, 1), ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

Packet announce_radio(std::string_view sender, uint64_t ts) {
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto pkt = build_discovery_announce(sender, ts, std::span<const DataEndpoint>(&radio, 1));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

size_t gps_count(const PacketLog& log) { return count_packets_of_type(log.snapshot(), DataType::named("GPS_DATA")); }

[[maybe_unused]] bool is_discovery_summary(DataType ty) {
    return ty == DataType::DISCOVERY_ADDRESS || ty == DataType::DISCOVERY_ANNOUNCE ||
           ty == DataType::DISCOVERY_TOPOLOGY || ty == DataType::DISCOVERY_TIMESYNC_SOURCES;
}

TEST(RoutingDiscoveryFailover, RouterFailoverRouteModeSwitchesWhenPreferredPathExpires) {
    ensure_common_test_schema();
    SharedClock now_ms;
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, now_ms.boxed());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_A", 0), side_a).is_ok());
    now_ms.set(DISCOVERY_ROUTE_TTL_MS / 2);
    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_B", DISCOVERY_ROUTE_TTL_MS / 2), side_b).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_a, 0).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_b, 1).is_ok());

    ASSERT_TRUE(router->tx(gps({1.0f, 2.0f, 3.0f}, 1)).is_ok());
    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 0u);

    now_ms.set(DISCOVERY_ROUTE_TTL_MS + 1);
    ASSERT_TRUE(router->tx(gps({2.0f, 3.0f, 4.0f}, 2)).is_ok());
    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 1u);
}

TEST(RoutingDiscoveryFailover, RouterWeightedRouteModeFallsBackToRemainingPathWhenOtherPathExpires) {
    ensure_common_test_schema();
    SharedClock now_ms;
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, now_ms.boxed());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_A", 0), side_a).is_ok());
    now_ms.set(DISCOVERY_ROUTE_TTL_MS / 2);
    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_B", DISCOVERY_ROUTE_TTL_MS / 2), side_b).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_a, 1).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_b, 1).is_ok());

    for (int seq = 0; seq < 2; ++seq) {
        const float f = static_cast<float>(seq);
        ASSERT_TRUE(router->tx(gps({f, f + 1.0f, f + 2.0f}, static_cast<uint64_t>(seq))).is_ok());
    }
    const size_t before_a = gps_count(seen_a);
    const size_t before_b = gps_count(seen_b);
    EXPECT_EQ(before_a + before_b, 2u);

    now_ms.set(DISCOVERY_ROUTE_TTL_MS + 1);
    ASSERT_TRUE(router->tx(gps({9.0f, 10.0f, 11.0f}, 3)).is_ok());

    EXPECT_EQ(gps_count(seen_a), before_a);
    EXPECT_EQ(gps_count(seen_b), before_b + 1);
}

TEST(RoutingDiscoveryFailover, RouterFailoverRouteModeSwitchesWhenPreferredSideIsRemoved) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_A", 0), side_a).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_B", 1), side_b).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_a, 0).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_b, 1).is_ok());

    ASSERT_TRUE(router->tx(gps({1.0f, 2.0f, 3.0f}, 1)).is_ok());
    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 0u);

    ASSERT_TRUE(router->remove_side(side_a).is_ok());
    ASSERT_TRUE(router->tx(gps({4.0f, 5.0f, 6.0f}, 2)).is_ok());

    const size_t before_a = gps_count(seen_a);
    const size_t before_b = gps_count(seen_b);
    EXPECT_EQ(before_a + before_b, 2u);
}

TEST(RoutingDiscoveryFailover, RelayWeightedRouteModeSplitsDiscoveredPathsByWeight) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay(zero_clock());
    const RelaySideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RelaySideId side_b = relay->add_side_packet("B", seen_b.handler());
    const RelaySideId side_c = relay->add_side_packet("C", drop_packets());

    ASSERT_TRUE(relay->rx_from_side(side_a, announce_radio("REMOTE_A", 0)).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_b, announce_radio("REMOTE_B", 1)).is_ok());
    ASSERT_TRUE(relay->process_rx_queue().is_ok());
    ASSERT_TRUE(relay->process_tx_queue().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->set_source_route_mode(side_c, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(relay->set_route_weight(side_c, side_a, 2).is_ok());
    ASSERT_TRUE(relay->set_route_weight(side_c, side_b, 1).is_ok());

    for (int seq = 0; seq < 6; ++seq) {
        const float f = static_cast<float>(seq);
        ASSERT_TRUE(relay->rx_from_side(side_c, gps({f, f + 1.0f, f + 2.0f}, static_cast<uint64_t>(seq))).is_ok());
    }
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    EXPECT_EQ(gps_count(seen_a), 4u);
    EXPECT_EQ(gps_count(seen_b), 2u);
}

TEST(RoutingDiscoveryFailover, RelayFailoverRouteModeSwitchesWhenPreferredPathExpires) {
    ensure_common_test_schema();
    SharedClock now_ms;
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay(now_ms.boxed());
    const RelaySideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RelaySideId side_b = relay->add_side_packet("B", seen_b.handler());
    const RelaySideId side_c = relay->add_side_packet("C", drop_packets());

    ASSERT_TRUE(relay->rx_from_side(side_a, announce_radio("REMOTE_A", 0)).is_ok());
    ASSERT_TRUE(relay->process_rx_queue().is_ok());
    ASSERT_TRUE(relay->process_tx_queue().is_ok());
    now_ms.set(DISCOVERY_ROUTE_TTL_MS / 2);
    ASSERT_TRUE(relay->rx_from_side(side_b, announce_radio("REMOTE_B", DISCOVERY_ROUTE_TTL_MS / 2)).is_ok());
    ASSERT_TRUE(relay->process_rx_queue().is_ok());
    ASSERT_TRUE(relay->process_tx_queue().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->set_source_route_mode(side_c, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(relay->set_route_priority(side_c, side_a, 0).is_ok());
    ASSERT_TRUE(relay->set_route_priority(side_c, side_b, 1).is_ok());

    ASSERT_TRUE(relay->rx_from_side(side_c, gps({1.0f, 2.0f, 3.0f}, 1)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 0u);

    now_ms.set(DISCOVERY_ROUTE_TTL_MS + 1);
    ASSERT_TRUE(relay->rx_from_side(side_c, gps({2.0f, 3.0f, 4.0f}, 2)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    const size_t before_a = gps_count(seen_a);
    const size_t before_b = gps_count(seen_b);
    EXPECT_EQ(before_a + before_b, 2u);
}

TEST(RoutingDiscoveryFailover, RelayWeightedRouteModeFallsBackToRemainingPathWhenOtherPathExpires) {
    ensure_common_test_schema();
    SharedClock now_ms;
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay(now_ms.boxed());
    const RelaySideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RelaySideId side_b = relay->add_side_packet("B", seen_b.handler());
    const RelaySideId side_c = relay->add_side_packet("C", drop_packets());

    ASSERT_TRUE(relay->rx_from_side(side_a, announce_radio("REMOTE_A", 0)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    now_ms.set(DISCOVERY_ROUTE_TTL_MS / 2);
    ASSERT_TRUE(relay->rx_from_side(side_b, announce_radio("REMOTE_B", DISCOVERY_ROUTE_TTL_MS / 2)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->set_source_route_mode(side_c, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(relay->set_route_weight(side_c, side_a, 1).is_ok());
    ASSERT_TRUE(relay->set_route_weight(side_c, side_b, 1).is_ok());

    for (int seq = 0; seq < 2; ++seq) {
        const float f = static_cast<float>(seq);
        ASSERT_TRUE(relay->rx_from_side(side_c, gps({f, f + 1.0f, f + 2.0f}, static_cast<uint64_t>(seq))).is_ok());
    }
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    const size_t before_a = gps_count(seen_a);
    const size_t before_b = gps_count(seen_b);
    EXPECT_EQ(before_a + before_b, 2u);

    now_ms.set(DISCOVERY_ROUTE_TTL_MS + 1);
    ASSERT_TRUE(relay->rx_from_side(side_c, gps({9.0f, 10.0f, 11.0f}, 3)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    EXPECT_EQ(gps_count(seen_a), before_a);
    EXPECT_EQ(gps_count(seen_b), before_b + 1);
}

TEST(RoutingDiscoveryFailover, RelayFailoverRouteModeSwitchesWhenPreferredSideIsRemoved) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay(zero_clock());
    const RelaySideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RelaySideId side_b = relay->add_side_packet("B", seen_b.handler());
    const RelaySideId side_c = relay->add_side_packet("C", drop_packets());

    ASSERT_TRUE(relay->rx_from_side(side_a, announce_radio("REMOTE_A", 0)).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_b, announce_radio("REMOTE_B", 1)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->set_source_route_mode(side_c, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(relay->set_route_priority(side_c, side_a, 0).is_ok());
    ASSERT_TRUE(relay->set_route_priority(side_c, side_b, 1).is_ok());

    ASSERT_TRUE(relay->rx_from_side(side_c, gps({1.0f, 2.0f, 3.0f}, 1)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 0u);

    ASSERT_TRUE(relay->remove_side(side_a).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_c, gps({4.0f, 5.0f, 6.0f}, 2)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 1u);
}

TEST(RoutingDiscoveryFailover, RouterCanDisableIngressForASide) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side = router->add_side_packet("A", drop_packets());
    ASSERT_TRUE(router->set_side_ingress_enabled(side, false).is_ok());

    const Result<void> result = router->rx_from_side(gps({1.0f, 2.0f, 3.0f}, 5), side);
    ASSERT_TRUE(result.is_err()) << "expected ingress-disabled error";
    ASSERT_TRUE(result.error().is(TelemetryError::Kind::HandlerError))
        << "expected ingress-disabled error, got " << result.error().to_string();
    EXPECT_NE(result.error().message().find("ingress disabled"), std::string_view::npos);
}

#if SEDSNET_FEATURE_TIMESYNC
timesync::TimeSyncConfig timesync_role(timesync::TimeSyncRole role) {
    timesync::TimeSyncConfig cfg;
    cfg.role = role;
    return cfg;
}

TEST(RoutingDiscoveryFailover, RouterPeriodicDispatchesDiscoveryAndTimesyncWhenEnabled) {
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(timesync_role(timesync::TimeSyncRole::Source)),
                                         zero_clock());
    router->add_side_packet("NET", seen.handler());

    ASSERT_TRUE(router->periodic(0).is_ok());

    const std::vector<Packet> pkts = seen.snapshot();
    EXPECT_TRUE(std::any_of(pkts.begin(), pkts.end(), [](const Packet& p) { return is_discovery_summary(p.data_type()); }));
    EXPECT_TRUE(std::any_of(pkts.begin(), pkts.end(),
                            [](const Packet& p) { return p.data_type() == DataType::TIME_SYNC_ANNOUNCE; }));
}

TEST(RoutingDiscoveryFailover, RouterPeriodicCanSkipTimesyncButStillDispatchDiscovery) {
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(timesync_role(timesync::TimeSyncRole::Source)),
                                         zero_clock());
    router->add_side_packet("NET", seen.handler());

    ASSERT_TRUE(router->periodic_no_timesync(0).is_ok());

    const std::vector<Packet> pkts = seen.snapshot();
    EXPECT_TRUE(std::any_of(pkts.begin(), pkts.end(), [](const Packet& p) { return is_discovery_summary(p.data_type()); }));
    EXPECT_TRUE(std::all_of(pkts.begin(), pkts.end(),
                            [](const Packet& p) { return p.data_type() != DataType::TIME_SYNC_ANNOUNCE; }));
}

TEST(RoutingDiscoveryFailover, QueuedTimesyncPacketsPrecedeNormalTelemetry) {
    ensure_common_test_schema();
    PacketLog seen;
    auto router = Router::new_with_clock(
        RouterConfig{}.with_timesync(timesync_role(timesync::TimeSyncRole::Consumer)), zero_clock());
    router->add_side_packet("NET", seen.handler());

    const float vals[] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(router->log_queue<float>(DataType::named("GPS_DATA"), vals).is_ok());
    auto announce = timesync::build_timesync_announce_with_sender("SRC_FAST", 1, 1'700);
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(router->rx(announce.value()).is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const std::vector<Packet> pkts = seen.snapshot();
    ASSERT_GE(pkts.size(), 2u);
    auto gps_it = std::find_if(pkts.begin(), pkts.end(),
                               [](const Packet& p) { return p.data_type() == DataType::named("GPS_DATA"); });
    ASSERT_NE(gps_it, pkts.end()) << "expected queued GPS packet";
    auto request_it = std::find_if(pkts.begin(), pkts.end(),
                                   [](const Packet& p) { return p.data_type() == DataType::TIME_SYNC_REQUEST; });
    ASSERT_NE(request_it, pkts.end()) << "expected queued time-sync request";
    EXPECT_LT(request_it - pkts.begin(), gps_it - pkts.begin());
}
#endif

TEST(RoutingDiscoveryFailover, QueuedDiscoveryPacketsPrecedeNormalTelemetry) {
    ensure_common_test_schema();
    PacketLog seen;
    auto router =
        Router::new_with_clock(RouterConfig::make({noop_packet_handler(DataEndpoint::named("RADIO"))}), zero_clock());
    router->add_side_packet("NET", seen.handler());

    const float vals[] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(router->log_queue<float>(DataType::named("GPS_DATA"), vals).is_ok());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const std::vector<Packet> pkts = seen.snapshot();
    auto gps_it = std::find_if(pkts.begin(), pkts.end(),
                               [](const Packet& p) { return p.data_type() == DataType::named("GPS_DATA"); });
    ASSERT_NE(gps_it, pkts.end());
    EXPECT_GT(gps_it - pkts.begin(), 0);
    EXPECT_TRUE(std::all_of(pkts.begin(), gps_it,
                            [](const Packet& p) { return discovery::is_discovery_type(p.data_type()); }));
}

TEST(RoutingDiscoveryFailover, ReliablePacketsUseDiscoverySelectionInsteadOfFlooding) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_A", 0), side_a).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_B", 0), side_b).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->tx(gps({5.0f, 6.0f, 7.0f}, 3)).is_ok());

    EXPECT_EQ(seen_a.snapshot().size() + seen_b.snapshot().size(), 1u)
        << "reliable outbound traffic should follow one discovered path instead of flooding";
}

}  // namespace
}  // namespace sedsnet::routing_test
