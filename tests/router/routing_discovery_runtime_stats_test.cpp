// Port of upstream src/tests/router_tests/discovery_tests/runtime_stats.rs:
// router runtime statistics export.
#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "routing_relay_support.hpp"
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

TEST(RoutingDiscoveryRuntimeStats, RelayExportsRuntimeStatsWithRouteAndBandwidthDetails) {
    ensure_topology_test_schema();

    ManualClock clock;
    auto relay = new_relay(clock.boxed());
    const RelaySideId side_a = relay->add_side_packet("A", [clock](const Packet&) -> Result<void> {
        clock.advance(1);
        return Ok();
    });
    const RelaySideId side_b = relay->add_side_packet("B", [clock](const Packet&) -> Result<void> {
        clock.advance(4);
        return Ok();
    });
    const RelaySideId side_c = relay->add_side_packet("C", [](const Packet&) -> Result<void> { return Ok(); });

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    const DataType gps = DataType::named("GPS_DATA");
    ASSERT_TRUE(relay->rx_from_side(side_a, announce("REMOTE_A", 0, {radio})).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_b, announce("REMOTE_B", 1, {radio})).is_ok());
    ASSERT_TRUE(relay->process_rx_queue().is_ok());

    ASSERT_TRUE(relay->set_source_route_mode(side_c, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(relay->set_route(side_c, side_b, false).is_ok());
    ASSERT_TRUE(relay->set_route_weight(side_c, side_a, 2).is_ok());
    ASSERT_TRUE(relay->set_route_weight(side_c, side_b, 1).is_ok());
    ASSERT_TRUE(relay->set_route_priority(side_c, side_a, 4).is_ok());
    ASSERT_TRUE(relay->set_typed_route(side_c, gps, side_a, true).is_ok());
    ASSERT_TRUE(relay->set_typed_route(side_c, gps, side_b, false).is_ok());

    for (uint64_t seq = 0; seq < 6; ++seq) {
        const float s = static_cast<float>(seq);
        ASSERT_TRUE(relay->rx_from_side(side_c, f32_packet(gps, {s, s + 1.0f, s + 2.0f}, {radio}, seq)).is_ok());
    }
    const auto queued = relay->export_runtime_stats();
    EXPECT_EQ(queued.queues.rx_len, 6u);
    EXPECT_GT(queued.queues.rx_bytes, 0u);
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    const auto stats = relay->export_runtime_stats();
    {
        auto it = std::find_if(stats.route_modes.begin(), stats.route_modes.end(),
                               [&](const auto& mode) { return mode.src_side_id == std::optional<size_t>(side_c); });
        ASSERT_NE(it, stats.route_modes.end());
        EXPECT_EQ(it->selection_mode, std::optional<RouteSelectionMode>(RouteSelectionMode::Weighted));
    }
    const std::optional<size_t> src_c = side_c;
    EXPECT_TRUE(std::any_of(stats.route_overrides.begin(), stats.route_overrides.end(), [&](const auto& route) {
        return route.src_side_id == src_c && route.dst_side_id == side_b && !route.enabled;
    }));
    EXPECT_TRUE(std::any_of(stats.route_weights.begin(), stats.route_weights.end(), [&](const auto& weight) {
        return weight.src_side_id == src_c && weight.dst_side_id == side_a && weight.weight == 2;
    }));
    EXPECT_TRUE(std::any_of(stats.route_priorities.begin(), stats.route_priorities.end(), [&](const auto& priority) {
        return priority.src_side_id == src_c && priority.dst_side_id == side_a && priority.priority == 4;
    }));
    EXPECT_TRUE(std::any_of(stats.typed_route_overrides.begin(), stats.typed_route_overrides.end(),
                            [&](const auto& route) {
                                return route.src_side_id == src_c && route.data_type == gps &&
                                       route.dst_side_id == side_a && route.enabled;
                            }));
    EXPECT_TRUE(std::any_of(stats.typed_route_overrides.begin(), stats.typed_route_overrides.end(),
                            [&](const auto& route) {
                                return route.src_side_id == src_c && route.data_type == gps &&
                                       route.dst_side_id == side_b && !route.enabled;
                            }));
    EXPECT_EQ(stats.queues.rx_len, 0u);
    EXPECT_EQ(stats.queues.tx_len, 0u);
    EXPECT_EQ(stats.total_handler_failures, 0u);
    EXPECT_EQ(stats.total_handler_retries, 0u);

    const auto& ingress_stats = side_stats(stats, side_c);
    EXPECT_EQ(ingress_stats.rx_packets, 6u);
    EXPECT_EQ(ingress_stats.relayed_rx_packets, 6u);
    EXPECT_LE(stats.reliable.reliable_return_route_count, static_cast<size_t>(ingress_stats.rx_packets));
    const auto& ingress_type = type_stats(ingress_stats, gps);
    EXPECT_EQ(ingress_type.rx_packets, 6u);
    EXPECT_EQ(ingress_type.relayed_rx_packets, 6u);
    const auto& egress_a = side_stats(stats, side_a);
    const auto& egress_b = side_stats(stats, side_b);
    EXPECT_GT(egress_a.tx_packets, egress_b.tx_packets);
    EXPECT_GT(egress_a.adaptive.estimated_capacity_bps, 0u);
    EXPECT_GT(egress_a.adaptive.current_usage_bps, 0u);
    EXPECT_GE(egress_a.adaptive.peak_usage_bps, egress_a.adaptive.current_usage_bps);
    EXPECT_EQ(egress_a.adaptive.effective_weight, std::max<uint64_t>(egress_a.adaptive.available_headroom_bps, 1));
    EXPECT_GT(egress_a.adaptive.last_observed_ms, 0u);
    uint64_t egress_b_gps = 0;
    for (const auto& item : egress_b.data_types) {
        if (item.data_type == gps) {
            egress_b_gps = item.tx_packets;
            break;
        }
    }
    EXPECT_EQ(egress_b_gps, 0u);
    EXPECT_GE(stats.discovery.route_count, 2u);
}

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

TEST(RoutingDiscoveryRuntimeStats, RelayRuntimeStatsTrackTxFailuresAndRetries) {
    ensure_topology_test_schema();

    auto relay = new_relay(zero_clock());
    const RelaySideId side_a = relay->add_side_packet(
        "A", [](const Packet&) -> Result<void> { return Err(TelemetryError::Io("side tx failed hard")); });
    const RelaySideId side_b = relay->add_side_packet("B", [](const Packet&) -> Result<void> { return Ok(); });
    const RelaySideId side_c = relay->add_side_packet("C", [](const Packet&) -> Result<void> { return Ok(); });

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    const DataType gps = DataType::named("GPS_DATA");
    ASSERT_TRUE(relay->rx_from_side(side_a, announce("REMOTE_A", 0, {radio})).is_ok());
    ASSERT_TRUE(relay->process_rx_queue().is_ok());

    ASSERT_TRUE(relay->set_source_route_mode(side_c, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(relay->set_route(side_c, side_b, false).is_ok());
    ASSERT_TRUE(relay->set_route_priority(side_c, side_a, 0).is_ok());

    ASSERT_TRUE(relay->rx_from_side(side_c, f32_packet(gps, {9.0f, 8.0f, 7.0f}, {radio}, 42)).is_ok());
    const Result<void> processed = relay->process_all_queues();
    ASSERT_TRUE(processed.is_err());
    EXPECT_TRUE(processed.error().is(TelemetryError::Kind::Io, "side tx failed hard"));

    const auto stats = relay->export_runtime_stats();
    const auto& failing_side = side_stats(stats, side_a);
    const auto& ingress = side_stats(stats, side_c);
    uint64_t gps_failures = 0;
    uint64_t gps_tx_retries = 0;
    for (const auto& item : failing_side.data_types) {
        if (item.data_type == gps) {
            gps_failures = item.handler_failures;
            gps_tx_retries = item.tx_retries;
            break;
        }
    }

    const std::optional<size_t> src_c = side_c;
    EXPECT_EQ(stats.total_handler_failures, 1u);
    EXPECT_EQ(stats.total_handler_retries, 1u);
    EXPECT_TRUE(std::any_of(stats.route_overrides.begin(), stats.route_overrides.end(), [&](const auto& route) {
        return route.src_side_id == src_c && route.dst_side_id == side_b && !route.enabled;
    }));
    EXPECT_TRUE(std::any_of(stats.route_priorities.begin(), stats.route_priorities.end(), [&](const auto& priority) {
        return priority.src_side_id == src_c && priority.dst_side_id == side_a && priority.priority == 0;
    }));
    EXPECT_EQ(ingress.rx_packets, 1u);
    EXPECT_EQ(ingress.relayed_rx_packets, 1u);
    EXPECT_EQ(failing_side.tx_packets, 0u);
    EXPECT_EQ(failing_side.tx_handler_failures, 1u);
    EXPECT_EQ(failing_side.tx_retries, 1u);
    EXPECT_EQ(failing_side.total_handler_retries, 1u);
    EXPECT_EQ(gps_failures, 0u);
    EXPECT_EQ(gps_tx_retries, 0u);
}

}  // namespace sedsnet::routing_test
