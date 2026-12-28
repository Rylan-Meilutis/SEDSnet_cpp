// Port of upstream src/tests/router_tests/discovery_tests/reliable_tracking.rs:
// end-to-end reliable tracking, bounded state and queued discovery learning.
#include "routing_support.hpp"

#include <charconv>

namespace sedsnet::routing_test {
namespace {

using discovery::build_discovery_announce;
using discovery::build_discovery_timesync_sources;
using discovery::build_discovery_topology;
using discovery::TopologyBoardNode;
using router::EndpointHandler;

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

// The cfg(test) `Router::debug_*` accessors of upstream memory_stats.rs.
std::optional<size_t> pending_destination_count(const Router& router, uint64_t packet_id) {
    auto st = router.state.lock();
    auto it = st->end_to_end_reliable_tx.find(packet_id);
    if (it == st->end_to_end_reliable_tx.end()) return std::nullopt;
    return it->second->pending_destinations.size();
}
size_t tracked_count(const Router& router) { return router.state.lock()->end_to_end_reliable_tx.size(); }
size_t return_route_count(const Router& router) { return router.state.lock()->reliable_return_routes.size(); }
size_t shared_queue_bytes_used(const Router& router) { return router.state.lock()->shared_queue_bytes_used(); }
std::tuple<size_t, size_t, size_t> queue_lengths(const Router& router) {
    auto st = router.state.lock();
    return {st->received_queue.len(), st->transmit_queue.len(), st->recent_rx.len()};
}

Packet announce(std::string_view sender, uint64_t ts, std::initializer_list<DataEndpoint> eps) {
    return build_discovery_announce(sender, ts, std::span<const DataEndpoint>(eps.begin(), eps.size())).value();
}

Packet f32_packet(DataType ty, float a, float b, float c, DataEndpoint ep, uint64_t ts) {
    const float vals[] = {a, b, c};
    return Packet::from_f32_slice(ty, vals, std::span<const DataEndpoint>(&ep, 1), ts).value();
}

RouterSideOptions reliable_no_link_local() {
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = false;
    return opts;
}

auto ok_packed = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
auto ok_packet = [](const Packet&) -> Result<void> { return Ok(); };

uint64_t owner_hash(std::string_view name) {
    return packet::hash_bytes_u64(0x517C'C1B7'2722'0A95ull,
                                  std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(name.data()), name.size()));
}

bool is_io(const Result<void>& r, std::string_view msg) {
    return r.is_err() && r.error().is(TelemetryError::Kind::Io, msg);
}

/// `json["key"].as_u64()` on the flat layout JSON of
/// `export_memory_layout_json` (serde_json upstream).
std::optional<uint64_t> json_u64(const std::string& json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\":";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return std::nullopt;
    pos += needle.size();
    while (pos < json.size() && json[pos] == ' ') ++pos;
    uint64_t value = 0;
    auto res = std::from_chars(json.data() + pos, json.data() + json.size(), value);
    if (res.ec != std::errc()) return std::nullopt;
    return value;
}

std::string repeat(char c, size_t n) { return std::string(n, c); }

}  // namespace

