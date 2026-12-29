// Port of upstream src/tests/router_tests/discovery_tests/network_variables.rs:
// network-variable caching, ordering and memory budgets.
#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

#include "routing_discovery_fixtures.hpp"
#include "routing_relay_support.hpp"

namespace sedsnet::routing_test {
namespace {

using PacketSide = ArcFn<Result<void>(const Packet&)>;

PacketSide ok_packet_side() {
    return [](const Packet&) -> Result<void> { return Ok(); };
}

PacketSide into(std::shared_ptr<Router> peer) {
    return [peer](const Packet& pkt) { return peer->rx_from_side(pkt, 0); };
}

// A callback storing every update's values.
ArcFn<Result<void>(const Packet&)> record_values(std::shared_ptr<std::vector<std::vector<float>>> out) {
    return [out](const Packet& pkt) -> Result<void> {
        SEDS_TRY_ASSIGN(auto values, pkt.data_as_f32());
        out->push_back(std::move(values));
        return Ok();
    };
}

TEST(RoutingDiscoveryNetworkVariables, ManagedVariableRequestReplaysLatestValueToEndpointHandler) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    PacketLog seen_client;

    auto source = Router::new_with_clock(config_with({noop_handler(ep)}).with_sender("SOURCE"), zero_clock());
    ASSERT_TRUE(source->enable_managed_variable(ty).is_ok());
    const float values[] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(source->log<float>(ty, std::span<const float>(values)).is_ok());

    auto client = Router::new_with_clock(
        config_with({EndpointHandler::new_packet_handler(ep, seen_client.handler())}).with_sender("CLIENT_RESTARTED"),
        zero_clock());
    ASSERT_TRUE(client->enable_managed_variable(ty).is_ok());

    source->add_side_packet("to-client", into(client));
    client->add_side_packet("to-source", into(source));

    ASSERT_TRUE(client->request_managed_variable(ty).is_ok());
    ASSERT_TRUE(source->process_all_queues().is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());

    const auto seen = seen_client.snapshot();
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].data_type(), ty);
    EXPECT_EQ(f32s(seen[0]), (std::vector<float>{1.0f, 2.0f, 3.0f}));
}

TEST(RoutingDiscoveryNetworkVariables, ReadOnlyVariableReplicaRelaysRefreshRequest) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    PacketLog forwarded;
    auto bridge = Router::new_with_clock(RouterConfig{}.with_sender("READ_ONLY_BRIDGE"), zero_clock());
    ASSERT_TRUE(bridge->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    ASSERT_TRUE(bridge->seed_managed_variable(f32_packet(ty, {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("RADIO")}, 0)).is_ok());
    const RouterSideId ingress = bridge->add_side_packet("client", ok_packet_side());
    bridge->add_side_packet("owner", forwarded.handler());

    const Packet request = discovery::build_managed_variable_request("CLIENT", 1, ty).value();
    ASSERT_TRUE(bridge->rx_from_side(request, ingress).is_ok());
    ASSERT_TRUE(bridge->process_all_queues().is_ok());

    const auto packets = forwarded.snapshot();
    EXPECT_TRUE(std::any_of(packets.begin(), packets.end(), [&](const Packet& packet) {
        if (packet.data_type() != DataType::MANAGED_VARIABLE_REQUEST) return false;
        auto decoded = discovery::decode_managed_variable_request(packet);
        return decoded.is_ok() && decoded.value() == ty;
    }));
    const auto topology = bridge->export_topology();
    auto client_route = std::find_if(topology.routes.begin(), topology.routes.end(),
                                     [&](const auto& route) { return route.side_id == ingress; });
    ASSERT_NE(client_route, topology.routes.end()) << "request ingress becomes a discovered subscriber route";
    EXPECT_NE(std::find(client_route->reachable_network_variables.begin(), client_route->reachable_network_variables.end(), ty),
              client_route->reachable_network_variables.end());
    EXPECT_TRUE(client_route->announcers.empty());
}

