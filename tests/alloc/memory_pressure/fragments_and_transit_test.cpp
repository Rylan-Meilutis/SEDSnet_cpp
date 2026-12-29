// Port of upstream tests/memory_pressure/fragments_and_transit.rs: fragment
// reclaim, transit allocation budgets and liveness inspection.
#include <limits>

#include "memory_pressure_support.hpp"
#include "sedsnet.h"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

std::atomic<size_t> CHUNK_ADMISSION_CALLS{0};

bool retry_chunk_after_reclaim(size_t, size_t, uint32_t) {
    return CHUNK_ADMISSION_CALLS.fetch_add(1, memory_order_relaxed) > 0 && ALLOW.load(memory_order_relaxed);
}

std::vector<uint8_t> chunk(uint32_t transfer, uint16_t index, uint16_t total, uint8_t fill, size_t len) {
    const std::vector<uint8_t> payload(len, fill);
    return side_chunk::chunk_frame(transfer, index, total, payload);
}

TEST(MemoryPressureFragmentsAndTransit, FragmentPressureReclaimsBulkAndAcceptsDuplicateWithoutNewAllocation) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("CHUNK_PRESSURE_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty =
        data_type("CHUNK_PRESSURE_DATA", static_data(1, MessageDataType::Float32), eps, ReliableMode::None, 0);
    const float one[] = {1.0f};
    const Packet packet = unwrap(Packet::from_f32_slice(ty, one, eps, 0));
    const DataType control_ty = data_type("CHUNK_PROTECTED_CONTROL", static_data(1, MessageDataType::Float32), eps,
                                          ReliableMode::None, 230);
    const Packet control = unwrap(Packet::from_f32_slice(control_ty, one, eps, 0));
    // Same framing and 40-fragment transfer size as the captured gateway rejects.
    std::vector<uint8_t> fragment = chunk(1234, 38, 40, 7, 94);
    for (bool use_relay : {false, true}) {
        SCOPED_TRACE(testing::Message() << "relay " << use_relay);
        memory_admission::set_probe(nullptr);
        ALLOW.store(true, memory_order_relaxed);
        auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
        const auto ri = router->add_side_packed("can", ok_side);
        Relay relay(zero_clock());
        const auto li = relay.add_side_packed("can", ok_side);
        auto rx_fragment = [&](std::span<const uint8_t> bytes) {
            return use_relay ? relay.rx_packed_from_side(li, bytes) : router->rx_packed_queue_from_side(bytes, ri);
        };
        if (use_relay) {
            unwrap(relay.rx_from_side(li, packet));
        } else {
            unwrap(router->rx_queue_from_side(packet, ri));
        }
        CHUNK_ADMISSION_CALLS.store(0, memory_order_relaxed);
        memory_admission::set_probe_v2(retry_chunk_after_reclaim);
        unwrap(rx_fragment(fragment));
        EXPECT_EQ(CHUNK_ADMISSION_CALLS.load(memory_order_relaxed), 3u)
            << "one failed preflight, one bulk eviction, successful retry and descriptor admission";
        // Retrying an already retained fragment allocates nothing and must not
        // be rejected (or evict another packet) merely because headroom fell.
        ALLOW.store(false, memory_order_relaxed);
        CHUNK_ADMISSION_CALLS.store(0, memory_order_relaxed);
        MAX_ALLOCATION = 0;
        const auto duplicate = rx_fragment(fragment);
        const std::optional<size_t> allocation = std::exchange(MAX_ALLOCATION, std::nullopt);
        unwrap(duplicate);
        EXPECT_EQ(allocation, std::optional<size_t>(0));
        EXPECT_EQ(CHUNK_ADMISSION_CALLS.load(memory_order_relaxed), 0u);
        memory_admission::set_probe(nullptr);
        if (use_relay) {
            unwrap(relay.rx_from_side(li, control));
        } else {
            unwrap(router->rx_queue_from_side(control, ri));
        }
        memory_admission::set_probe_v2(retry_chunk_after_reclaim);
        // No reclaimable work: a different fragment is still refused. The
        // accepted assembly is preserved for retry; no relaxed allocation guard.
        fragment = chunk(1234, 39, 40, 7, 94);
        EXPECT_TRUE(is_memory_pressure(rx_fragment(fragment)));
        EXPECT_EQ(CHUNK_ADMISSION_CALLS.load(memory_order_relaxed), 1u)
            << "protected controls must not be evicted to retry the allocation";
        fragment = chunk(1234, 38, 40, 7, 94);
    }
}