TEST(RoutingDiscoveryReliableTracking, RouteExpiryDoesNotAcknowledgeEitherReliableMode) {
    ensure_topology_test_schema();
    for (ReliableMode mode : {ReliableMode::Ordered, ReliableMode::Unordered}) {
        const DataEndpoint radio = DataEndpoint::named("RADIO");
        auto registered = config::register_data_type_with_description(
            mode == ReliableMode::Ordered ? "ORDERED_EXPIRY" : "UNORDERED_EXPIRY", "expiry reliability fixture",
            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
            std::span<const DataEndpoint>(&radio, 1), mode, 1);
        ASSERT_TRUE(registered.is_ok());
        const DataType ty = registered.value();

        ManualClock now_ms;
        auto router = Router::new_with_clock(RouterConfig{}.with_sender("SRC"), now_ms.boxed());
        const RouterSideId side = router->add_side_packed_with_options("link", ok_packed, reliable_no_link_local());

        ASSERT_TRUE(router->rx_from_side(announce("DEST_A", 0, {radio}), side).is_ok());
        ASSERT_TRUE(router->rx_from_side(announce("DEST_B", 0, {radio}), side).is_ok());

        const Packet pkt = f32_packet(ty, 11.0f, 0.0f, 0.0f, radio, 11);
        const uint64_t packet_id = pkt.packet_id();
        ASSERT_TRUE(router->tx(pkt).is_ok());
        EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(2));

        std::array<uint8_t, 8> id_bytes{};
        for (size_t i = 0; i < 8; ++i) id_bytes[i] = static_cast<uint8_t>(packet_id >> (8 * i));
        auto ack = Packet::make(DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints.span(),
                                "E2EACK:DEST_A", 0,
                                sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(id_bytes)));
        ASSERT_TRUE(ack.is_ok());
        ASSERT_TRUE(router->rx_from_side(ack.value(), side).is_ok());
        EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(1));

        now_ms.set(discovery::DISCOVERY_ROUTE_TTL_MS + 1);
        ASSERT_TRUE(router->periodic_no_timesync(0).is_ok());
        // Neither an ordered nor an unordered destination has ACKed. Route
        // expiry may change retry routing, never delivery success.
        EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(1));
    }
}

TEST(RoutingDiscoveryReliableTracking, InFlightEndToEndDestinationsSurviveTopologyReachabilityChanges) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("SRC"), StepClock::new_box(0, 0));
    const RouterSideId side = router->add_side_packed_with_options("link", ok_packed, reliable_no_link_local());

    ASSERT_TRUE(router->rx_from_side(announce("DEST_A", 0, {DataEndpoint::named("RADIO")}), side).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("DEST_B", 0, {DataEndpoint::named("RADIO")}), side).is_ok());

    const Packet pkt = f32_packet(DataType::named("GPS_DATA"), 21.0f, 0.0f, 0.0f, DataEndpoint::named("RADIO"), 21);
    const uint64_t packet_id = pkt.packet_id();
    ASSERT_TRUE(router->tx(pkt).is_ok());
    EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(2));

    ASSERT_TRUE(router->rx_from_side(announce("DEST_A", 1, {DataEndpoint::named("SD_CARD")}), side).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce("DEST_B", 1, {DataEndpoint::named("SD_CARD")}), side).is_ok());

    EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(2));
}

TEST(RoutingDiscoveryReliableTracking, InFlightEndToEndDestinationsSurviveRuntimeDataTypeRemoval) {
    ensure_common_test_schema();
    constexpr std::string_view type_name = "DISCOVERY_INFLIGHT_TYPE_9101";
    (void)config::remove_data_type_by_name(type_name);
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto registered = config::register_data_type_with_description(
        type_name, "inflight custom type", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data),
        std::span<const DataEndpoint>(&radio, 1), ReliableMode::None, 3);
    ASSERT_TRUE(registered.is_ok());
    const DataType custom_ty = registered.value();

    auto router = Router::new_with_clock(RouterConfig{}.with_sender("SRC"), StepClock::new_box(0, 0));
    const RouterSideId side = router->add_side_packed_with_options("link", ok_packed, reliable_no_link_local());

    ASSERT_TRUE(router->rx_from_side(announce("DEST_A", 0, {radio}), side).is_ok());

    const uint8_t payload[] = {1, 2, 3, 4};
    const Packet pkt = Packet::make(custom_ty, std::span<const DataEndpoint>(&radio, 1), "SRC", 0,
                                    sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)))
                           .value();
    const uint64_t packet_id = pkt.packet_id();
    // This best-effort schema requests a receipt explicitly. Ordinary
    // best-effort telemetry must not acquire tracking implicitly; the frozen
    // contract must still survive removal of its runtime schema definition.
    const uint64_t targets[] = {owner_hash("DEST_A")};
    auto wire = wire_format::pack_packet_with_wire_contract(pkt, std::nullopt, message_meta(custom_ty).element, targets);
    ASSERT_TRUE(wire.is_ok());
    ASSERT_TRUE(router->tx_packed(wire.value()).is_ok());
    EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(1));

    auto removed = config::remove_data_type_by_name(type_name);
    ASSERT_TRUE(removed.is_ok());
    EXPECT_TRUE(removed.value());
    ASSERT_TRUE(router->periodic_no_timesync(0).is_ok());
    EXPECT_EQ(pending_destination_count(*router, packet_id), std::optional<size_t>(1));
}

