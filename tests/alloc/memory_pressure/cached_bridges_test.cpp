// Port of upstream tests/memory_pressure/cached_bridges.rs: cached-transit
// bridges and relays forwarding without general scratch.
#include <chrono>
#include <cstdio>

#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

using router::NetworkVariablePermissions;

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

TEST(MemoryPressureCachedBridges, CachedBridgeForwardsInSmallFragmentsWithoutAdmittingColdWork) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("CACHED_FRAGMENT_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty =
        data_type("CACHED_FRAGMENT_DATA", static_data(1, MessageDataType::Float32), eps, ReliableMode::None, 0);
    const DataType cold_ty =
        data_type("COLD_FRAGMENT_DATA", static_data(1, MessageDataType::Float32), eps, ReliableMode::None, 0);
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(64).with_point_to_point();
    opts.max_side_transport_templates = 1;
    const auto ingress = router->add_side_packed_with_options("can", ok_side, opts);
    const auto egress = router->add_side_packed_with_options(
        "uart",
        [sent](std::span<const uint8_t>) -> Result<void> {
            sent->fetch_add(1, memory_order_relaxed);
            return Ok();
        },
        opts);
    unwrap(router->rx_from_side(
        unwrap(discovery::build_discovery_topology("GS", 0, std::vector{board_node("GS", {ep})})), egress));
    unwrap(router->drain_queues_with_timeout(0));
    auto packet = [&](uint64_t timestamp) {
        return unwrap(Packet::make(ty, eps, "CACHED_SOURCE", timestamp, f32_bytes(static_cast<float>(timestamp))));
    };
    const auto warm = wire_format::pack_packet(packet(0));
    unwrap(router->rx_packed_from_side(view(warm), ingress));
    const Packet announce = unwrap(discovery::build_discovery_announce(packet(0).sender(), 0, {}));
    unwrap(router->rx_from_side(announce, ingress));
    unwrap(router->drain_queues_with_timeout(0));
    // A different warm type evicts the one-entry optional TX dictionary.
    // Only cached bounded work is admitted below; it must forward canonical
    // bytes rather than allocate a replacement compression template.
    const DataType churn_ty =
        data_type("CACHED_FRAGMENT_CHURN", static_data(1, MessageDataType::Float32), eps, ReliableMode::None, 0);
    const float zero[] = {0.0f};
    const Packet churn = unwrap(Packet::from_f32_slice(churn_ty, zero, eps, 0));
    unwrap(router->rx_packed_from_side(view(wire_format::pack_packet(churn)), ingress));
    const size_t before = sent->load(memory_order_relaxed);
    CACHED_ACCEPTS.store(0, memory_order_relaxed);
    memory_admission::set_probe_v2(fragmented_cached_probe);
    for (uint64_t timestamp = 1; timestamp <= 32; ++timestamp) {
        unwrap(router->rx_packed_queue_from_side(view(wire_format::pack_packet(packet(timestamp))), ingress));
        unwrap(router->drain_queues_with_timeout(0));
    }
    EXPECT_EQ(sent->load(memory_order_relaxed) - before, 32u);
    EXPECT_GE(CACHED_ACCEPTS.load(memory_order_relaxed), 64u);  // Handoff and dispatch both verify the cache.
    const float one[] = {1.0f};
    const Packet cold = unwrap(Packet::from_f32_slice(cold_ty, one, eps, 99));
    EXPECT_TRUE(is_memory_pressure(router->rx_packed_queue_from_side(view(wire_format::pack_packet(cold)), ingress)));
    const Packet discovery = unwrap(discovery::build_discovery_announce("UNKNOWN_PEER", 99, {}));
    EXPECT_TRUE(
        is_memory_pressure(router->rx_packed_queue_from_side(view(wire_format::pack_packet(discovery)), ingress)));
    const Packet unknown = unwrap(Packet::make(ty, eps, "UNDISCOVERED_SOURCE", 99, f32_bytes(0.0f)));
    EXPECT_TRUE(
        is_memory_pressure(router->rx_packed_queue_from_side(view(wire_format::pack_packet(unknown)), ingress)));
    // A queue-time classification is not permission to decode later metadata.
    unwrap(router->rx_packed_queue_from_side(view(wire_format::pack_packet(packet(100))), ingress));
    unwrap(router->enable_network_variable(ty, NetworkVariablePermissions{true, true}));
    EXPECT_TRUE(is_memory_pressure(router->drain_queues_with_timeout(0)));
    EXPECT_EQ(sent->load(memory_order_relaxed) - before, 32u);
    // The legacy setter disables the extended probe; no hint changes old callers.
    memory_admission::set_probe(nullptr);
    unwrap(router->drain_queues_with_timeout(0));
}

