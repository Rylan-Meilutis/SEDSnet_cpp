// Port of upstream tests/memory_pressure/reserved_control.rs: reserved
// admission for bounded reliable control and topology refresh.
#include <algorithm>
#include <cstdio>

#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

std::atomic<size_t> SMALL_CONTROL_ACCEPTS{0};

bool only_small_control(size_t additional, size_t largest, uint32_t work) {
    const bool allowed = work == memory_admission::WORK_SMALL_PROTECTED && additional >= 2048 &&
                         additional <= 2432 && largest <= 160;
    if (allowed) SMALL_CONTROL_ACCEPTS.fetch_add(1, memory_order_relaxed);
    return allowed;
}

void rewrite_crc(std::vector<uint8_t>& frame) {
    const size_t n = frame.size();
    const uint32_t crc = crc32::crc32_software(std::span<const uint8_t>(frame.data(), n - 4));
    for (size_t i = 0; i < 4; ++i) frame[n - 4 + i] = static_cast<uint8_t>(crc >> (8 * i));
}

TEST(MemoryPressureReservedControl, BoundedReliableControlUsesReservedAdmissionInRouterAndRelay) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("SMALL_CONTROL_SINK");
    auto make = [&](const char* name, size_t size, uint8_t priority, ReliableMode reliability) {
        return data_type(name, static_data(size, MessageDataType::UInt8), std::span(&ep, 1), reliability, priority);
    };
    const DataType control = make("SMALL_CONTROL_VALID", 2, 200, ReliableMode::Ordered);
    const DataType bulk = make("SMALL_CONTROL_BULK", 2, 199, ReliableMode::Ordered);
    const DataType large = make("SMALL_CONTROL_LARGE", 256, 255, ReliableMode::Ordered);
    const DataType unreliable = make("SMALL_CONTROL_UNRELIABLE", 2, 255, ReliableMode::None);
    auto wire = [&](DataType ty, size_t size) {
        return wire_format::pack_packet(unwrap(Packet::make(ty, std::span(&ep, 1), "CONTROL_SOURCE", 1, filled(1, size))))
            .to_vec();
    };
    const std::vector<uint8_t> good = wire(control, 2);
    std::vector<uint8_t> bad_crc = good;
    bad_crc.back() ^= 1;
    std::vector<uint8_t> compressed = good;
    compressed[0] |= 1;
    rewrite_crc(compressed);
    std::vector<uint8_t> encrypted = good;
    encrypted[0] |= 0x10;
    rewrite_crc(encrypted);
    const std::vector<std::vector<uint8_t>> rejected = {
        wire(bulk, 2), wire(large, 256), wire(unreliable, 2), bad_crc, compressed, encrypted,
    };
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const auto side = router->add_side_packed("control-in", ok_side);
    Relay relay(zero_clock());
    const auto relay_side = relay.add_side_packed("control-in", ok_side);
    SMALL_CONTROL_ACCEPTS.store(0, memory_order_relaxed);
    memory_admission::set_probe_v2(only_small_control);
    unwrap(router->rx_packed_queue_from_side(good, side));
    unwrap(relay.rx_packed_from_side(relay_side, good));
    EXPECT_EQ(SMALL_CONTROL_ACCEPTS.load(memory_order_relaxed), 2u);
    for (const auto& frame : rejected) {
        EXPECT_TRUE(router->rx_packed_queue_from_side(frame, side).is_err());
        EXPECT_TRUE(relay.rx_packed_from_side(relay_side, frame).is_err());
    }
    EXPECT_EQ(SMALL_CONTROL_ACCEPTS.load(memory_order_relaxed), 2u);
    // A legacy callback still gets the original conservative estimate.
    memory_admission::set_probe(probe);
    ALLOW.store(false, memory_order_relaxed);
    EXPECT_TRUE(router->rx_packed_queue_from_side(good, side).is_err());
}