TEST(RoutingDiscoveryNetworkVariables, NetworkVariableGetterRequestsMissingValueAndUsesCache) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");

    auto source = Router::new_with_clock(config_with({noop_handler(ep)}).with_sender("NV_SOURCE"), zero_clock());
    ASSERT_TRUE(source->seed_managed_variable(f32_packet(ty, {9.0f, 8.0f, 7.0f}, {ep}, 1)).is_ok());

    auto client = Router::new_with_clock(config_with({noop_handler(ep)}).with_sender("NV_CLIENT"), zero_clock());
    source->add_side_packet("to-client", into(client));
    client->add_side_packet("to-source", into(source));

    {
        auto value = client->get_network_variable(ty, std::nullopt);
        ASSERT_TRUE(value.is_ok());
        EXPECT_FALSE(value->has_value());
    }
    ASSERT_TRUE(source->process_all_queues().is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());

    auto cached = client->get_network_variable(ty, std::nullopt);
    ASSERT_TRUE(cached.is_ok());
    ASSERT_TRUE(cached->has_value());
    EXPECT_EQ(f32s(**cached), (std::vector<float>{9.0f, 8.0f, 7.0f}));
}

TEST(RoutingDiscoveryNetworkVariables, NetworkVariableUpdateCallbackRunsOnInboundCacheChange) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");

    auto source = Router::new_with_clock(config_with({noop_handler(ep)}).with_sender("NV_SOURCE_CB"), zero_clock());
    ASSERT_TRUE(source->seed_managed_variable(f32_packet(ty, {4.0f, 5.0f, 6.0f}, {ep}, 1)).is_ok());

    auto client = Router::new_with_clock(config_with({noop_handler(ep)}).with_sender("NV_CLIENT_CB"), zero_clock());
    auto callback_values = std::make_shared<std::vector<std::vector<float>>>();
    ASSERT_TRUE(client->on_network_variable_update(ty, record_values(callback_values)).is_ok());

    source->add_side_packet("to-client", into(client));
    client->add_side_packet("to-source", into(source));

    {
        auto value = client->get_network_variable(ty, std::nullopt);
        ASSERT_TRUE(value.is_ok());
        EXPECT_FALSE(value->has_value());
    }
    ASSERT_TRUE(source->process_all_queues().is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());

    EXPECT_EQ(*callback_values, (std::vector<std::vector<float>>{{4.0f, 5.0f, 6.0f}}));
    ASSERT_TRUE(client->process_all_queues().is_ok());
    EXPECT_EQ(callback_values->size(), 1u);
}

TEST(RoutingDiscoveryNetworkVariables, NetworkVariableRejectsAnOutOfOrderOlderUpdate) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side = router->add_side_packet("wire", ok_packet_side());
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    auto observed = std::make_shared<std::vector<std::vector<float>>>();
    ASSERT_TRUE(router->on_network_variable_update(ty, record_values(observed)).is_ok());

    const Packet newest = f32_packet(ty, {1.0f, 1.0f, 1.0f}, {ep}, 200).with_nonce(3);
    const Packet older = f32_packet(ty, {0.0f, 0.0f, 0.0f}, {ep}, 100).with_nonce(2);
    ASSERT_TRUE(router->rx_from_side(newest, side).is_ok());
    ASSERT_TRUE(router->rx_from_side(older, side).is_ok());

    auto cached = router->get_cached_network_variable(ty);
    ASSERT_TRUE(cached.is_ok() && cached->has_value());
    EXPECT_EQ(f32s(**cached), (std::vector<float>{1.0f, 1.0f, 1.0f}));
    EXPECT_EQ(*observed, (std::vector<std::vector<float>>{{1.0f, 1.0f, 1.0f}}));
}