TEST(MemoryPressureCachedBridges, StandaloneRelayUsesCachedScratchAndRechecksExpiredRoutes) {
    for (size_t endpoint_count : {1, 3}) {
        for (bool inline_contract : {false, true}) {
            SCOPED_TRACE(testing::Message() << endpoint_count << " endpoints, inline " << inline_contract);
            cached_relay_endpoint_count(endpoint_count, inline_contract, false);
        }
    }
}

TEST(MemoryPressureCachedBridges, RepeatedTopologyMergeReusesRetainedNodesWithoutScratchAllocations) {
    MEMORY_PRESSURE_LOCK();
    auto board = [](const char* name, std::vector<DataEndpoint> endpoints) {
        return discovery::TopologyBoardNode{name, std::move(endpoints), {"UTC"}, {"GS"}};
    };
    std::vector<discovery::TopologyBoardNode> retained = {board("AB", {DataEndpoint(5)}),
                                                          board("VB", {DataEndpoint(6)})};
    const auto refresh = retained;
    ALLOCATION_COUNT = 0;
    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) discovery::merge_topology_boards(retained, refresh);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    const size_t count = take(ALLOCATION_COUNT);
    std::printf("unchanged topology: %zu allocations; host nanoseconds per merge: %lld\n", count,
                static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 1000));
    EXPECT_EQ(count, 0u) << "unchanged topology cloned retained nodes or duplicate strings";
    EXPECT_EQ(retained, refresh);
    // Keep last-wins destination semantics, union source duplicates, and
    // normalize ordering/self connections without losing any new reachability.
    retained.insert(retained.begin(), board("AB", {DataEndpoint(9)}));
    std::vector<discovery::TopologyBoardNode> updates = {board("AB", {DataEndpoint(7)}),
                                                         board("AB", {DataEndpoint(8)}), board("FC", {})};
    updates[0].connections.push_back("AB");
    discovery::merge_topology_boards(retained, updates);
    std::vector<std::string> names;
    for (const auto& n : retained) names.push_back(n.sender_id);
    EXPECT_EQ(names, (std::vector<std::string>{"AB", "FC", "VB"}));
    EXPECT_EQ(retained[0].reachable_endpoints, (std::vector<DataEndpoint>{DataEndpoint(5), DataEndpoint(7), DataEndpoint(8)}));
    EXPECT_EQ(retained[0].connections, (std::vector<std::string>{"GS"}));
    EXPECT_EQ(retained[0].reachable_timesync_sources, (std::vector<std::string>{"UTC"}));
}

