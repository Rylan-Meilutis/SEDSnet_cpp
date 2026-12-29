// Port of upstream tests/memory_pressure/compact_and_snapshots.rs: compact
// cached bridges, schema snapshots and compressed transit.
#include <algorithm>

#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

using router::NetworkVariablePermissions;

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

TEST(MemoryPressureCompactAndSnapshots, CompactCachedBridgeAdmitsOnlyReconstructionBeforeCachedDispatch) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("COMPACT_CACHED_FRAGMENT_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty = data_type("COMPACT_CACHED_FRAGMENT_DATA", static_data(1, MessageDataType::Float32), eps,
                                  ReliableMode::None, 0);
    const DataType cold_ty = data_type("COMPACT_COLD_FRAGMENT_DATA", static_data(1, MessageDataType::Float32), eps,
                                       ReliableMode::None, 0);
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
    const DataType churn_ty = data_type("COMPACT_CACHED_FRAGMENT_CHURN", static_data(1, MessageDataType::Float32),
                                        eps, ReliableMode::None, 0);
    const float zero[] = {0.0f};
    const Packet churn = unwrap(Packet::from_f32_slice(churn_ty, zero, eps, 0));
    unwrap(router->rx_packed_from_side(view(wire_format::pack_packet(churn)), ingress));
    const auto full = compact_status_frames(packet(0)).first;
    unwrap(router->rx_packed_from_side(full, ingress));
    unwrap(router->drain_queues_with_timeout(0));
    std::vector<std::vector<uint8_t>> compact_frames;
    for (uint64_t ts = 1; ts <= 32; ++ts) compact_frames.push_back(compact_status_frames(packet(ts)).second);
    const size_t before = sent->load(memory_order_relaxed);
    CACHED_ACCEPTS.store(0, memory_order_relaxed);
    memory_admission::set_probe_v2(compact_cached_probe);
    for (const auto& compact : compact_frames) {
        unwrap(router->rx_packed_queue_from_side(compact, ingress));
        unwrap(router->drain_queues_with_timeout(0));
    }
    EXPECT_EQ(sent->load(memory_order_relaxed) - before, 32u);
    EXPECT_GE(CACHED_ACCEPTS.load(memory_order_relaxed), 64u);  // Queueing and dispatch verify the cache.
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

TEST(MemoryPressureCompactAndSnapshots, CompactCachedRelayAdmitsOnlyReconstructionBeforeCachedDispatch) {
    for (size_t endpoints : {1, 3}) {
        SCOPED_TRACE(testing::Message() << endpoints << " endpoints");
        cached_relay_endpoint_count(endpoints, false, true);
    }
}

// A captured gateway OOM occurred while constructing a full discovery reply.
// The old schema branch checked a fixed 8 KiB and skipped the learned graph.
std::atomic<size_t> FIRST_SNAPSHOT_SCRATCH{0};

bool reject_snapshot_scratch(size_t additional, size_t) {
    size_t expected = 0;
    FIRST_SNAPSHOT_SCRATCH.compare_exchange_strong(expected, additional);
    return false;
}

TEST(MemoryPressureCompactAndSnapshots, RouterFullSchemaSnapshotAdmitsLearnedGraphBeforeAllocating) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("GB"), zero_clock());
    router->add_side_packed("radio", ok_side);
    const auto ingress = router->add_side_packed("can", ok_side);
    unwrap(router->rx_from_side(unwrap(discovery::build_discovery_topology("PEER", 0, large_snapshot_graph())),
                                ingress));
    unwrap(router->drain_queues_with_timeout(0));
    const auto retained_routes = router->export_topology().routes;
    EXPECT_FALSE(retained_routes.empty());
    FIRST_SNAPSHOT_SCRATCH.store(0);
    memory_admission::set_probe(reject_snapshot_scratch);
    ALLOCATION_COUNT = 0;
    const auto refused = router->announce_discovery();
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_TRUE(is_memory_pressure(refused));
    EXPECT_EQ(allocations, 0u) << "refused snapshot allocated working storage";
    const size_t scratch = FIRST_SNAPSHOT_SCRATCH.load();
    EXPECT_GT(scratch, 8192u) << "full schema bypassed retained graph: " << scratch;
    memory_admission::set_probe(nullptr);
    EXPECT_EQ(router->export_topology().routes, retained_routes);
    unwrap(router->announce_discovery());
    unwrap(router->drain_queues_with_timeout(0));
}