TEST(RoutingDiscoveryNetworkVariables, NetworkVariableAcceptsRapidSameTimestampUpdates) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side = router->add_side_packet("wire", ok_packet_side());
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());

    const Packet first = f32_packet(ty, {1.0f, 1.0f, 1.0f}, {ep}, 0).with_nonce(UINT16_MAX);
    const Packet second = f32_packet(ty, {0.0f, 0.0f, 0.0f}, {ep}, 0).with_nonce(1);
    ASSERT_TRUE(router->rx_from_side(first, side).is_ok());
    ASSERT_TRUE(router->rx_from_side(second, side).is_ok());

    auto cached = router->get_cached_network_variable(ty);
    ASSERT_TRUE(cached.is_ok() && cached->has_value());
    EXPECT_EQ(f32s(**cached), (std::vector<float>{0.0f, 0.0f, 0.0f}));
}

TEST(RoutingDiscoveryNetworkVariables, CompactSenderAliasCannotRollBackANewerManagedValue) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side =
        router->add_side_packed("wire", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());

    const Packet newest = raw_packet(ty, {ep}, "GROUND_STATION", 200, f32_le({1.0f, 1.0f, 1.0f}));
    ASSERT_TRUE(router->seed_managed_variable(newest).is_ok());

    const Packet stale = raw_packet(ty, {ep}, "GROUND_STATION", 100, f32_le({0.0f, 0.0f, 0.0f}));
    const auto stale_wire = wire_format::pack_packet(stale);
    ASSERT_TRUE(router->rx_packed_from_side(stale_wire, side).is_ok());

    auto cached = router->get_cached_network_variable(ty);
    ASSERT_TRUE(cached.is_ok() && cached->has_value());
    EXPECT_EQ(f32s(**cached), (std::vector<float>{1.0f, 1.0f, 1.0f}));
}

TEST(RoutingDiscoveryNetworkVariables, NetworkVariableSetterCachesAndRespectsPermissions) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto router = Router::new_with_clock(config_with({noop_handler(ep)}), zero_clock());
    const Packet pkt = f32_packet(ty, {1.0f, 2.0f, 3.0f}, {ep}, 1);

    ASSERT_TRUE(router->set_network_variable(pkt).is_ok());
    {
        auto cached = router->get_cached_network_variable(ty);
        ASSERT_TRUE(cached.is_ok() && cached->has_value());
        EXPECT_EQ(f32s(**cached), (std::vector<float>{1.0f, 2.0f, 3.0f}));
    }

    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    {
        auto result = router->set_network_variable(pkt);
        ASSERT_TRUE(result.is_err());
        EXPECT_EQ(result.error(), TelemetryError::PermissionDenied());
    }
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::WRITE_ONLY).is_ok());
    {
        auto result = router->get_cached_network_variable(ty);
        ASSERT_TRUE(result.is_err());
        EXPECT_EQ(result.error(), TelemetryError::PermissionDenied());
    }
}

TEST(RoutingDiscoveryNetworkVariables, ReentrantNetworkVariableUpdatePrecedesOrdinaryUserQueue) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto router_slot = std::make_shared<std::weak_ptr<Router>>();
    auto seen = std::make_shared<std::vector<std::vector<float>>>();
    auto injected = std::make_shared<std::atomic<bool>>(false);

    auto router = Router::new_with_clock(RouterConfig{}.with_sender("NV_PRIORITY"), zero_clock());
    *router_slot = router;

    router->add_side_packet("wire", [router_slot, seen, injected, ty, ep](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == ty) {
            SEDS_TRY_ASSIGN(auto values, pkt.data_as_f32());
            seen->push_back(std::move(values));
            if (!injected->exchange(true)) {
                const float next[] = {4.0f, 5.0f, 6.0f};
                SEDS_TRY_ASSIGN(Packet update, Packet::from_f32_slice(ty, next, std::span<const DataEndpoint>(&ep, 1), 2));
                SEDS_TRY(router_slot->lock()->set_network_variable(std::move(update)));
            }
        }
        return Ok();
    });

    ASSERT_TRUE(router->tx(f32_packet(ty, {1.0f, 2.0f, 3.0f}, {ep}, 1)).is_ok());
    seen->clear();
    ASSERT_TRUE(router->tx_queue(f32_packet(ty, {7.0f, 8.0f, 9.0f}, {ep}, 3)).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());

    EXPECT_EQ(*seen, (std::vector<std::vector<float>>{{4.0f, 5.0f, 6.0f}, {7.0f, 8.0f, 9.0f}}));
}