void cached_multi_endpoint_bridge(size_t endpoint_count, bool inline_contract) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const std::string suffix = std::to_string(endpoint_count) + "_" + (inline_contract ? "true" : "false");
    const DataEndpoint ep = endpoint("CACHED_MULTI_FRAGMENT_SINK_" + suffix);
    const DataEndpoint ep2 = endpoint("CACHED_MULTI_SD_CARD_" + suffix);
    const DataEndpoint ep3 = endpoint("CACHED_MULTI_HEARTBEAT_" + suffix);
    const DataEndpoint all[] = {ep, ep2, ep3};
    const std::span<const DataEndpoint> endpoints(all, endpoint_count);
    const DataType ty = data_type("CACHED_MULTI_FRAGMENT_DATA_" + suffix, static_data(1, MessageDataType::Float32),
                                  endpoints, ReliableMode::None, 0);
    const DataType cold_ty = data_type("COLD_MULTI_FRAGMENT_DATA_" + suffix,
                                       static_data(1, MessageDataType::Float32), endpoints, ReliableMode::None, 0);
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(64).with_point_to_point();
    const auto ingress = router->add_side_packed_with_options("can", ok_side, opts);
    const auto egress = router->add_side_packed_with_options(
        "uart",
        [sent](std::span<const uint8_t>) -> Result<void> {
            sent->fetch_add(1, memory_order_relaxed);
            return Ok();
        },
        opts);
    unwrap(router->rx_from_side(
        unwrap(discovery::build_discovery_topology("GS", 0, std::vector{board_node("GS", {ep})})), egress));
    unwrap(router->drain_queues_with_timeout(0));
    auto packet = [&](uint64_t timestamp) {
        const float v[] = {static_cast<float>(timestamp)};
        return unwrap(Packet::from_f32_slice(ty, v, endpoints, timestamp));
    };
    auto wire = [&](uint64_t timestamp) {
        return cached_inline_test_wire(packet(timestamp),
                                       inline_contract ? std::optional(std::pair<uint8_t, uint8_t>(1, 1)) : std::nullopt);
    };
    const auto warm = wire(0);
    unwrap(router->rx_packed_from_side(warm, ingress));
    EXPECT_EQ((wire(0)[0] & 4) != 0, inline_contract);
    const auto mismatched = cached_inline_test_wire(packet(90), std::pair<uint8_t, uint8_t>(2, 4));
    const size_t before = sent->load(memory_order_relaxed);
    CACHED_ACCEPTS.store(0, memory_order_relaxed);
    memory_admission::set_probe_v2(fragmented_cached_probe);
    for (uint64_t timestamp = 1; timestamp <= 32; ++timestamp) {
        unwrap(router->rx_packed_queue_from_side(wire(timestamp), ingress));
        unwrap(router->drain_queues_with_timeout(0));
    }
    EXPECT_EQ(sent->load(memory_order_relaxed) - before, 32u);
    EXPECT_TRUE(is_memory_pressure(router->rx_packed_queue_from_side(mismatched, ingress)));
    EXPECT_GE(CACHED_ACCEPTS.load(memory_order_relaxed), 64u);  // Handoff and dispatch both verify the cache.
    const float one[] = {1.0f};
    const Packet cold = unwrap(Packet::from_f32_slice(cold_ty, one, endpoints, 99));
    EXPECT_TRUE(is_memory_pressure(router->rx_packed_queue_from_side(view(wire_format::pack_packet(cold)), ingress)));
    const Packet discovery = unwrap(discovery::build_discovery_announce("UNKNOWN_PEER", 99, {}));
    EXPECT_TRUE(
        is_memory_pressure(router->rx_packed_queue_from_side(view(wire_format::pack_packet(discovery)), ingress)));
    const Packet unknown = unwrap(Packet::make(ty, std::span(&ep, 1), "UNDISCOVERED_SOURCE", 99, f32_bytes(0.0f)));
    EXPECT_TRUE(
        is_memory_pressure(router->rx_packed_queue_from_side(view(wire_format::pack_packet(unknown)), ingress)));
    // A queue-time classification is not permission to decode later metadata.
    unwrap(router->rx_packed_queue_from_side(wire(100), ingress));
    unwrap(router->enable_network_variable(ty, NetworkVariablePermissions{true, true}));
    EXPECT_TRUE(is_memory_pressure(router->drain_queues_with_timeout(0)));
    EXPECT_EQ(sent->load(memory_order_relaxed) - before, 32u);
    // The legacy setter disables the extended probe; no hint changes old callers.
    memory_admission::set_probe(nullptr);
    unwrap(router->drain_queues_with_timeout(0));
}

TEST(MemoryPressureCachedBridges, CachedTwoAndThreeEndpointBridgesForwardWithoutGeneralScratch) {
    for (size_t endpoint_count : {2, 3}) {
        for (bool inline_contract : {false, true}) {
            SCOPED_TRACE(testing::Message() << endpoint_count << " endpoints, inline " << inline_contract);
            cached_multi_endpoint_bridge(endpoint_count, inline_contract);
        }
    }
}

}  // namespace
}  // namespace memory_pressure
#endif