TEST(MemoryPressureCompactAndSnapshots, RelayFullSchemaSnapshotAdmitsLearnedGraphBeforeAllocating) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    Relay relay(relay::RelayConfig{}.with_sender("GB"), zero_clock());
    relay.add_side_packed("radio", ok_side);
    const auto ingress = relay.add_side_packed("can", ok_side);
    unwrap(relay.rx_from_side(ingress, unwrap(discovery::build_discovery_topology("PEER", 0, large_snapshot_graph()))));
    unwrap(relay.drain_queues_with_timeout(0));
    const auto retained_routes = relay.export_topology().routes;
    EXPECT_FALSE(retained_routes.empty());
    FIRST_SNAPSHOT_SCRATCH.store(0);
    memory_admission::set_probe(reject_snapshot_scratch);
    ALLOCATION_COUNT = 0;
    const auto refused = relay.announce_discovery();
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_TRUE(is_memory_pressure(refused));
    EXPECT_EQ(allocations, 0u) << "refused snapshot allocated working storage";
    const size_t scratch = FIRST_SNAPSHOT_SCRATCH.load();
    EXPECT_GT(scratch, 8192u) << "full schema bypassed retained graph: " << scratch;
    memory_admission::set_probe(nullptr);
    EXPECT_EQ(relay.export_topology().routes, retained_routes);
    unwrap(relay.announce_discovery());
    unwrap(relay.drain_queues_with_timeout(0));
}

