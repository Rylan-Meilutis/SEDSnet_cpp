// Port of upstream src/tests/router_tests/discovery_tests/relay_routes.rs:
// relay discovery routing, typed routes and side removal.
//
// The C++ `Relay` facade (src/relay.rs) is ported after the router, so these
// tests drive the same engine through `TestRelay`, a file-local copy of the
// upstream facade's forwarding methods: `Relay::new(clock)` is a router built
// from `RouterConfig::relay()`, and `rx_from_side(side, pkt)` is
// `rx_queue_from_side(pkt, side)` with the legacy side-id error renamed.
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::build_discovery_announce;
using discovery::TopologyBoardNode;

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

/// File-local copy of the upstream `Relay` facade over the router engine.
class TestRelay {
public:
    explicit TestRelay(std::unique_ptr<router::Clock> clock)
        : core(Router::new_with_clock(RouterConfig::relay(), std::move(clock))) {}

    RouterSideId add_side_packet(std::string_view name, ArcFn<Result<void>(const Packet&)> tx) const {
        return core->add_side_packet(name, std::move(tx));
    }
    RouterSideId add_side_packet_with_options(std::string_view name, ArcFn<Result<void>(const Packet&)> tx,
                                              RouterSideOptions opts) const {
        return core->add_side_packet_with_options(name, std::move(tx), std::move(opts));
    }
    Result<void> rx_from_side(RouterSideId src, Packet packet) const {
        return legacy_ingress_error(core->rx_queue_from_side(std::move(packet), src));
    }

    std::shared_ptr<Router> core;

private:
    static Result<void> legacy_ingress_error(Result<void> result) {
        if (result.is_err() &&
            result.error().is(TelemetryError::Kind::HandlerError, "router: invalid side id")) {
            return Err(TelemetryError::HandlerError("relay: invalid side id"));
        }
        return result;
    }
};

std::unique_ptr<TestRelay> new_relay() { return std::make_unique<TestRelay>(zero_clock()); }

Packet gps(float a, float b, float c, uint64_t ts) {
    const float vals[] = {a, b, c};
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    return Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, ts).value();
}

Packet announce(std::string_view sender, uint64_t ts, std::initializer_list<DataEndpoint> eps) {
    return build_discovery_announce(sender, ts, std::span<const DataEndpoint>(eps.begin(), eps.size())).value();
}

size_t gps_count(const PacketLog& log) { return count_packets_of_type(log.snapshot(), DataType::named("GPS_DATA")); }

bool handler_error_contains(const Result<void>& result, std::string_view needle) {
    return result.is_err() && result.error().kind() == TelemetryError::Kind::HandlerError &&
           result.error().message().find(needle) != std::string_view::npos;
}

}  // namespace

TEST(RoutingDiscoveryRelayRoutes, RelayUsesDiscoveryRoutesForSelectiveFanout) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay();
    const RouterSideId side_a = relay->add_side_packet("A", seen_a.handler());
    relay->add_side_packet("B", seen_b.handler());
    const RouterSideId side_c = relay->add_side_packet("C", [](const Packet&) -> Result<void> { return Ok(); });

    ASSERT_TRUE(relay->rx_from_side(side_a, announce("NODE_A", 0, {DataEndpoint::named("RADIO")})).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->rx_from_side(side_c, gps(9.0f, 8.0f, 7.0f, 2)).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());

    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 0u);
}

TEST(RoutingDiscoveryRelayRoutes, RelayAdvertisesOnlyRemoteRoutesOnEachSide) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay();
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    const RouterSideId side_a = relay->add_side_packet_with_options("A", seen_a.handler(), opts);
    const RouterSideId side_b = relay->add_side_packet_with_options("B", seen_b.handler(), opts);

    ASSERT_TRUE(relay->rx_from_side(side_a, announce("NODE_A", 0, {DataEndpoint::named("RADIO")})).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_b, announce("NODE_B", 0, {DataEndpoint::named("SD_CARD")})).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->core->announce_discovery().is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());
    auto endpoints_on = [](const std::vector<Packet>& packets) {
        for (const Packet& pkt : packets) {
            if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE) {
                return discovery::decode_discovery_announce(pkt).value();
            }
        }
        ADD_FAILURE() << "relay did not advertise an endpoint summary";
        return std::vector<DataEndpoint>{};
    };
    EXPECT_EQ(endpoints_on(seen_a.snapshot()), std::vector<DataEndpoint>{DataEndpoint::named("SD_CARD")});
    EXPECT_EQ(endpoints_on(seen_b.snapshot()), std::vector<DataEndpoint>{DataEndpoint::named("RADIO")});
}

