// Port of upstream tests/memory_pressure/control_reclaim.rs: status ingress
// reclaiming bulk work while preserving control traffic.
#include <algorithm>

#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

std::atomic<size_t> CONTROL_HEADROOM_CALLS{0};

bool headroom_after_two_bulk_evictions(size_t, size_t) {
    return CONTROL_HEADROOM_CALLS.fetch_add(1, memory_order_relaxed) >= 2;
}

/// `Arc<Mutex<Vec<DataType>>>`.
struct SeenTypes {
    std::mutex lock;
    std::vector<DataType> types;
    void push(DataType ty) {
        const std::lock_guard<std::mutex> guard(lock);
        types.push_back(ty);
    }
    std::vector<DataType> snapshot() {
        const std::lock_guard<std::mutex> guard(lock);
        return types;
    }
    void clear() {
        const std::lock_guard<std::mutex> guard(lock);
        types.clear();
    }
};

std::string bool_name(bool b) { return b ? "true" : "false"; }

void router_status_reclaim(bool compact) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("CONTROL_RECLAIM_LOCAL_" + bool_name(compact));
    auto make_type = [&](const std::string& name, uint8_t priority) {
        return data_type(name, static_data(1, MessageDataType::Float32), std::span(&ep, 1), ReliableMode::None,
                         priority);
    };
    const DataType bulk = make_type("CONTROL_RECLAIM_BULK_" + bool_name(compact), 0);
    const DataType status = make_type("CONTROL_RECLAIM_STATUS_" + bool_name(compact), 200);
    const DataType protected_ty = make_type("CONTROL_RECLAIM_PROTECTED_" + bool_name(compact), 201);
    auto seen = std::make_shared<SeenTypes>();
    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(ep,
                                                                [seen](const Packet& packet) -> Result<void> {
                                                                    seen->push(packet.data_type());
                                                                    return Ok();
                                                                })}),
        zero_clock());
    const RouterSideOptions opts =
        compact ? RouterSideOptions{}.with_small_packet_transport(128).with_point_to_point() : RouterSideOptions{};
    const auto side = router->add_side_packed_with_options("can", ok_side, opts);
    const float four[] = {4.0f};
    const Packet packet = unwrap(Packet::from_f32_slice(status, four, std::span(&ep, 1), 4));
    std::vector<uint8_t> bytes;
    if (compact) {
        auto [full, compact_frame] = compact_status_frames(packet);
        unwrap(router->rx_packed_from_side(full, side));
        seen->clear();
        bytes = std::move(compact_frame);
    } else {
        const auto packed = wire_format::pack_packet(packet);
        bytes.assign(view(packed).begin(), view(packed).end());
    }
    for (auto [ty, time] : {std::pair{bulk, 1}, std::pair{bulk, 2}, std::pair{protected_ty, 3}}) {
        const float v[] = {static_cast<float>(time)};
        unwrap(router->tx_queue(unwrap(Packet::from_f32_slice(ty, v, std::span(&ep, 1), static_cast<uint64_t>(time)))));
    }
    CONTROL_HEADROOM_CALLS.store(0, memory_order_relaxed);
    memory_admission::set_probe(headroom_after_two_bulk_evictions);
    unwrap(router->rx_packed_from_side(bytes, side));
    memory_admission::set_probe(nullptr);
    unwrap(router->drain_queues_with_timeout(0));
    EXPECT_EQ(seen->snapshot(), (std::vector<DataType>{status, protected_ty}));
    // A CRC-corrupt high-priority frame must not evict anything.
    seen->clear();
    const float five[] = {5.0f};
    unwrap(router->tx_queue(unwrap(Packet::from_f32_slice(bulk, five, std::span(&ep, 1), 5))));
    std::vector<uint8_t> invalid = bytes;
    invalid.back() ^= 1;
    ALLOW.store(false, memory_order_relaxed);
    memory_admission::set_probe(probe);
    EXPECT_TRUE(router->rx_packed_from_side(invalid, side).is_err());
    memory_admission::set_probe(nullptr);
    unwrap(router->drain_queues_with_timeout(0));
    EXPECT_EQ(seen->snapshot(), (std::vector<DataType>{bulk}));
}

TEST(MemoryPressureControlReclaim, RouterStatusIngressReclaimsBulkButPreservesControl) {
    for (bool compact : {false, true}) {
        SCOPED_TRACE(testing::Message() << "compact " << compact);
        router_status_reclaim(compact);
    }
}

