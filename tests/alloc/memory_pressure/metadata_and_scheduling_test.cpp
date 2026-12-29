// Port of upstream tests/memory_pressure/metadata_and_scheduling.rs:
// fragment insertion accounting and metadata/scheduling queries.
#include <algorithm>
#include <cstdio>
#include <limits>

#include "memory_pressure_support.hpp"
#include "shared_bytes.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

std::atomic<size_t> FRAGMENT_WORK{0};
std::atomic<size_t> FRAGMENT_LARGEST{0};

bool bounded_fragment_probe(size_t additional, size_t largest, uint32_t) {
    FRAGMENT_WORK.store(additional, memory_order_relaxed);
    FRAGMENT_LARGEST.store(largest, memory_order_relaxed);
    return additional <= 1600 && largest <= 1024;
}

std::vector<uint8_t> chunk(uint32_t transfer, uint16_t index, uint16_t total) {
    const std::vector<uint8_t> payload(94, 7);
    return side_chunk::chunk_frame(transfer, index, total, payload);
}

TEST(MemoryPressureMetadataAndScheduling, RetainedFragmentInsertionDoesNotChargeCompletePacketDecoder) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    for (bool use_relay : {false, true}) {
        SCOPED_TRACE(testing::Message() << "relay " << use_relay);
        memory_admission::set_probe(nullptr);
        auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
        const auto ri = router->add_side_packed("can", ok_side);
        Relay relay(zero_clock());
        const auto li = relay.add_side_packed("can", ok_side);
        auto rx_fragment = [&](std::span<const uint8_t> bytes) {
            return use_relay ? relay.rx_packed_from_side(li, bytes) : router->rx_packed_queue_from_side(bytes, ri);
        };
        std::vector<uint8_t> fragment;
        for (uint16_t step = 0; step < 64; ++step) {
            // Alternating ends exercises out-of-order B-tree node splits.
            const uint16_t index = step % 2 == 0 ? static_cast<uint16_t>(step / 2) : static_cast<uint16_t>(63 - step / 2);
            fragment = chunk(12345, index, 65);
            LIVE_ALLOCATION_DELTA = 0;
            PEAK_ALLOCATION_DELTA = 0;
            MAX_ALLOCATION = 0;
            const auto result = rx_fragment(fragment);
            const std::ptrdiff_t peak = PEAK_ALLOCATION_DELTA;
            LIVE_ALLOCATION_DELTA = std::nullopt;
            const size_t largest = take(MAX_ALLOCATION);
            unwrap(result);
            if (index == 0) {
                memory_admission::set_probe_v2(bounded_fragment_probe);
            } else {
                EXPECT_LE(peak, static_cast<std::ptrdiff_t>(FRAGMENT_WORK.load(memory_order_relaxed)))
                    << "relay=" << use_relay << " index=" << index << " peak=" << peak << " largest=" << largest
                    << " shared=" << sizeof(SharedBytes);
                EXPECT_LE(largest, FRAGMENT_LARGEST.load(memory_order_relaxed))
                    << "relay=" << use_relay << " index=" << index << " largest=" << largest;
            }
        }
        // Exceeding the bounded tree requires the original full guard too.
        fragment = chunk(12345, 64, 65);
        EXPECT_TRUE(is_memory_pressure(rx_fragment(fragment)));
        // A new transfer still needs the full initial allocation guard.
        fragment = chunk(54321, 64, 65);
        EXPECT_TRUE(is_memory_pressure(rx_fragment(fragment)));
    }
}

TEST(MemoryPressureMetadataAndScheduling, SchedulingMetadataQueriesDoNotAllocateForKnownOrUnknownTypes) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("DELIVERY_META_SINK");
    const DataType ty = data_type("DELIVERY_META_DATA", static_data(1, MessageDataType::Float32), std::span(&ep, 1),
                                  ReliableMode::Unordered, 123);
    const DataType unknown(std::numeric_limits<uint32_t>::max());
    EXPECT_FALSE(config::data_type_exists(unknown));
    ALLOCATION_COUNT = 0;
    for (int i = 0; i < 64; ++i) {
        EXPECT_TRUE(is_reliable_type(ty));
        EXPECT_EQ(reliable_mode(ty), ReliableMode::Unordered);
        EXPECT_EQ(message_priority(ty), 123);
        EXPECT_FALSE(is_reliable_type(unknown));
        EXPECT_EQ(reliable_mode(unknown), ReliableMode::None);
        EXPECT_EQ(message_priority(unknown), 0);
    }
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u);
    for (auto [mode, priority] : {std::pair{ReliableMode::Unordered, uint8_t{231}},
                                  std::pair{ReliableMode::Ordered, uint8_t{241}},
                                  std::pair{ReliableMode::None, uint8_t{0}}}) {
        auto definition = config::data_type_definition(ty);
        ASSERT_TRUE(definition.has_value());
        definition->reliable = mode;
        definition->priority = priority;
        unwrap(config::merge_owned_schema_snapshot_with_budget(config::OwnedRuntimeSchemaSnapshot{{}, {*definition}},
                                                               std::numeric_limits<size_t>::max()));
        // Conflicting wire contracts use the deterministic merge winner.
        // The fast accessors must reflect that current winner, never a cache.
        const auto current = config::data_type_definition(ty);
        ASSERT_TRUE(current.has_value());
        EXPECT_EQ(reliable_mode(ty), current->reliable);
        EXPECT_EQ(is_reliable_type(ty), current->reliable != ReliableMode::None);
        EXPECT_EQ(message_priority(ty), current->priority);
        if (mode == ReliableMode::Unordered && priority == 231) EXPECT_EQ(current->priority, 231);
    }
}