TEST(RoutingDiscoveryReliableTracking, ExplicitTargetContractSkipsWrongLocalRouterDelivery) {
    ensure_common_test_schema();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(DataEndpoint::named("RADIO"),
                                                                [hits](const Packet&) -> Result<void> {
                                                                    hits->fetch_add(1);
                                                                    return Ok();
                                                                })})
            .with_sender("LOCAL"),
        StepClock::new_box(0, 0));
    const RouterSideId side = router->add_side_packet("LINK", ok_packet);

    const Packet pkt = f32_packet(DataType::named("GPS_DATA"), 41.0f, 0.0f, 0.0f, DataEndpoint::named("RADIO"), 41);
    const uint64_t targets[] = {owner_hash("OTHER_DEST")};
    auto wire = wire_format::pack_packet_with_wire_contract(
        pkt, wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 0},
        message_meta(pkt.data_type()).element, targets);
    ASSERT_TRUE(wire.is_ok());
    ASSERT_TRUE(router->rx_packed_from_side(wire.value(), side).is_ok());
    EXPECT_EQ(hits->load(), 0u);
}

TEST(RoutingDiscoveryReliableTracking, ReliableRouterStateStaysBoundedUnderUnackedTraffic) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("SRC"), StepClock::new_box(0, 0));
    const RouterSideId side = router->add_side_packed_with_options("link", ok_packed, reliable_side());

    ASSERT_TRUE(router->rx_from_side(announce("DEST_A", 0, {DataEndpoint::named("RADIO")}), side).is_ok());

    const size_t max_pending = std::max<size_t>(config::RELIABLE_MAX_END_TO_END_PENDING, 1);
    for (size_t idx = 0; idx < max_pending + 4; ++idx) {
        (void)router->tx(f32_packet(DataType::named("GPS_DATA"), static_cast<float>(idx), 0.0f, 0.0f,
                                    DataEndpoint::named("RADIO"), idx));
    }

    EXPECT_LE(tracked_count(*router), max_pending);

    const size_t max_routes = std::max<size_t>(config::RELIABLE_MAX_RETURN_ROUTES, 1);
    for (size_t idx = 0; idx < max_routes + 4; ++idx) {
        ASSERT_TRUE(router
                        ->rx_from_side(f32_packet(DataType::named("GPS_DATA"), static_cast<float>(idx), 1.0f, 0.0f,
                                                  DataEndpoint::named("RADIO"), 1000 + idx),
                                       side)
                        .is_ok());
    }

    EXPECT_LE(return_route_count(*router), max_routes);
}