void relay_status_reclaim(bool compact) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("RELAY_CONTROL_RECLAIM_SINK_" + bool_name(compact));
    auto make_type = [&](const std::string& name, uint8_t priority) {
        return data_type(name, static_data(1, MessageDataType::Float32), std::span(&ep, 1), ReliableMode::None,
                         priority);
    };
    const DataType bulk = make_type("RELAY_CONTROL_RECLAIM_BULK_" + bool_name(compact), 0);
    const DataType status = make_type("RELAY_CONTROL_RECLAIM_STATUS_" + bool_name(compact), 200);
    const DataType protected_ty = make_type("RELAY_CONTROL_RECLAIM_PROTECTED_" + bool_name(compact), 201);
    auto seen = std::make_shared<SeenTypes>();
    Relay relay(zero_clock());
    const RelaySideOptions opts =
        compact ? RelaySideOptions{}.with_small_packet_transport(128).with_point_to_point() : RelaySideOptions{};
    const auto ingress = relay.add_side_packed_with_options("can", ok_side, opts);
    const auto egress = relay.add_side_packed(
        "uart", [seen, bulk, status, protected_ty](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(Packet packet, wire_format::unpack_packet(bytes));
            const DataType ty = packet.data_type();
            if (ty == bulk || ty == status || ty == protected_ty) seen->push(ty);
            return Ok();
        });
    unwrap(relay.rx_from_side(
        egress, unwrap(discovery::build_discovery_topology("GS", 0, std::vector{board_node("GS", {ep})}))));
    unwrap(relay.drain_queues_with_timeout(0));
    const float four[] = {4.0f};
    const Packet packet = unwrap(Packet::from_f32_slice(status, four, std::span(&ep, 1), 4));
    std::vector<uint8_t> bytes;
    if (compact) {
        auto [full, compact_frame] = compact_status_frames(packet);
        unwrap(relay.rx_packed_from_side(ingress, full));
        unwrap(relay.drain_queues_with_timeout(0));
        seen->clear();
        bytes = std::move(compact_frame);
    } else {
        const auto packed = wire_format::pack_packet(packet);
        bytes.assign(view(packed).begin(), view(packed).end());
    }
    for (auto [ty, time] : {std::pair{bulk, 1}, std::pair{bulk, 2}, std::pair{protected_ty, 3}}) {
        const float v[] = {static_cast<float>(time)};
        unwrap(relay.rx_from_side(ingress,
                                  unwrap(Packet::from_f32_slice(ty, v, std::span(&ep, 1), static_cast<uint64_t>(time)))));
    }
    CONTROL_HEADROOM_CALLS.store(0, memory_order_relaxed);
    memory_admission::set_probe(headroom_after_two_bulk_evictions);
    unwrap(relay.rx_packed_from_side(ingress, bytes));
    memory_admission::set_probe(nullptr);
    unwrap(relay.drain_queues_with_timeout(0));
    {
        const auto got = seen->snapshot();
        EXPECT_EQ(got.size(), 2u);
        auto has = [&](DataType ty) { return std::find(got.begin(), got.end(), ty) != got.end(); };
        EXPECT_TRUE(has(status) && has(protected_ty) && !has(bulk));
    }
    seen->clear();
    const float five[] = {5.0f};
    unwrap(relay.rx_from_side(ingress, unwrap(Packet::from_f32_slice(bulk, five, std::span(&ep, 1), 5))));
    std::vector<uint8_t> invalid = bytes;
    invalid.back() ^= 1;
    ALLOW.store(false, memory_order_relaxed);
    memory_admission::set_probe(probe);
    EXPECT_TRUE(relay.rx_packed_from_side(ingress, invalid).is_err());
    memory_admission::set_probe(nullptr);
    unwrap(relay.drain_queues_with_timeout(0));
    EXPECT_EQ(seen->snapshot(), (std::vector<DataType>{bulk})) << "corrupt compact control reclaimed unrelated traffic";
}

TEST(MemoryPressureControlReclaim, RelayStatusIngressReclaimsBulkButPreservesControl) {
    for (bool compact : {false, true}) {
        SCOPED_TRACE(testing::Message() << "compact " << compact);
        relay_status_reclaim(compact);
    }
}

bool subscription_headroom(size_t additional, size_t largest) { return additional <= 5000 && largest <= 2048; }

TEST(MemoryPressureControlReclaim, ManagedSubscriptionRequestAvoidsFullSchemaScratch) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("SUBSCRIPTION_HEADROOM_SINK");
    const DataType ty = data_type("SUBSCRIPTION_HEADROOM_VALUE", static_data(1, MessageDataType::Float32),
                                  std::span(&ep, 1), ReliableMode::None, 0);
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("GB"), zero_clock());
    const auto side = router->add_side_packed("uart", ok_side);
    memory_admission::set_probe(subscription_headroom);
    for (uint64_t time = 1; time <= 3; ++time) {
        const Packet packet = unwrap(discovery::build_managed_variable_request("GS", time, ty));
        const auto bytes = wire_format::pack_packet(packet);
        unwrap(router->rx_packed_from_side(view(bytes), side));
    }
    const auto routes = router->export_topology().routes;
    EXPECT_TRUE(std::any_of(routes.begin(), routes.end(), [&](const discovery::TopologySideRoute& route) {
        return route.side_id == side &&
               std::find(route.reachable_network_variables.begin(), route.reachable_network_variables.end(), ty) !=
                   route.reachable_network_variables.end();
    }));
}