TEST(MemoryPressureFragmentsAndTransit, WarmedRelayTransitDispatchHasABoundedAllocationBudget) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("RELAY_DISPATCH_BUDGET_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty = data_type("RELAY_DISPATCH_BUDGET_DATA", static_data(1, MessageDataType::Float32), eps,
                                  ReliableMode::None, 0);
    Relay relay(zero_clock());
    const auto ingress = relay.add_side_packed("can", ok_side);
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    const auto egress = relay.add_side_packed("ethernet", [sent](std::span<const uint8_t>) -> Result<void> {
        sent->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    unwrap(relay.rx_from_side(
        egress, unwrap(discovery::build_discovery_topology("GS", 0, std::vector{board_node("GS", {ep})}))));
    unwrap(relay.drain_queues_with_timeout(0));
    size_t total = 0;
    for (uint64_t ts = 0; ts <= 32; ++ts) {
        const float v[] = {static_cast<float>(ts)};
        const Packet pkt = unwrap(Packet::from_f32_slice(ty, v, eps, ts));
        unwrap(relay.rx_packed_from_side(ingress, view(wire_format::pack_packet(pkt))));
        if (ts != 0) ALLOCATION_COUNT = 0;
        const auto result = relay.drain_queues_with_timeout(0);
        if (ts != 0) total += take(ALLOCATION_COUNT);
        unwrap(result);
    }
    EXPECT_GE(sent->load(memory_order_relaxed), 33u);
    EXPECT_LE(total, 64u) << "warmed opaque dispatch allocated " << total
                          << " objects for 32 packets; owned header arrays must not be recreated";
}

bool assembly_headroom_probe(size_t additional, size_t) {
    const std::ptrdiff_t delta = LIVE_ALLOCATION_DELTA.value_or(0);
    // 6800 B is short of two working copies of the ~3.6 KB frame (the
    // allocator's growth pattern varies by a few hundred bytes with the
    // frame's exact length).
    const std::ptrdiff_t available = 6800 - delta;
    if (available < 0) return false;
    const size_t need = additional > std::numeric_limits<size_t>::max() - 4096 ? std::numeric_limits<size_t>::max()
                                                                                : additional + 4096;
    return need <= static_cast<size_t>(available);
}

TEST(MemoryPressureFragmentsAndTransit, FragmentedKnownTopologyRecoversWithoutTwoFullWorkingCopies) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("ASSEMBLY_HEADROOM_SINK");
    std::vector<discovery::TopologyBoardNode> boards;
    for (int i = 0; i < 32; ++i) {
        std::string name = "ASSEMBLY_SOURCE";
        if (i != 0) {
            name = std::string("NODE_") + (i < 10 ? "0" : "") + std::to_string(i) + "_" + std::string(88, 'X');
        }
        boards.push_back(board_node(std::move(name), {ep}));
    }
    const Packet topology = unwrap(discovery::build_discovery_topology("ASSEMBLY_SOURCE", 0, boards));
    const auto tuning = config::runtime_tuning_config();
    auto plain = tuning;
    plain.payload_compress_threshold = std::numeric_limits<size_t>::max();
    unwrap(config::set_runtime_tuning_config(plain));
    const auto wire = wire_format::pack_packet(topology);
    unwrap(config::set_runtime_tuning_config(tuning));
    EXPECT_EQ(view(wire)[0] & 1, 0);
    EXPECT_TRUE(wire.len() >= 3000 && wire.len() < 5000) << wire.len();
    std::vector<std::vector<uint8_t>> chunks;
    const auto total = static_cast<uint16_t>((wire.len() + 93) / 94);
    for (size_t index = 0; index * 94 < wire.len(); ++index) {
        const auto bytes = view(wire).subspan(index * 94, std::min<size_t>(94, wire.len() - index * 94));
        chunks.push_back(side_chunk::chunk_frame(8765, static_cast<uint16_t>(index), total, bytes));
    }
    for (bool use_relay : {false, true}) {
        SCOPED_TRACE(testing::Message() << "relay " << use_relay);
        memory_admission::set_probe(nullptr);
        // This budget isolates working-headroom from retained graph accounting.
        // The allocator model below, not this queue ceiling, permits only 6800
        // free bytes above the already retained fragment/graph baseline.
        const auto memory = unwrap(config::RuntimeMemoryConfig::make(65536, 16, 1024, 1.25));
        auto router = Router::new_with_clock(unwrap(RouterConfig{}.with_memory_config(memory)), zero_clock());
        const auto ri = router->add_side_packed("can", ok_side);
        Relay relay(unwrap(relay::RelayConfig{}.with_memory_config(memory)), zero_clock());
        const auto li = relay.add_side_packed("can", ok_side);
        if (use_relay) {
            unwrap(relay.rx_from_side(li, topology));
            unwrap(relay.drain_queues_with_timeout(0));
        } else {
            unwrap(router->rx_from_side(topology, ri));
            unwrap(router->drain_queues_with_timeout(0));
        }
        for (size_t i = 0; i + 1 < chunks.size(); ++i) {
            if (use_relay) {
                unwrap(relay.rx_packed_from_side(li, chunks[i]));
            } else {
                unwrap(router->rx_packed_queue_from_side(chunks[i], ri));
            }
        }
        LIVE_ALLOCATION_DELTA = 0;
        PEAK_ALLOCATION_DELTA = 0;
        memory_admission::set_probe(assembly_headroom_probe);
        const auto result = use_relay ? relay.rx_packed_from_side(li, chunks.back())
                                      : router->rx_packed_queue_from_side(chunks.back(), ri);
        LIVE_ALLOCATION_DELTA = std::nullopt;
        const std::ptrdiff_t peak = PEAK_ALLOCATION_DELTA;
        memory_admission::set_probe(nullptr);
        EXPECT_TRUE(result.is_ok()) << "relay=" << use_relay << ", peak=" << peak
                                    << ", error=" << (result.is_err() ? result.error().message() : "");
        EXPECT_LE(peak, 6600 - 4096) << "assembly consumed protected reserve: " << peak;
    }
}

