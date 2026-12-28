// Port of upstream src/tests/router_tests/discovery_tests/runtime_stats.rs:
// router runtime statistics export.
#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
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

Packet f32_packet(DataType ty, std::vector<float> values, std::vector<DataEndpoint> eps, uint64_t ts) {
    return Packet::from_f32_slice(ty, values, eps, ts).value();
}

Packet announce(std::string_view sender, uint64_t ts, std::vector<DataEndpoint> eps) {
    return discovery::build_discovery_announce(sender, ts, eps).value();
}

/// Upstream `side_stats` (unwraps).
const diagnostics::RuntimeSideStats& side_stats(const diagnostics::RuntimeStatsSnapshot& stats, size_t side_id) {
    auto it = std::find_if(stats.sides.begin(), stats.sides.end(),
                           [&](const diagnostics::RuntimeSideStats& side) { return side.side_id == side_id; });
    if (it == stats.sides.end()) std::abort();
    return *it;
}

/// Upstream `type_stats` (unwraps).
const diagnostics::RuntimeTypeStats& type_stats(const diagnostics::RuntimeSideStats& side, DataType ty) {
    auto it = std::find_if(side.data_types.begin(), side.data_types.end(),
                           [&](const diagnostics::RuntimeTypeStats& item) { return item.data_type == ty; });
    if (it == side.data_types.end()) std::abort();
    return *it;
}

}  // namespace

TEST(RoutingDiscoveryRuntimeStats, RouterExportsRuntimeStatsWithRouteAndTypeDetails) {
    ensure_topology_test_schema();

    ManualClock clock;
    auto seen_a = std::make_shared<std::atomic<size_t>>(0);
    auto seen_b = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(RouterConfig{}, clock.boxed());
    auto retry_budget = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId side_a =
        router->add_side_packet("A", [seen_a, clock, retry_budget](const Packet&) -> Result<void> {
            seen_a->fetch_add(1);
            clock.advance(1);
            if (retry_budget->fetch_add(1) < 2) {
                // Exercise ordinary immediate handler retries. Explicit
                // transport backpressure is deferred and has its own
                // queue/fairness tests.
                return Err(TelemetryError::Io("transient handler error"));
            }
            return Ok();
        });
    const RouterSideId side_b = router->add_side_packet("B", [seen_b, clock](const Packet&) -> Result<void> {
        seen_b->fetch_add(1);
        clock.advance(3);
        return Ok();
    });

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    const DataType gps = DataType::named("GPS_DATA");
    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_A", 0, {radio}), side_a).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("REMOTE_B", 1, {radio}), side_b).is_ok());

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(router->set_route(std::nullopt, side_b, false).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_a, 2).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_b, 1).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_a, 7).is_ok());
    ASSERT_TRUE(router->set_typed_route(std::nullopt, gps, side_a, true).is_ok());
    ASSERT_TRUE(router->set_typed_route(std::nullopt, gps, side_b, false).is_ok());

    for (uint64_t seq = 0; seq < 3; ++seq) {
        const float s = static_cast<float>(seq);
        ASSERT_TRUE(router->tx_queue(f32_packet(gps, {s, s + 1.0f, s + 2.0f}, {radio}, seq)).is_ok());
    }

    const auto queued = router->export_runtime_stats();
    EXPECT_GE(queued.queues.tx_len, 3u);
    EXPECT_GT(queued.queues.tx_bytes, 0u);
    EXPECT_EQ(queued.queues.rx_len, 0u);

    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const auto stats = router->export_runtime_stats();
    {
        auto it = std::find_if(stats.route_modes.begin(), stats.route_modes.end(),
                               [](const auto& mode) { return !mode.src_side_id.has_value(); });
        ASSERT_NE(it, stats.route_modes.end());
        EXPECT_EQ(it->selection_mode, std::optional<RouteSelectionMode>(RouteSelectionMode::Weighted));
    }
    EXPECT_TRUE(std::any_of(stats.route_overrides.begin(), stats.route_overrides.end(), [&](const auto& route) {
        return !route.src_side_id && route.dst_side_id == side_b && !route.enabled;
    }));
    EXPECT_TRUE(std::any_of(stats.route_weights.begin(), stats.route_weights.end(), [&](const auto& weight) {
        return !weight.src_side_id && weight.dst_side_id == side_a && weight.weight == 2;
    }));
    EXPECT_TRUE(std::any_of(stats.route_priorities.begin(), stats.route_priorities.end(), [&](const auto& priority) {
        return !priority.src_side_id && priority.dst_side_id == side_a && priority.priority == 7;
    }));
    EXPECT_TRUE(std::any_of(stats.typed_route_overrides.begin(), stats.typed_route_overrides.end(),
                            [&](const auto& route) {
                                return !route.src_side_id && route.data_type == gps && route.dst_side_id == side_a &&
                                       route.enabled;
                            }));
    EXPECT_TRUE(std::any_of(stats.typed_route_overrides.begin(), stats.typed_route_overrides.end(),
                            [&](const auto& route) {
                                return !route.src_side_id && route.data_type == gps && route.dst_side_id == side_b &&
                                       !route.enabled;
                            }));
    EXPECT_EQ(stats.discovery.route_count, 2u);
    EXPECT_EQ(stats.discovery.announcer_count, 2u);
    EXPECT_EQ(stats.queues.tx_len, 0u);
    EXPECT_EQ(stats.queues.rx_len, 0u);
    EXPECT_EQ(stats.reliable.reliable_return_route_count, 0u);
    EXPECT_EQ(stats.reliable.end_to_end_pending_count, 0u);
    EXPECT_EQ(stats.total_handler_failures, 0u);
    EXPECT_EQ(stats.total_handler_retries, 0u);

    const auto& side_a_stats = side_stats(stats, side_a);
    const auto& side_b_stats = side_stats(stats, side_b);
    const auto& side_a_type = type_stats(side_a_stats, gps);
    EXPECT_GE(side_a_stats.rx_packets, 1u);
    EXPECT_FALSE(side_a_stats.reliable_enabled);
    EXPECT_FALSE(side_a_stats.link_local_enabled);
    EXPECT_TRUE(side_a_stats.ingress_enabled);
    EXPECT_TRUE(side_a_stats.egress_enabled);
    EXPECT_GE(side_a_stats.tx_packets, 3u);
    EXPECT_EQ(side_a_stats.tx_retries, 2u);
    EXPECT_EQ(side_a_stats.total_handler_retries, 2u);
    EXPECT_EQ(side_a_stats.tx_handler_failures, 0u);
    EXPECT_EQ(side_a_stats.local_handler_failures, 0u);
    EXPECT_EQ(side_a_stats.local_delivery_packets, 0u);
    EXPECT_EQ(side_a_type.tx_packets, 3u);
    EXPECT_EQ(side_a_type.handler_failures, 0u);
    EXPECT_EQ(side_a_type.relayed_tx_packets, 0u);
    EXPECT_TRUE(side_a_stats.adaptive.auto_balancing_enabled);
    EXPECT_GT(side_a_stats.adaptive.estimated_capacity_bps, 0u);
    EXPECT_GE(side_a_stats.adaptive.peak_capacity_bps, side_a_stats.adaptive.estimated_capacity_bps);
    EXPECT_GT(side_a_stats.adaptive.current_usage_bps, 0u);
    EXPECT_GE(side_a_stats.adaptive.peak_usage_bps, side_a_stats.adaptive.current_usage_bps);
    EXPECT_EQ(side_a_stats.adaptive.effective_weight,
              std::max<uint64_t>(side_a_stats.adaptive.available_headroom_bps, 1));
    EXPECT_GE(side_a_stats.adaptive.sample_count, 3u);
    EXPECT_GT(side_a_stats.adaptive.last_observed_ms, 0u);
    uint64_t side_b_gps = 0;
    for (const auto& item : side_b_stats.data_types) {
        if (item.data_type == gps) {
            side_b_gps = item.tx_packets;
            break;
        }
    }
    EXPECT_EQ(side_b_gps, 0u);
}