TEST(RoutingDiscoveryRelayRoutes, RelayRuntimeRoutesSupportAsymmetricAndIngressOnlyLinks) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    PacketLog seen_c;
    auto relay = new_relay();
    const RouterSideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = relay->add_side_packet("B", seen_b.handler());
    const RouterSideId side_c = relay->add_side_packet("C", seen_c.handler());

    ASSERT_TRUE(relay->core->set_route(side_a, side_b, true).is_ok());
    ASSERT_TRUE(relay->core->set_route(side_b, side_a, false).is_ok());
    ASSERT_TRUE(relay->core->set_side_egress_enabled(side_c, false).is_ok());

    ASSERT_TRUE(relay->rx_from_side(side_a, gps(1.0f, 2.0f, 3.0f, 1)).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());
    EXPECT_EQ(gps_count(seen_b), 1u);
    EXPECT_EQ(gps_count(seen_c), 0u);

    ASSERT_TRUE(relay->rx_from_side(side_b, gps(4.0f, 5.0f, 6.0f, 2)).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());
    EXPECT_EQ(gps_count(seen_a), 0u);

    ASSERT_TRUE(relay->rx_from_side(side_c, gps(7.0f, 8.0f, 9.0f, 3)).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());
    EXPECT_EQ(gps_count(seen_a), 0u);
    EXPECT_EQ(gps_count(seen_b), 1u);
    EXPECT_EQ(gps_count(seen_c), 0u);
}

TEST(RoutingDiscoveryRelayRoutes, RelayCanDisableIngressForASide) {
    ensure_common_test_schema();
    auto relay = new_relay();
    const RouterSideId side = relay->add_side_packet("A", [](const Packet&) -> Result<void> { return Ok(); });
    ASSERT_TRUE(relay->core->set_side_ingress_enabled(side, false).is_ok());

    const Result<void> result = relay->rx_from_side(side, gps(1.0f, 2.0f, 3.0f, 4));
    EXPECT_TRUE(handler_error_contains(result, "ingress disabled"))
        << "expected ingress-disabled error, got " << (result.is_err() ? result.error().to_string() : "Ok");
}

TEST(RoutingDiscoveryRelayRoutes, RelayTypedRoutesCanTargetOneOrManySides) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    PacketLog seen_c;
    PacketLog seen_d;
    auto relay = new_relay();
    const RouterSideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = relay->add_side_packet("B", seen_b.handler());
    relay->add_side_packet("C", seen_c.handler());
    const RouterSideId side_d = relay->add_side_packet("D", seen_d.handler());
    ASSERT_TRUE(relay->rx_from_side(side_b, announce("REMOTE_B", 0, {DataEndpoint::named("RADIO")})).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_d, announce("REMOTE_D", 1, {DataEndpoint::named("RADIO")})).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();
    seen_c.clear();
    seen_d.clear();

    const DataType gps_ty = DataType::named("GPS_DATA");
    ASSERT_TRUE(relay->core->set_typed_route(side_a, gps_ty, side_b, true).is_ok());
    ASSERT_TRUE(relay->core->set_typed_route(side_a, gps_ty, side_d, true).is_ok());
    ASSERT_TRUE(relay->core->set_source_route_mode(side_a, RouteSelectionMode::Fanout).is_ok());

    ASSERT_TRUE(relay->rx_from_side(side_a, gps(1.0f, 2.0f, 3.0f, 1)).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());

    EXPECT_EQ(gps_count(seen_a), 0u);
    const size_t first_b = gps_count(seen_b);
    const size_t first_c = gps_count(seen_c);
    const size_t first_d = gps_count(seen_d);
    EXPECT_EQ(first_c, 0u);
    const size_t first_targets = first_b + first_d;
    EXPECT_TRUE(first_targets >= 1 && first_targets <= 2);

    ASSERT_TRUE(relay->core->clear_typed_route(side_a, gps_ty, side_b).is_ok());
    ASSERT_TRUE(relay->core->clear_typed_route(side_a, gps_ty, side_d).is_ok());

    ASSERT_TRUE(relay->rx_from_side(side_a, gps(9.0f, 8.0f, 7.0f, 2)).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());

    const size_t total_b = gps_count(seen_b);
    const size_t total_c = gps_count(seen_c);
    const size_t total_d = gps_count(seen_d);
    EXPECT_EQ(total_c, 0u);
    const size_t total_targets = total_b + total_d;
    EXPECT_GE(total_targets, first_targets);
    EXPECT_LE(total_targets, first_targets + 2);
}