TEST(MemoryPressureFragmentsAndTransit, CMetadataQueriesDoNotCloneOwnedTypeDefinitions) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("C_METADATA_BUDGET_SINK");
    const std::string name = "C_METADATA_BUDGET_DATA";
    const DataType ty = unwrap(config::register_data_type_with_description(
        name, "C metadata must borrow retained definitions", static_data(1, MessageDataType::Float32),
        std::span(&ep, 1), ReliableMode::None, 0));
    // Upstream passes an opaque `[usize; 32]` as the `SedsDataTypeInfo` out.
    alignas(SedsDataTypeInfo) size_t storage[32] = {};
    static_assert(sizeof(storage) >= sizeof(SedsDataTypeInfo));
    uint32_t endpoints[3] = {};
    ALLOCATION_COUNT = 0;
    for (int i = 0; i < 32; ++i) {
        EXPECT_EQ(seds_dtype_get_info(ty.as_u32(), endpoints, 3, reinterpret_cast<SedsDataTypeInfo*>(storage)), 0);
        EXPECT_EQ(seds_dtype_get_info_by_name(name.data(), name.size(), endpoints, 3,
                                              reinterpret_cast<SedsDataTypeInfo*>(storage)),
                  0);
    }
    const size_t count = take(ALLOCATION_COUNT);
    EXPECT_EQ(endpoints[0], ep.as_u32());
    EXPECT_EQ(count, 0u) << "C type queries allocated owned schema names/description/endpoints";
}

TEST(MemoryPressureFragmentsAndTransit, DuplicateFragmentRetriesCannotKeepStalledTransfersAlive) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const std::vector<uint8_t> fragment = chunk(4321, 0, 2, 5, 94);
    for (bool use_relay : {false, true}) {
        SCOPED_TRACE(testing::Message() << "relay " << use_relay);
        memory_admission::set_probe(nullptr);
        ALLOW.store(true, memory_order_relaxed);
        auto clock = std::make_shared<std::atomic<uint64_t>>(0);
        auto router = Router::new_with_clock(RouterConfig{}, atomic_clock(clock));
        const auto ri = router->add_side_packed("can", ok_side);
        Relay relay(atomic_clock(clock));
        const auto li = relay.add_side_packed("can", ok_side);
        auto rx_fragment = [&]() {
            return use_relay ? relay.rx_packed_from_side(li, fragment) : router->rx_packed_queue_from_side(fragment, ri);
        };
        unwrap(rx_fragment());
        ALLOW.store(false, memory_order_relaxed);
        memory_admission::set_probe(probe);
        for (uint64_t now : {1000, 2000}) {
            clock->store(now, memory_order_relaxed);
            unwrap(rx_fragment());
        }
        clock->store(2100, memory_order_relaxed);
        const auto result = rx_fragment();
        EXPECT_TRUE(is_memory_pressure(result))
            << "relay=" << use_relay << ": a stale assembly must expire; a retry then requires fresh admission";
        if (!use_relay) EXPECT_EQ(router->memory_counters()[13], 0u);
    }
}