TEST(MemoryPressureReservedControl, TopologyEncodingDoesNotCloneNormalizedGraphStrings) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("TOPOLOGY_CODEC_ALLOC_DEST");
    (void)unwrap(discovery::build_discovery_topology("WARMUP", 0, {}));
    for (int count : {4, 32, 128}) {
        std::vector<discovery::TopologyBoardNode> graph;
        for (int index = 0; index < count; ++index) {
            char name[16];
            std::snprintf(name, sizeof name, "BOARD_%03d", index);
            graph.push_back(discovery::TopologyBoardNode{name, {ep}, {"GPS_A", "GPS_B"}, {"EDGE_A", "EDGE_B"}});
        }
        discovery::normalize_topology_boards(graph);
        const auto original = graph;
        const std::vector<std::string> removed = {"REMOVED_B", "REMOVED_A"};
        for (bool delta : {false, true}) {
            ALLOCATION_COUNT = 0;
            auto built = delta ? discovery::build_discovery_topology_delta("GB", 1, graph, removed)
                               : discovery::build_discovery_topology("GB", 1, graph);
            const size_t allocations = take(ALLOCATION_COUNT);
            const Packet packet = unwrap(std::move(built));
            std::printf("topology nodes=%d delta=%s allocations=%zu\n", count, delta ? "true" : "false", allocations);
            EXPECT_LE(allocations, 8u) << "graph codec allocated " << allocations << " times: nodes=" << count
                                       << ", delta=" << delta;
            const auto decoded = unwrap(discovery::decode_discovery_topology_update(packet));
            EXPECT_EQ(decoded.boards, original);
            EXPECT_EQ(decoded.incremental, delta);
            const std::vector<std::string> expected_removed =
                delta ? std::vector<std::string>{"REMOVED_A", "REMOVED_B"} : std::vector<std::string>{};
            EXPECT_EQ(decoded.removed, expected_removed);
            EXPECT_EQ(graph, original) << "encoding mutated its borrowed graph";
        }
        // Noncanonical public inputs keep the existing normalization behavior.
        const Packet canonical = unwrap(discovery::build_discovery_topology("GB", 1, graph));
        std::reverse(graph.begin(), graph.end());
        for (auto& board : graph) {
            std::reverse(board.connections.begin(), board.connections.end());
            board.connections.push_back(board.sender_id);
            board.connections.push_back("EDGE_A");
            std::reverse(board.reachable_timesync_sources.begin(), board.reachable_timesync_sources.end());
            board.reachable_timesync_sources.push_back("GPS_A");
            board.reachable_endpoints.push_back(ep);
        }
        graph.push_back(graph[0]);
        const Packet normalized = unwrap(discovery::build_discovery_topology("GB", 1, graph));
        EXPECT_TRUE(std::ranges::equal(normalized.payload(), canonical.payload()));
    }
}

TEST(MemoryPressureReservedControl, MemoryCountersAreAllocationFreeEvenWhenAdmissionRefusesWork) {
    MEMORY_PRESSURE_LOCK();
    auto router = Router::make(RouterConfig::make({}));
    router->add_side_packed("memory-profile", ok_side);
    Reset reset;
    ALLOW.store(false, memory_order_relaxed);
    memory_admission::set_probe(probe);
    ALLOCATION_COUNT = 0;
    const auto counters = router->memory_counters();
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(counters[0], 1u);
    EXPECT_GT(counters[1], 0u);
    EXPECT_EQ(counters[3], 0u);
    EXPECT_EQ(counters[4], 0u);
    EXPECT_GT(counters[5], 0u);
    EXPECT_EQ(counters[13], 0u);
}

TEST(MemoryPressureReservedControl, SparseRouterAndRelaySideMetadataAvoidsLargeBtreeLeafAllocations) {
    MEMORY_PRESSURE_LOCK();
    // Exclude registry and queue initialization from side-table measurement.
    (void)config::schema_fingerprint();
    auto router = Router::make(RouterConfig::make({}));
    MAX_ALLOCATION = 0;
    router->add_side_packed("can", ok_side);
    router->add_side_packed("uart", ok_side);
    const size_t largest_router = take(MAX_ALLOCATION);
    EXPECT_LE(largest_router, 1024u) << "router side metadata requested " << largest_router << " bytes";
    Relay relay(zero_clock());
    MAX_ALLOCATION = 0;
    relay.add_side_packed("can", ok_side);
    relay.add_side_packed("uart", ok_side);
    const size_t largest_relay = take(MAX_ALLOCATION);
    EXPECT_LE(largest_relay, 1024u) << "relay side metadata requested " << largest_relay << " bytes";
}