TEST(MemoryPressureCompactAndSnapshots, CompressedOpaqueTransitUsesBoundedAdmissionOnRouterAndRelay) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("COMPRESSED_TRANSIT_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty =
        data_type("COMPRESSED_TRANSIT_DATA", static_data(256, MessageDataType::UInt8), eps, ReliableMode::None, 0);
    auto packet = [&](uint64_t ts) {
        return unwrap(Packet::make(ty, eps, "COMPRESSED_TRANSIT_SOURCE", ts, filled(0, 256)));
    };
    auto raw = [&](uint64_t ts) { return wire_format::pack_packet(packet(ts)); };
    EXPECT_NE(view(raw(0))[0] & 1, 0) << "fixture must exercise actual zstd compression";
    EXPECT_LE(raw(0).len(), 64u);
    const Packet topology = unwrap(discovery::build_discovery_topology("GS", 0, std::vector{board_node("GS", {ep})}));
    // This test intentionally exercises retained compressed transit. Its sink
    // must advertise that codec; legacy/unknown sinks now require raw payloads.
    discovery::LinkCapabilities capabilities = RouterSideOptions{}.link_capabilities();
    capabilities.flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
    discovery::AddressAdvertisement ad;
    ad.hostname = "GS";
    ad.address = 42;
    ad.requested_address = 42;
    ad.mode = discovery::ADDRESS_MODE_STATIC;
    ad.state = discovery::ADDRESS_STATE_APPROVED;
    ad.birth_ms = 1;
    ad.owner_hash = 42;
    ad.reachable_endpoints = {ep};
    ad.link_capabilities = capabilities;
    const Packet sink_address = unwrap(discovery::build_discovery_address("GS", 0, ad));
    const Packet announce = unwrap(discovery::build_discovery_announce("COMPRESSED_TRANSIT_SOURCE", 0, {}));
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideOptions opts{};
    const auto ri = router->add_side_packed_with_options("can", ok_side, opts);
    using Frames = std::pair<std::mutex, std::vector<std::vector<uint8_t>>>;
    auto router_out = std::make_shared<Frames>();
    auto capture = [](std::shared_ptr<Frames> out) {
        return [out](std::span<const uint8_t> b) -> Result<void> {
            const std::lock_guard<std::mutex> guard(out->first);
            out->second.emplace_back(b.begin(), b.end());
            return Ok();
        };
    };
    const auto ro = router->add_side_packed_with_options("uart", capture(router_out), opts);
    unwrap(router->rx_from_side(sink_address, ro));
    unwrap(router->rx_from_side(topology, ro));
    unwrap(router->rx_from_side(announce, ri));
    unwrap(router->drain_queues_with_timeout(0));
    unwrap(router->rx_packed_from_side(view(raw(0)), ri));
    router_out->second.clear();

    Relay relay(zero_clock());
    const RelaySideOptions relay_opts{};
    const auto li = relay.add_side_packed_with_options("can", ok_side, relay_opts);
    auto relay_out = std::make_shared<Frames>();
    const auto lo = relay.add_side_packed_with_options("uart", capture(relay_out), relay_opts);
    unwrap(relay.rx_from_side(lo, sink_address));
    unwrap(relay.rx_from_side(lo, topology));
    unwrap(relay.rx_from_side(li, announce));
    unwrap(relay.drain_queues_with_timeout(0));
    unwrap(relay.rx_packed_from_side(li, view(raw(0))));
    unwrap(relay.drain_queues_with_timeout(0));
    relay_out->second.clear();
    CACHED_ACCEPTS.store(0, memory_order_relaxed);
    memory_admission::set_probe_v2(fragmented_cached_probe);
    for (uint64_t ts = 1; ts <= 32; ++ts) {
        const auto bytes = raw(ts);
        unwrap(router->rx_packed_queue_from_side(view(bytes), ri));
        unwrap(router->drain_queues_with_timeout(0));
        unwrap(relay.rx_packed_from_side(li, view(bytes)));
        unwrap(relay.drain_queues_with_timeout(0));
        for (const auto& output : {router_out, relay_out}) {
            std::vector<uint8_t> wire;
            {
                const std::lock_guard<std::mutex> guard(output->first);
                ASSERT_FALSE(output->second.empty());
                wire = std::move(output->second.back());
                output->second.pop_back();
            }
            // Small-packet transport may add the ordinary full wrapper even
            // with dictionaries disabled; the canonical payload must be exact.
            static constexpr uint8_t SDT[] = {'S', 'D', 'T', 0x01};
            const std::vector<uint8_t> expected(view(bytes).begin(), view(bytes).end());
            if (wire.size() >= 4 && std::equal(std::begin(SDT), std::end(SDT), wire.begin())) {
                const size_t n = wire.size();
                const uint32_t crc = crc32::crc32_software(std::span<const uint8_t>(wire.data(), n - 4));
                const uint32_t tail = uint32_t{wire[n - 4]} | (uint32_t{wire[n - 3]} << 8) |
                                      (uint32_t{wire[n - 2]} << 16) | (uint32_t{wire[n - 1]} << 24);
                EXPECT_EQ(crc, tail);
                EXPECT_EQ(std::vector<uint8_t>(wire.begin() + 4, wire.end() - 4), expected);
            } else {
                EXPECT_EQ(wire, expected);
            }
        }
    }
    EXPECT_GE(CACHED_ACCEPTS.load(memory_order_relaxed), 128u);
    // Corruption still fails CRC validation; compression is never permission
    // to treat bytes as locally decoded or skip current role checks.
    const auto raw40 = raw(40);
    std::vector<uint8_t> corrupt(view(raw40).begin(), view(raw40).end());
    corrupt.back() ^= 1;
    EXPECT_TRUE(router->rx_packed_queue_from_side(corrupt, ri).is_err());
    EXPECT_TRUE(relay.rx_packed_from_side(li, corrupt).is_err());
    unwrap(router->enable_network_variable(ty, NetworkVariablePermissions{true, true}));
    EXPECT_TRUE(is_memory_pressure(router->rx_packed_queue_from_side(view(raw(41)), ri)));
}

}  // namespace
}  // namespace memory_pressure
#endif