TEST(RoutingDiscoveryReliableTracking, DiscoveryTopologyCountsAgainstSharedQueueBudget) {
    ensure_topology_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side = router->add_side_packed("link", ok_packed);

    size_t refused = 0;
    for (size_t idx = 0; idx < 128; ++idx) {
        TopologyBoardNode node;
        node.sender_id = "REMOTE_BOARD_" + std::to_string(idx) + "_" + repeat('x', 512);
        node.reachable_endpoints = {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")};
        node.reachable_timesync_sources = {"TIME_" + std::to_string(idx) + "_" + repeat('y', 256)};
        node.connections = {"CONN_" + std::to_string(idx) + "_" + repeat('z', 512)};
        const std::vector<TopologyBoardNode> boards = {node};
        const std::string sender = "SRC_" + std::to_string(idx);
        const Packet pkt = build_discovery_topology(sender, idx, boards).value();
        const Result<void> result = router->rx_from_side(pkt, side);
        if (result.is_ok()) continue;
        if (is_io(result, "shared priority queue saturated")) {
            refused += 1;
        } else {
            FAIL() << "unexpected topology admission result: " << result.error().to_string();
        }
    }

    EXPECT_LE(shared_queue_bytes_used(*router), config::MAX_QUEUE_BUDGET)
        << "discovery topology state must be part of the shared queue budget";
    EXPECT_GT(refused, 0u) << "excess metadata must be refused";
    bool retained = false;
    for (const auto& route : router->export_topology().routes) {
        if (route.side_id != side) continue;
        for (const auto& peer : route.announcers) retained = retained || peer.sender_id == "SRC_0";
    }
    EXPECT_TRUE(retained) << "new topology must not erase a retained peer";
}

// Upstream re-runs this test in a fresh child process because other tests'
// process-global schema registrations can push the catalog past the
// fixture's 24 KiB. Here a `CommonSchemaOnly` guard restores the same
// starting schema in-process instead.
TEST(RoutingDiscoveryReliableTracking, MultiNodeMemoryExhaustionKeepsRuntimePoolsBounded) {
    CommonSchemaOnly common_schema;
    ensure_topology_test_schema();
    const size_t budget = 24 * 1024;
    auto memory = config::RuntimeMemoryConfig::make(budget, 16, 512, 1.5);
    ASSERT_TRUE(memory.is_ok());
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    struct Node {
        std::string label;
        std::shared_ptr<Router> router;
        RouterSideId side;
    };
    std::vector<Node> nodes;
    std::vector<uint64_t> max_discovery_seen;

    for (size_t idx = 0; idx < 6; ++idx) {
        auto cfg = RouterConfig::make({EndpointHandler::new_packet_handler(ep, ok_packet)})
                       .with_hostname("MEM_NODE_" + std::to_string(idx))
                       .with_memory_config(memory.value());
        ASSERT_TRUE(cfg.is_ok());
        auto router = Router::new_with_clock(std::move(cfg).value(), zero_clock());
        const RouterSideId side = router->add_side_packed("mesh", ok_packed);
        nodes.push_back(Node{"node-" + std::to_string(idx), router, side});
        max_discovery_seen.push_back(0);
    }

    auto assert_pool = [&](const std::string& label, const Router& router, uint64_t queued_inputs) {
        const std::string json = router.export_memory_layout_json();
        const uint64_t used = json_u64(json, "shared_queue_bytes_used").value();
        const uint64_t allocated = json_u64(json, "shared_queue_bytes_allocated").value();
        EXPECT_EQ(allocated, static_cast<uint64_t>(budget)) << label << ": runtime memory pool changed unexpectedly";
        EXPECT_LE(used, allocated) << label << ": shared queue budget exceeded: layout=" << json;
        EXPECT_LE(json_u64(json, "discovery_bytes_used").value(), allocated)
            << label << ": discovery state exceeded pool: layout=" << json;
        EXPECT_LE(json_u64(json, "rx_queue_bytes_used").value() + json_u64(json, "tx_queue_bytes_used").value(),
                  allocated)
            << label << ": queued packet state exceeded pool: layout=" << json;
        if (queued_inputs > 128) {
            const uint64_t retained = json_u64(json, "rx_queue_len").value() + json_u64(json, "tx_queue_len").value();
            EXPECT_LT(retained, queued_inputs) << label << ": low memory pool did not evict queued work: layout="
                                               << json;
        }
    };
    auto discovery_bytes = [](const Router& router) {
        return json_u64(router.export_memory_layout_json(), "discovery_bytes_used").value();
    };
    auto layout_note = [](const Router& router) {
        const auto [rx, tx, recent] = queue_lengths(router);
        return "layout=" + router.export_memory_layout_json() + "; queue_lengths_rx_tx_recent=(" +
               std::to_string(rx) + ", " + std::to_string(tx) + ", " + std::to_string(recent) +
               "); remaining_e2e_owners=" + std::to_string(tracked_count(router));
    };

    uint64_t queued_inputs = 0;
    for (uint64_t round = 0; round < 180; ++round) {
        std::vector<TopologyBoardNode> topology;
        for (uint64_t slot = 0; slot < 4; ++slot) {
            TopologyBoardNode node;
            node.sender_id = "REMOTE_" + std::to_string(round) + "_" + std::to_string(slot) + "_" +
                             repeat('n', static_cast<size_t>(48 + slot * 8));
            node.reachable_endpoints = {DataEndpoint::named("RADIO")};
            node.reachable_timesync_sources = {"TIME_" + std::to_string(round) + "_" + std::to_string(slot) + "_" +
                                               repeat('t', 32)};
            node.connections = {"LINK_" + std::to_string(round) + "_" + std::to_string(slot) + "_" + repeat('c', 64)};
            topology.push_back(std::move(node));
        }
        const Packet topology_pkt =
            build_discovery_topology("DISCOVERY_SRC_" + std::to_string(round), round, topology).value();

        for (size_t idx = 0; idx < nodes.size(); ++idx) {
            const Node& node = nodes[idx];
            const Router& router = *node.router;
            const Result<void> learned = router.rx_from_side(topology_pkt, node.side);
            ASSERT_TRUE(learned.is_ok() || is_io(learned, "shared priority queue saturated"))
                << node.label << ": topology admission failed at round " << round << ": "
                << learned.error().to_string() << "; queued_inputs=" << queued_inputs << "; " << layout_note(router);
            max_discovery_seen[idx] = std::max(max_discovery_seen[idx], discovery_bytes(router));
            const float logged[] = {static_cast<float>(round), static_cast<float>(idx),
                                    static_cast<float>(round + idx)};
            const Result<void> queued =
                router.log_queue_ts<float>(DataType::named("GPS_DATA"), round * 10 + idx, logged);
            // Retained discovery may leave no room for new telemetry. Reject it
            // explicitly rather than erasing live routes to admit a packet.
            ASSERT_TRUE(queued.is_ok() || is_io(queued, "shared priority queue saturated"))
                << node.label << ": unexpected telemetry admission failure at round " << round << ": "
                << queued.error().to_string() << "; queued_inputs=" << queued_inputs << "; " << layout_note(router);
            const Packet pkt = f32_packet(DataType::named("GPS_DATA"), static_cast<float>(idx),
                                          static_cast<float>(round), 42.0f, DataEndpoint::named("RADIO"),
                                          10'000 + round * 10 + idx);
            const Result<void> received = router.rx_queue(pkt);
            ASSERT_TRUE(received.is_ok() || is_io(received, "shared priority queue saturated"))
                << node.label << ": RX admission failed at round " << round << ": " << received.error().to_string()
                << "; queued_inputs=" << queued_inputs << "; " << layout_note(router);
            queued_inputs += static_cast<uint64_t>(queued.is_ok()) + static_cast<uint64_t>(received.is_ok());

            if (round % 15 == 0) assert_pool(node.label, router, queued_inputs);
        }
    }

    for (size_t idx = 0; idx < nodes.size(); ++idx) {
        assert_pool(nodes[idx].label, *nodes[idx].router, queued_inputs);
        EXPECT_GT(max_discovery_seen[idx], 0u) << nodes[idx].label
                                               << ": pressure test did not add any discovered node state";
    }
}

TEST(RoutingDiscoveryReliableTracking, QueuedPackedDiscoveryLearnsRoutesForLocallyHandledEndpoints) {
    ensure_topology_test_schema();
    PacketLog seen_remote;
    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(DataEndpoint::named("RADIO"), ok_packet)}),
        zero_clock());
    const RouterSideId side_remote = router->add_side_packet("REMOTE", seen_remote.handler());

    const auto discovery_bytes = wire_format::pack_packet(announce("REMOTE_NODE", 0, {DataEndpoint::named("RADIO")}));
    ASSERT_TRUE(router->rx_packed_queue_from_side(discovery_bytes, side_remote).is_ok());
    ASSERT_TRUE(router->process_rx_queue().is_ok());

    const auto topo = router->export_topology();
    ASSERT_EQ(topo.routes.size(), 1u);
    EXPECT_EQ(topo.routes[0].reachable_endpoints, std::vector<DataEndpoint>{DataEndpoint::named("RADIO")});
    EXPECT_EQ(topo.advertised_endpoints, std::vector<DataEndpoint>{DataEndpoint::named("RADIO")});

    ASSERT_TRUE(
        router->tx(f32_packet(DataType::named("GPS_DATA"), 1.0f, 2.0f, 3.0f, DataEndpoint::named("RADIO"), 11))
            .is_ok());

    EXPECT_EQ(count_packets_of_type(seen_remote.snapshot(), DataType::named("GPS_DATA")), 0u);
}