TEST(MemoryPressureMetadataAndScheduling, FullTopologyResponseHasBoundedSnapshotAllocationPeak) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("GB").with_preferred_discovery_master("GS"),
                                         zero_clock());
    const auto ingress = router->add_side_packed("can", ok_side);
    auto packets = std::make_shared<std::atomic<size_t>>(0);
    const auto requester = router->add_side_packet("uart", [packets](const Packet& packet) -> Result<void> {
        if (packet.data_type() == DataType::DISCOVERY_TOPOLOGY) packets->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    unwrap(router->rx_from_side(unwrap(discovery::build_discovery_topology("PEER", 0, large_snapshot_graph())),
                                ingress));
    unwrap(router->drain_queues_with_timeout(0));
    const Packet request = unwrap(discovery::build_discovery_topology_request("GS", 0));
    const size_t before = packets->load(memory_order_relaxed);
    LIVE_ALLOCATION_DELTA = 0;
    PEAK_ALLOCATION_DELTA = 0;
    ALLOCATION_COUNT = 0;
    unwrap(router->rx_from_side(request, requester));
    unwrap(router->drain_queues_with_timeout(0));
    const size_t allocations = take(ALLOCATION_COUNT);
    const std::ptrdiff_t peak = PEAK_ALLOCATION_DELTA;
    LIVE_ALLOCATION_DELTA = std::nullopt;
    EXPECT_GT(packets->load(memory_order_relaxed), before);
    std::printf("full topology response: allocations=%zu peak_bytes=%td\n", allocations, peak);
    EXPECT_LE(allocations, 500u) << "discovery election cloned graph names: " << allocations << " allocations";
    EXPECT_LE(peak, 17500) << "discovery response retained excess graph scratch: " << peak << " bytes";
}

std::atomic<bool> RELEASED{false};
std::atomic<size_t> REFUSALS{0};

bool after_cache_free(size_t, size_t) {
    if (RELEASED.load(memory_order_relaxed)) return true;
    if (LIVE_ALLOCATION_DELTA && *LIVE_ALLOCATION_DELTA <= -256) {
        RELEASED.store(true, memory_order_relaxed);
        return true;
    }
    REFUSALS.fetch_add(1, memory_order_relaxed);
    return false;
}

TEST(MemoryPressureMetadataAndScheduling, CodecMetadataYieldsBeforePhysicalRouteScratchAdmission) {
    struct TrackingReset {
        ~TrackingReset() {
            LIVE_ALLOCATION_DELTA = std::nullopt;
            memory_admission::set_probe(nullptr);
        }
    };
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    TrackingReset tracking;
    const DataEndpoint ep = endpoint("CODEC_PHYSICAL_ROUTE");
    discovery::LinkCapabilities caps = RouterSideOptions{}.link_capabilities();
    caps.flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
    auto address = [&](const std::string& name, uint32_t index) {
        discovery::AddressAdvertisement ad;
        ad.hostname = name;
        ad.address = index;
        ad.requested_address = 0;
        ad.mode = discovery::ADDRESS_MODE_STATIC;
        ad.state = discovery::ADDRESS_STATE_APPROVED;
        ad.birth_ms = 1;
        ad.owner_hash = index;
        ad.reachable_endpoints = {ep};
        ad.link_capabilities = caps;
        return unwrap(discovery::build_discovery_address(name, 100, ad));
    };
    auto clock100 = [] { return router::make_fn_clock([] { return uint64_t{100}; }); };
    for (bool relay_mode : {false, true}) {
        SCOPED_TRACE(testing::Message() << "relay " << relay_mode);
        auto router = Router::new_with_clock(RouterConfig{}, clock100());
        Relay relay(clock100());
        const size_t side = relay_mode ? relay.add_side_packed("wire", ok_side) : router->add_side_packed("wire", ok_side);
        for (uint32_t index = 1; index <= 16; ++index) {
            const Packet packet = address("PHYSICAL_CODEC_PEER_" + std::to_string(index), index);
            if (relay_mode) {
                unwrap(relay.rx_from_side(side, packet));
                unwrap(relay.drain_queues_with_timeout(0));
            } else {
                unwrap(router->rx_from_side(packet, side));
                unwrap(router->drain_queues_with_timeout(0));
            }
        }
        if (relay_mode) {
            relay.clear_queues();
        } else {
            router->clear_queues();
        }
        const Packet packet = address("PHYSICAL_NEW_REQUIRED_ROUTE", 1000);
        const auto wire = wire_format::pack_packet(packet);
        RELEASED.store(false, memory_order_relaxed);
        REFUSALS.store(0, memory_order_relaxed);
        LIVE_ALLOCATION_DELTA = 0;
        memory_admission::set_probe(after_cache_free);
        if (relay_mode) {
            unwrap(relay.rx_packed_from_side(side, view(wire)));
            unwrap(relay.drain_queues_with_timeout(0));
        } else {
            unwrap(router->rx_packed_from_side(view(wire), side));
            unwrap(router->drain_queues_with_timeout(0));
        }
        memory_admission::set_probe(nullptr);
        LIVE_ALLOCATION_DELTA = std::nullopt;
        EXPECT_GE(REFUSALS.load(memory_order_relaxed), 1u);
        EXPECT_TRUE(RELEASED.load(memory_order_relaxed));
        const auto topology = relay_mode ? relay.export_topology() : router->export_topology();
        std::vector<std::string> names;
        for (const auto& route : topology.routes) {
            for (const auto& announcer : route.announcers) names.push_back(announcer.sender_id);
        }
        EXPECT_EQ(names.size(), 17u) << "existing routes were discarded to admit metadata";
        EXPECT_NE(std::find(names.begin(), names.end(), "PHYSICAL_NEW_REQUIRED_ROUTE"), names.end());
    }
}

}  // namespace
}  // namespace memory_pressure
#endif