// Not ported: relay_exports_runtime_stats_with_route_and_bandwidth_details
// (the Relay role is not part of this port yet; it is ported after the
// router).

TEST(RoutingDiscoveryRuntimeStats, RouterRuntimeStatsTrackIngressLocalHandlerFailuresAndRelayedRx) {
    ensure_topology_test_schema();

    auto failing = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [](const Packet&) -> Result<void> {
        return Err(TelemetryError::HandlerError("local handler failed"));
    });
    auto router = Router::new_with_clock(RouterConfig::make({failing}), zero_clock());
    const RouterSideId side = router->add_side_packet("INGRESS", [](const Packet&) -> Result<void> { return Ok(); });

    const DataType gps = DataType::named("GPS_DATA");
    const Packet pkt = f32_packet(gps, {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD")}, 1);
    const Result<void> result = router->rx_from_side(pkt, side);
    ASSERT_TRUE(result.is_err());
    EXPECT_TRUE(result.error().is(TelemetryError::Kind::HandlerError, "local handler failed"));

    const auto stats = router->export_runtime_stats();
    const auto& ingress = side_stats(stats, side);
    const auto& gps_stats = type_stats(ingress, gps);

    EXPECT_EQ(stats.total_handler_failures, 1u);
    EXPECT_EQ(stats.total_handler_retries, static_cast<uint64_t>(config::MAX_HANDLER_RETRIES));
    EXPECT_EQ(ingress.rx_packets, 1u);
    EXPECT_GT(ingress.rx_bytes, 0u);
    EXPECT_EQ(ingress.relayed_rx_packets, 1u);
    EXPECT_EQ(ingress.local_delivery_packets, 0u);
    EXPECT_EQ(ingress.local_handler_failures, 1u);
    EXPECT_EQ(ingress.total_handler_retries, static_cast<uint64_t>(config::MAX_HANDLER_RETRIES));
    EXPECT_EQ(gps_stats.rx_packets, 1u);
    EXPECT_EQ(gps_stats.relayed_rx_packets, 1u);
    EXPECT_EQ(gps_stats.handler_failures, 1u);
}

// Not ported: relay_runtime_stats_track_tx_failures_and_retries (the Relay
// role is not part of this port yet).

}  // namespace sedsnet::routing_test