TEST(RoutingDiscoveryReliableTracking, QueuedPacketDiscoveryUpdatesRouteTableAfterFullQueueDrain) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), ok_packet)}),
        zero_clock());
    const RouterSideId side_fill = router->add_side_packet("FILL", ok_packet);

    ASSERT_TRUE(
        router->rx_queue_from_side(announce("AB", 0, {DataEndpoint::named("RADIO"), DataEndpoint::TIME_SYNC}), side_fill)
            .is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());

    const auto topo = router->export_topology();
    ASSERT_EQ(topo.routes.size(), 1u);
    EXPECT_EQ(topo.routes[0].side_name, "FILL");
    EXPECT_EQ(topo.routes[0].reachable_endpoints, std::vector<DataEndpoint>{DataEndpoint::named("RADIO")});
    auto advertised = [&](DataEndpoint ep) {
        return std::find(topo.advertised_endpoints.begin(), topo.advertised_endpoints.end(), ep) !=
               topo.advertised_endpoints.end();
    };
    EXPECT_TRUE(advertised(DataEndpoint::named("SD_CARD"))) << "local endpoints should remain advertised";
    EXPECT_TRUE(advertised(DataEndpoint::named("RADIO")))
        << "learned remote endpoints should be reflected in advertised discovery state";
}