TEST(RoutingDiscoveryNetworkVariables, CompactTransportCallbackPreservesNetworkVariablePriority) {
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto priorities = std::make_shared<std::vector<uint8_t>>();
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("NV_WIRE_PRIORITY"), zero_clock());
    router->add_side_packed_with_priority_and_options(
        "wire",
        [priorities](std::span<const uint8_t>, uint8_t priority) -> Result<void> {
            priorities->push_back(priority);
            return Ok();
        },
        RouterSideOptions{}.with_small_packet_transport(24));

    ASSERT_TRUE(router->set_network_variable(f32_packet(ty, {1.0f, 2.0f, 3.0f}, {ep}, 1)).is_ok());

    EXPECT_GT(priorities->size(), 1u) << "test packet should use transport chunks";
    EXPECT_TRUE(std::all_of(priorities->begin(), priorities->end(), [](uint8_t p) { return p == 254; }));
}

TEST(RoutingDiscoveryNetworkVariables, RouterAndRelayMemoryLayoutExportsQueueBreakdown) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const auto memory = config::RuntimeMemoryConfig::make(4096, 8, 512, 2.0).value();
    auto router =
        Router::new_with_clock(config_with({noop_handler(ep)}).with_memory_config(memory).value(), zero_clock());
    const Json router_json = Json::parse(router->export_memory_layout_json());
    EXPECT_EQ(router_json.str("kind"), "router");
    EXPECT_EQ(router_json.u64("shared_queue_bytes_allocated"), 4096u);
    EXPECT_GT(router_json.u64("shared_queue_bytes_allocated"), 0u);
    EXPECT_TRUE(router_json.is_u64("rx_queue_bytes_used"));
    EXPECT_GT(router_json.u64("tx_queue_bytes_allocated"), 0u);
    EXPECT_TRUE(router_json.is_u64("network_variable_cache_bytes_used"));
    EXPECT_EQ(router_json.u64("recent_rx_bytes_allocated"), 64u);

    auto relay_cfg = RelayConfig().with_memory_config(memory);
    ASSERT_TRUE(relay_cfg.is_ok());
    auto relay = new_relay_with_config(std::move(relay_cfg).value(), zero_clock());
    const Json relay_json = Json::parse(relay->export_memory_layout_json());
    EXPECT_EQ(relay_json.str("kind"), "relay");
    EXPECT_EQ(relay_json.u64("shared_queue_bytes_allocated"), 4096u);
    EXPECT_GT(relay_json.u64("shared_queue_bytes_allocated"), 0u);
    EXPECT_TRUE(relay_json.is_u64("rx_queue_bytes_used"));
    EXPECT_GT(relay_json.u64("replay_queue_bytes_allocated"), 0u);
    EXPECT_EQ(relay_json.u64("recent_rx_bytes_allocated"), 64u);
}