TEST(MemoryPressureReservedControl, SparseManagedCacheAvoidsLargeLeafAndReusesEntryOnUpdates) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("SPARSE_CACHE_EP");
    const DataType ty = data_type("SPARSE_CACHE_VALUE", static_data(1, MessageDataType::UInt8), std::span(&ep, 1),
                                  ReliableMode::None, 16);
    auto router = Router::make(RouterConfig::make({}));
    unwrap(router->enable_network_variable(ty, router::NetworkVariablePermissions{true, true}));
    const Packet first = unwrap(Packet::make(ty, std::span(&ep, 1), "GS", 1, filled(1, 1)));
    const Packet changed = unwrap(Packet::make(ty, std::span(&ep, 1), "GS", 2, filled(2, 1)));
    MAX_ALLOCATION = 0;
    unwrap(router->seed_managed_variable(first));
    const size_t largest = take(MAX_ALLOCATION);
    EXPECT_LE(largest, 512u) << "sparse managed cache requested " << largest << " bytes";
    ALLOCATION_COUNT = 0;
    unwrap(router->seed_managed_variable(changed));
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u) << "a managed-value update must reuse its entry";
    const auto cached = router->cached_managed_variable(ty);
    ASSERT_TRUE(cached.has_value());
    EXPECT_TRUE(std::ranges::equal(cached->payload(), std::vector<uint8_t>{2}));
}

bool tiny(size_t additional, size_t largest) { return additional <= 1024 && largest <= 128; }

bool announced_fresh(const discovery::TopologySnapshot& topology, const char* sender) {
    for (const auto& route : topology.routes) {
        for (const auto& peer : route.announcers) {
            if (peer.sender_id == sender && peer.age_ms == 0) return true;
        }
    }
    return false;
}

TEST(MemoryPressureReservedControl, DuplicateTopologyRefreshFitsSmallHeadroomOnRouterAndRelay) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    std::vector<discovery::TopologyBoardNode> boards;
    for (uint32_t n = 0; n < 32; ++n) {
        char name[16];
        std::snprintf(name, sizeof name, "NOOP_PEER_%02u", n);
        boards.push_back(discovery::TopologyBoardNode{name, {DataEndpoint(800 + n)}, {"UTC"}, {"GS"}});
    }
    const Packet full = unwrap(discovery::build_discovery_topology("NOOP_PEER_00", 1, boards));
    const std::vector<std::string> gone = {"ALREADY_GONE"};
    const Packet delta = unwrap(discovery::build_discovery_topology_delta(
        "NOOP_PEER_00", 2, std::span(boards).subspan(3, 2), gone));
    auto changed_boards = boards;
    changed_boards[0].reachable_endpoints.push_back(DataEndpoint(900));
    const Packet changed = unwrap(discovery::build_discovery_topology("NOOP_PEER_00", 3, changed_boards));
    auto clock = std::make_shared<std::atomic<uint64_t>>(1);
    auto router = Router::new_with_clock(RouterConfig{}, atomic_clock(clock));
    const auto side = router->add_side_packed("noop", ok_side);
    Relay relay(atomic_clock(clock));
    const auto relay_side = relay.add_side_packed("noop", ok_side);
    unwrap(router->rx_from_side(full, side));
    unwrap(relay.rx_from_side(relay_side, full));
    unwrap(relay.process_rx_queue());
    router->clear_queues();
    relay.clear_queues();
    // The full retained side is several KiB; ordinary guarded graph cloning
    // cannot pass this admission limit. An exact retry must still renew life.
    memory_admission::set_probe(tiny);
    MAX_ALLOCATION = 0;
    for (uint64_t time = 2; time < 12; ++time) {
        clock->store(time * 1000, memory_order_relaxed);
        unwrap(router->rx_from_side(full, side));
        unwrap(router->rx_from_side(delta, side));
        unwrap(relay.rx_from_side(relay_side, full));
        unwrap(relay.rx_from_side(relay_side, delta));
        unwrap(relay.process_rx_queue());
    }
    const size_t largest = take(MAX_ALLOCATION);
    EXPECT_LE(largest, full.payload().size() + 256) << "duplicate topology allocated a graph-sized block: " << largest;
    EXPECT_TRUE(is_memory_pressure(router->rx_from_side(changed, side)));
    unwrap(relay.rx_from_side(relay_side, changed));
    EXPECT_TRUE(is_memory_pressure(relay.process_rx_queue()));
    memory_admission::set_probe(nullptr);
    EXPECT_TRUE(announced_fresh(router->export_topology(), "NOOP_PEER_00"));
    EXPECT_TRUE(announced_fresh(relay.export_topology(), "NOOP_PEER_00"));
}