TEST(RoutingDiscoveryReliableTracking, QueuedPackedDiscoveryTimesyncSourcesUpdateRouteTableAfterFullQueueDrain) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), ok_packet)}),
        zero_clock());
    const RouterSideId side_fill = router->add_side_packet("FILL", ok_packet);

    const auto announce_bytes = wire_format::pack_packet(announce("AB", 0, {DataEndpoint::named("RADIO")}));
    ASSERT_TRUE(router->rx_packed_queue_from_side(announce_bytes, side_fill).is_ok());

    const std::string_view source_names[] = {"AB", "AB_BACKUP"};
    const auto sources = build_discovery_timesync_sources("AB", 0, std::span<const std::string_view>(source_names));
    ASSERT_TRUE(sources.is_ok());
    const auto source_bytes = wire_format::pack_packet(sources.value());
    ASSERT_TRUE(router->rx_packed_queue_from_side(source_bytes, side_fill).is_ok());

    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());

    const auto topo = router->export_topology();
    ASSERT_EQ(topo.routes.size(), 1u);
    EXPECT_EQ(topo.routes[0].side_name, "FILL");
    EXPECT_EQ(topo.routes[0].reachable_endpoints, std::vector<DataEndpoint>{DataEndpoint::named("RADIO")});
    EXPECT_EQ(topo.routes[0].reachable_timesync_sources, (std::vector<std::string>{"AB", "AB_BACKUP"}));
    EXPECT_NE(std::find(topo.advertised_timesync_sources.begin(), topo.advertised_timesync_sources.end(), "AB"),
              topo.advertised_timesync_sources.end())
        << "learned timesync sources should be exported in topology";
}

TEST(RoutingDiscoveryReliableTracking, QueuedPackedDiscoveryFromSameSenderIsIgnoredAndLocalEndpointDoesNotFlood) {
    ensure_common_test_schema();
    PacketLog seen_remote;
    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(DataEndpoint::named("RADIO"), ok_packet)}),
        zero_clock());
    const RouterSideId side_remote = router->add_side_packet("REMOTE", seen_remote.handler());

    const auto discovery_bytes =
        wire_format::pack_packet(announce(config::DEVICE_IDENTIFIER, 0, {DataEndpoint::named("RADIO")}));
    ASSERT_TRUE(router->rx_packed_queue_from_side(discovery_bytes, side_remote).is_ok());
    ASSERT_TRUE(router->process_rx_queue().is_ok());

    const auto topo = router->export_topology();
    EXPECT_TRUE(topo.routes.empty());
    EXPECT_EQ(topo.advertised_endpoints, std::vector<DataEndpoint>{DataEndpoint::named("RADIO")});

    ASSERT_TRUE(
        router->tx(f32_packet(DataType::named("GPS_DATA"), 4.0f, 5.0f, 6.0f, DataEndpoint::named("RADIO"), 12))
            .is_ok());

    EXPECT_TRUE(seen_remote.snapshot().empty());
}

}  // namespace sedsnet::routing_test