TEST(RoutingDiscoveryNetworkVariables, RouterRuntimeMemoryBudgetCapsQueuedState) {
    (void)config::try_get_message_meta(DataType::TELEMETRY_ERROR);
    ensure_common_test_schema();
    // This best-effort fixture is declared in the test schema, but is not a
    // built-in protocol type or part of the smaller common fixture. Register
    // only its declared runtime metadata when running this test in isolation.
    if (!DataType::try_named("BAROMETER_DATA")) {
        auto fixture = config::schema_snapshot_from_json_str(test::read_file(test::root_path("telemetry_config.test.json")));
        ASSERT_TRUE(fixture.is_ok());
        auto barometer = std::find_if(fixture->types.begin(), fixture->types.end(),
                                      [](const auto& ty) { return ty.name == "BAROMETER_DATA"; });
        ASSERT_NE(barometer, fixture->types.end());
        ASSERT_TRUE(config::register_data_type_with_description(barometer->name, barometer->description,
                                                                barometer->element, barometer->endpoints,
                                                                barometer->reliable, barometer->priority)
                        .is_ok());
    }
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    // Leave room for the initial discovery snapshot, then verify that
    // sustained user traffic remains within the shared pool.
    const size_t budget = router::sat_add(config::schema_bytes_used(), 16'384);
    const auto memory = config::RuntimeMemoryConfig::make(budget, 8, 512, 1.5).value();
    auto router =
        Router::new_with_clock(config_with({noop_handler(ep)}).with_memory_config(memory).value(), zero_clock());
    router->add_side_packed("budget-link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });

    // Saturate with best-effort reports: accepted reliable originals are
    // protected and exert backpressure instead of silently losing ownership.
    const DataType barometer = DataType::named("BAROMETER_DATA");
    for (uint64_t idx = 0; idx < 300; ++idx) {
        const float values[] = {static_cast<float>(idx), 2.0f, 3.0f};
        ASSERT_TRUE(router->log_queue_ts<float>(barometer, idx, std::span<const float>(values)).is_ok());
        ASSERT_TRUE(router
                        ->rx_queue(f32_packet(barometer, {9.0f, 8.0f, static_cast<float>(idx)},
                                              {DataEndpoint::named("SD_CARD")}, idx + 10'000))
                        .is_ok());
    }

    const Json json = Json::parse(router->export_memory_layout_json());
    const uint64_t used = json.u64("shared_queue_bytes_used");
    const uint64_t allocated = json.u64("shared_queue_bytes_allocated");
    EXPECT_EQ(allocated, static_cast<uint64_t>(budget));
    EXPECT_LE(used, allocated) << "router queued state exceeded runtime memory budget: used=" << used
                               << " allocated=" << allocated;
    // `debug_shared_queue_bytes_used`.
    EXPECT_LE(router->state.lock()->shared_queue_bytes_used(), budget);
    EXPECT_LT(json.u64("rx_queue_len") + json.u64("tx_queue_len"), 600u)
        << "low budget should evict older queued work instead of growing without bound";
}

TEST(RoutingDiscoveryNetworkVariables, RelayRuntimeMemoryBudgetCapsQueuedState) {
    ensure_common_test_schema();
    // The shared ceiling includes the process-wide registered schema. Other
    // tests legitimately add types before this runs; retain an 8 KiB queue
    // allowance above that existing metadata instead of requiring its eviction.
    const size_t budget = router::sat_add(config::schema_bytes_used(), 8192);
    const auto memory = config::RuntimeMemoryConfig::make(budget, 8, 512, 1.5).value();
    auto relay_cfg = RelayConfig().with_memory_config(memory);
    ASSERT_TRUE(relay_cfg.is_ok());
    auto relay = new_relay_with_config(std::move(relay_cfg).value(), zero_clock());
    const RelaySideId side_a = relay->add_side_packet("A", ignore_packets());
    relay->add_side_packet("B", ignore_packets());

    for (uint64_t idx = 0; idx < 400; ++idx) {
        ASSERT_TRUE(relay
                        ->rx_from_side(side_a, f32_packet(DataType::named("GPS_DATA"),
                                                          {static_cast<float>(idx), 4.0f, 5.0f},
                                                          {DataEndpoint::named("RADIO")}, idx))
                        .is_ok());
    }

    const Json json = Json::parse(relay->export_memory_layout_json());
    const uint64_t used = json.u64("shared_queue_bytes_used");
    const uint64_t allocated = json.u64("shared_queue_bytes_allocated");
    EXPECT_EQ(allocated, static_cast<uint64_t>(budget));
    EXPECT_LE(used, allocated) << "relay queued state exceeded runtime memory budget: used=" << used
                               << " allocated=" << allocated;
    EXPECT_LT(json.u64("rx_queue_len"), 400u)
        << "low budget should evict older relay RX work instead of growing without bound";
}

}  // namespace
}  // namespace sedsnet::routing_test