TEST(RoutingDiscoveryRelayRoutes, RelayRemoveSideStopsTransmitAndRejectsRemovedIngress) {
    ensure_topology_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    PacketLog seen_c;
    auto relay = new_relay();
    const RouterSideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = relay->add_side_packet("B", seen_b.handler());
    relay->add_side_packet("C", seen_c.handler());

    ASSERT_TRUE(relay->core->remove_side(side_a).is_ok());

    const Packet pkt = gps(1.0f, 2.0f, 3.0f, 5);
    ASSERT_TRUE(relay->rx_from_side(side_b, pkt).is_ok());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());

    EXPECT_EQ(gps_count(seen_a), 0u);
    EXPECT_EQ(gps_count(seen_b), 0u);
    EXPECT_EQ(gps_count(seen_c), 1u);
    const Result<void> result = relay->rx_from_side(side_a, pkt);
    EXPECT_TRUE(handler_error_contains(result, "invalid side id"))
        << "expected invalid removed side error, got " << (result.is_err() ? result.error().to_string() : "Ok");
}

TEST(RoutingDiscoveryRelayRoutes, RelayRemoveSideUpdatesDiscoveryRoutesAndAnnouncesRemainingTopology) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay();
    const RouterSideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = relay->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(relay->rx_from_side(side_b, announce("REMOTE_B", 0, {DataEndpoint::named("SD_CARD")})).is_ok());
    ASSERT_TRUE(relay->core->process_rx_queue().is_ok());
    EXPECT_EQ(relay->core->export_topology().routes.size(), 1u);

    seen_a.clear();
    seen_b.clear();
    ASSERT_TRUE(relay->core->remove_side(side_a).is_ok());

    const discovery::TopologySnapshot snap = relay->core->export_topology();
    EXPECT_EQ(snap.routes.size(), 1u);
    EXPECT_EQ(snap.advertised_endpoints, std::vector<DataEndpoint>{DataEndpoint::named("SD_CARD")});
    auto polled = relay->core->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(relay->core->process_all_queues().is_ok());

    EXPECT_TRUE(seen_a.snapshot().empty());
    const std::vector<Packet> b_pkts = seen_b.snapshot();
    const Packet* announce_pkt = nullptr;
    bool has_topology = false;
    for (const Packet& pkt : b_pkts) {
        if (announce_pkt == nullptr && pkt.data_type() == DataType::DISCOVERY_ANNOUNCE) announce_pkt = &pkt;
        has_topology = has_topology || pkt.data_type() == DataType::DISCOVERY_TOPOLOGY;
    }
    ASSERT_NE(announce_pkt, nullptr);
    const auto eps = discovery::decode_discovery_announce(*announce_pkt).value();
    EXPECT_TRUE(eps.empty()) << "a relay must not reflect a route learned from the only remaining side back to it";
    EXPECT_TRUE(has_topology);
}

}  // namespace sedsnet::routing_test