TEST(MemoryPressureReservedControl, UnchangedUnsequencedTopologyWireNeedsNoAllocationsOrQueueHeadroom) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const std::vector<discovery::TopologyBoardNode> nodes = {board_node("PX", {DataEndpoint(1200)})};
    const Packet full = unwrap(discovery::build_discovery_topology("PX", 1, nodes));
    const auto wire = wire_format::pack_packet(full);
    const auto empty_delta = wire_format::pack_packet(unwrap(discovery::build_discovery_topology_delta("PX", 2, {}, {})));
    EXPECT_EQ(view(wire)[0] & 1, 0) << "fixture must exercise uncompressed wire";
    EXPECT_EQ(view(empty_delta)[0] & 1, 0);
    auto changed_nodes = nodes;
    changed_nodes[0].reachable_endpoints.push_back(DataEndpoint(1201));
    const auto changed = wire_format::pack_packet(unwrap(discovery::build_discovery_topology("PX", 3, changed_nodes)));
    const auto sequenced = wire_format::pack_packet_with_reliable(full, wire_format::ReliableHeader{0, 7, 0});
    const auto piggyback = wire_format::pack_packet_with_reliable(
        full, wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 9});
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const auto side = router->add_side_packed("can", ok_side);
    Relay relay(zero_clock());
    const auto relay_side = relay.add_side_packed("can", ok_side);
    unwrap(router->rx_from_side(full, side));
    unwrap(relay.rx_from_side(relay_side, full));
    unwrap(relay.process_rx_queue());
    router->clear_queues();
    relay.clear_queues();
    ALLOW.store(false, memory_order_relaxed);
    memory_admission::set_probe(probe);
    ALLOCATION_COUNT = 0;
    for (int i = 0; i < 20; ++i) {
        unwrap(router->rx_packed_queue_from_side(view(wire), side));
        unwrap(router->rx_packed_queue_from_side(view(empty_delta), side));
        unwrap(relay.rx_packed_from_side(relay_side, view(wire)));
        unwrap(relay.rx_packed_from_side(relay_side, view(empty_delta)));
    }
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u) << "known unsequenced retries should borrow retained state";
    for (const auto* frame : {&changed, &sequenced, &piggyback}) {
        EXPECT_TRUE(is_memory_pressure(router->rx_packed_queue_from_side(view(*frame), side)));
        EXPECT_TRUE(is_memory_pressure(relay.rx_packed_from_side(relay_side, view(*frame))));
    }
    std::vector<uint8_t> corrupt = wire.to_vec();
    corrupt.back() ^= 1;
    EXPECT_TRUE(router->rx_packed_queue_from_side(corrupt, side).is_err());
    EXPECT_TRUE(relay.rx_packed_from_side(relay_side, corrupt).is_err());
    const auto unknown = wire_format::pack_packet(unwrap(discovery::build_discovery_topology("UNKNOWN", 4, nodes)));
    EXPECT_TRUE(is_memory_pressure(router->rx_packed_queue_from_side(view(unknown), side)));
    EXPECT_TRUE(is_memory_pressure(relay.rx_packed_from_side(relay_side, view(unknown))));
}

}  // namespace
}  // namespace memory_pressure
#endif