TEST(MemoryPressureFragmentsAndTransit, UnchangedAddressLivenessInspectionDoesNotAllocateUnderPressure) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const auto old = config::runtime_tuning_config();
    struct Restore {
        config::RuntimeTuningConfig saved;
        ~Restore() { unwrap(config::set_runtime_tuning_config(saved)); }
    } restore{old};
    auto tuning = old;
    tuning.payload_compress_threshold = std::numeric_limits<size_t>::max();
    unwrap(config::set_runtime_tuning_config(tuning));
    const DataEndpoint ep = endpoint("BORROWED_ADDRESS_EP");
    discovery::AddressAdvertisement ad;
    ad.hostname = "ADDRESS_PEER";
    ad.address = 42;
    ad.requested_address = 42;
    ad.mode = discovery::ADDRESS_MODE_STATIC;
    ad.state = discovery::ADDRESS_STATE_APPROVED;
    ad.birth_ms = 0;
    ad.owner_hash = 77;
    ad.reachable_endpoints = {ep};
    ad.reachable_timesync_sources = {"peer-clock"};
    ad.link_capabilities = discovery::LinkCapabilities{1, 0, 0, 64, 40, 8};
    for (bool use_relay : {false, true}) {
        SCOPED_TRACE(testing::Message() << "relay " << use_relay);
        memory_admission::set_probe(nullptr);
        auto router = Router::make(RouterConfig{});
        const auto ri = router->add_side_packed("peer", ok_side);
        Relay relay(zero_clock());
        const auto li = relay.add_side_packed("peer", ok_side);
        const Packet pkt = unwrap(discovery::build_discovery_address("ADDRESS_PEER", 1, ad));
        if (use_relay) {
            unwrap(relay.rx_from_side(li, pkt));
            unwrap(relay.process_rx_queue());
            relay.clear_queues();
        } else {
            unwrap(router->rx_from_side(pkt, ri));
            router->clear_queues();
        }
        const auto wire = wire_format::pack_packet(pkt);
        EXPECT_EQ(view(wire)[0] & 1, 0);
        ALLOW.store(false, memory_order_relaxed);
        memory_admission::set_probe(probe);
        ALLOCATION_COUNT = 0;
        for (int i = 0; i < 32; ++i) {
            if (use_relay) {
                EXPECT_TRUE(is_memory_pressure(relay.rx_packed_from_side(li, view(wire))));
            } else {
                unwrap(router->rx_packed_queue_from_side(view(wire), ri));
            }
        }
        const size_t allocations = take(ALLOCATION_COUNT);
        EXPECT_EQ(allocations, 0u) << "relay=" << use_relay << ": repeated address summaries must stay borrowed";
        std::vector<uint8_t> bad(view(wire).begin(), view(wire).end());
        bad.back() ^= 1;
        const auto invalid = use_relay ? relay.rx_packed_from_side(li, bad) : router->rx_packed_queue_from_side(bad, ri);
        EXPECT_TRUE(invalid.is_err());
        memory_admission::set_probe(nullptr);
        discovery::AddressAdvertisement changed = ad;
        changed.reachable_endpoints.push_back(endpoint(use_relay ? "ADDRESS_CHANGED_RELAY" : "ADDRESS_CHANGED_ROUTER"));
        const auto changed_wire =
            wire_format::pack_packet(unwrap(discovery::build_discovery_address("ADDRESS_PEER", 2, changed)));
        memory_admission::set_probe(probe);
        const auto result = use_relay ? relay.rx_packed_from_side(li, view(changed_wire))
                                      : router->rx_packed_queue_from_side(view(changed_wire), ri);
        EXPECT_TRUE(is_memory_pressure(result)) << "changed routing must retain normal admission";
    }
}

TEST(MemoryPressureFragmentsAndTransit, TransparentRelayForwardsRepeatedAddressesForGlobalCollisionArbitration) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const auto tuning = config::runtime_tuning_config();
    auto plain = tuning;
    plain.payload_compress_threshold = std::numeric_limits<size_t>::max();
    unwrap(config::set_runtime_tuning_config(plain));
    discovery::AddressAdvertisement ad;
    ad.hostname = "TRANSPARENT_ADDRESS";
    ad.address = 42;
    ad.requested_address = 42;
    ad.mode = discovery::ADDRESS_MODE_STATIC;
    ad.state = discovery::ADDRESS_STATE_APPROVED;
    ad.birth_ms = 1;
    ad.owner_hash = 77;
    ad.link_capabilities = discovery::LinkCapabilities{1, 0, 0, 0, 0, 0};
    Relay relay(zero_clock());
    const auto src = relay.add_side_packed("in", ok_side);
    auto seen = std::make_shared<std::atomic<size_t>>(0);
    relay.add_side_packed("out", [seen](std::span<const uint8_t> wire) -> Result<void> {
        SEDS_TRY_ASSIGN(wire_format::TelemetryFrameInfo info, wire_format::peek_frame_info(wire));
        if (info.envelope.ty == DataType::DISCOVERY_ADDRESS) seen->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    for (uint64_t timestamp : {1, 2}) {
        const auto wire = wire_format::pack_packet(
            unwrap(discovery::build_discovery_address("TRANSPARENT_ADDRESS", timestamp, ad)));
        unwrap(relay.rx_packed_from_side(src, view(wire)));
        unwrap(relay.process_all_queues());
    }
    unwrap(config::set_runtime_tuning_config(tuning));
    EXPECT_EQ(seen->load(memory_order_relaxed), 2u) << "unchanged addresses must cross transparent relays too";
}

}  // namespace
}  // namespace memory_pressure
#endif