TEST(MemoryPressureControlReclaim, RelayForwardsSubscriptionRequestWithoutSchemaScratch) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("RELAY_SUBSCRIPTION_HEADROOM_SINK");
    const DataType ty = data_type("RELAY_SUBSCRIPTION_HEADROOM_VALUE", static_data(1, MessageDataType::Float32),
                                  std::span(&ep, 1), ReliableMode::None, 0);
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    Relay relay(zero_clock());
    const auto side = relay.add_side_packed("upstream", ok_side);
    relay.add_side_packed("downstream", [sent](std::span<const uint8_t> bytes) -> Result<void> {
        SEDS_TRY_ASSIGN(wire_format::TelemetryEnvelope env, wire_format::peek_envelope(bytes));
        if (env.ty == DataType::MANAGED_VARIABLE_REQUEST) sent->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    memory_admission::set_probe(subscription_headroom);
    const Packet packet = unwrap(discovery::build_managed_variable_request("GS", 1, ty));
    unwrap(relay.rx_packed_from_side(side, view(wire_format::pack_packet(packet))));
    unwrap(relay.drain_queues_with_timeout(0));
    EXPECT_EQ(sent->load(memory_order_relaxed), 1u);
}

TEST(MemoryPressureControlReclaim, TopologySummaryDoesNotCopyRepeatedSourcesOrEndpoints) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("SUMMARY_UNIQUE_SINK");
    const discovery::TopologyBoardNode board{"BOARD", {ep, DataEndpoint::DISCOVERY}, {"UTC"}, {}};
    const std::vector<discovery::TopologyBoardNode> boards(1000, board);
    ALLOCATION_COUNT = 0;
    auto [endpoints, sources] = discovery::summarize_topology_boards(boards);
    const size_t count = take(ALLOCATION_COUNT);
    EXPECT_LE(count, 6u) << "summary duplicated repeated fields: " << count;
    EXPECT_EQ(endpoints, (std::vector<DataEndpoint>{ep}));
    EXPECT_EQ(sources, (std::vector<std::string>{"UTC"}));
}

TEST(MemoryPressureControlReclaim, TopologyUpdatesMoveNewNodesAndDoNotCloneRetainedGraphs) {
    MEMORY_PRESSURE_LOCK();
    auto board = [](const char* name, uint32_t ep) {
        return discovery::TopologyBoardNode{name, {DataEndpoint(ep)}, {"UTC"}, {"GS"}};
    };
    std::vector<discovery::TopologyBoardNode> retained = {board("AB", 5), board("VB", 6)};
    // Prepare input outside the measured region: decoding already owns it.
    std::vector<discovery::DiscoveryTopologyUpdate> updates;
    for (int i = 0; i < 1000; ++i) updates.push_back(discovery::DiscoveryTopologyUpdate{i % 2 == 0, retained, {}});
    ALLOCATION_COUNT = 0;
    for (auto& update : updates) EXPECT_FALSE(discovery::apply_topology_update(retained, std::move(update)));
    size_t count = take(ALLOCATION_COUNT);
    EXPECT_EQ(count, 0u) << "unchanged update copied the retained graph";
    discovery::DiscoveryTopologyUpdate update{true, {board("VB", 7), board("FC", 8)}, {"AB", "VB"}};
    retained.reserve(retained.size() + 1);
    ALLOCATION_COUNT = 0;
    EXPECT_TRUE(discovery::apply_topology_update(retained, std::move(update)));
    count = take(ALLOCATION_COUNT);
    EXPECT_EQ(count, 0u) << "decoded replacement buffers were copied";
    std::vector<std::string> names;
    for (const auto& n : retained) names.push_back(n.sender_id);
    EXPECT_EQ(names, (std::vector<std::string>{"FC", "VB"}));
    EXPECT_EQ(retained[1].reachable_endpoints, (std::vector<DataEndpoint>{DataEndpoint(7)}));
    // Removing and replacing the same node with identical content is unchanged.
    const auto same = retained[1];
    EXPECT_FALSE(discovery::apply_topology_update(retained, discovery::DiscoveryTopologyUpdate{true, {same}, {"VB"}}));
    EXPECT_TRUE(discovery::apply_topology_update(retained, discovery::DiscoveryTopologyUpdate{false, {}, {}}));
    EXPECT_TRUE(retained.empty());
}

}  // namespace
}  // namespace memory_pressure
#endif
