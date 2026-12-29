// Port of upstream tests/memory_pressure/allocation_free_paths.rs: hot paths
// that must not allocate temporary buffers or maps.
#include <algorithm>
#include <cstdio>

#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

TEST(MemoryPressureAllocationFreePaths, IdleDispatchWithLearnedRoutesDoesNotAllocateDestinationMaps) {
    MEMORY_PRESSURE_LOCK();
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const auto side = router->add_side_packed("learned-network", ok_side);
    const Packet topology = unwrap(discovery::build_discovery_topology(
        "PEER", 0, std::vector{board_node("DESTINATION", {DataEndpoint::DISCOVERY}, {"PEER"})}));
    unwrap(router->rx_from_side(topology, side));
    unwrap(router->drain_queues_with_timeout(0));
    ALLOCATION_COUNT = 0;
    for (int i = 0; i < 100; ++i) unwrap(router->drain_queues_with_timeout(1));
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u) << "idle queue service allocated topology scratch";
}

TEST(MemoryPressureAllocationFreePaths, SmallWirePacketsDoNotAllocateTemporaryContractBuffers) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("SMALL_WIRE_ALLOCATION");
    const auto eps = std::span(&ep, 1);
    const DataType ty = data_type("SMALL_WIRE_VALUE", static_data(1, MessageDataType::Float32), eps,
                                  ReliableMode::None, 0);
    const float one[] = {1.0f};
    const Packet plain = unwrap(Packet::from_f32_slice(ty, one, eps, 1));
    const DataType reliable_ty = data_type("SMALL_WIRE_RELIABLE_VALUE", static_data(1, MessageDataType::Float32), eps,
                                           ReliableMode::Ordered, 0);
    const float two[] = {2.0f};
    const Packet reliable = unwrap(Packet::from_f32_slice(reliable_ty, two, eps, 127));
    // Captured GroundStation receipt with a frozen shape and two targets.
    static constexpr uint8_t ACK[] = {
        0x0c, 0x01, 0xcd, 0x8d, 0xbb, 0x3b, 0x14, 0x03, 0x44, 0x02, 0x02, 0xee, 0x92, 0x01, 0x79,
        0x4a, 0x2b, 0xa4, 0xed, 0x5f, 0x43, 0x92, 0x9e, 0x12, 0xbb, 0xfc, 0xa7, 0xef, 0x01, 0x95,
        0x95, 0x02, 0x16, 0x70, 0x23, 0x4b, 0xe4, 0x25, 0xad, 0x09, 0x55, 0xee, 0x95, 0x21,
    };
    const Packet ack = unwrap(wire_format::unpack_packet(ACK));
    for (const Packet* packet : {&ack, &plain, &reliable}) {
        // Populate sender-address caches before counting the hot path.
        const auto warm = wire_format::pack_packet(*packet);
        ALLOCATION_COUNT = 0;
        const auto packed = wire_format::pack_packet(*packet);
        const size_t allocations = take(ALLOCATION_COUNT);
        std::fprintf(stderr, "small wire encoder: %zu bytes, %zu allocations\n", packed.len(), allocations);
        // Upstream allows 2: header scratch and the final shared frame
        // (`Arc<[u8]>`, one allocation in Rust). The C++ frame is a
        // `SharedSlice`, also one allocation, so the same bound holds.
        EXPECT_LE(allocations, 2u) << "small packet encoding allocated " << allocations
                                   << " buffers; only header scratch and final shared frame are needed";
        EXPECT_TRUE(std::ranges::equal(view(packed), view(warm))) << "removing scratch buffers changed wire bytes";
        ALLOCATION_COUNT = 0;
        for (int i = 0; i < 64; ++i) EXPECT_EQ(wire_format::packet_wire_size(*packet), packed.len());
        const size_t size_allocations = take(ALLOCATION_COUNT);
        EXPECT_EQ(size_allocations, 0u) << "wire sizing must not allocate a frame/header";
        const Packet decoded = unwrap(wire_format::unpack_packet(view(packed)));
        EXPECT_EQ(decoded.packet_id(), packet->packet_id());
        EXPECT_TRUE(std::ranges::equal(decoded.payload(), packet->payload()));
    }
}

TEST(MemoryPressureAllocationFreePaths, FrozenReceiptWireIdentityDoesNotAllocateMetadata) {
    MEMORY_PRESSURE_LOCK();
    const std::string hex =
        "0c01cd8dbb3b1403440202ee9201794a2ba4ed5f43929e12bbfca7ef019595021670234be425ad0955ee9521";
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        bytes.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    const uint64_t expected = unwrap(wire_format::unpack_packet(bytes)).packet_id();
    EXPECT_EQ(unwrap(wire_format::packet_id_from_wire(bytes)), expected);
    const Packet receipt = unwrap(wire_format::unpack_packet(bytes));
    (void)wire_format::pack_packet(receipt);  // Cache its canonical sender.
    ALLOCATION_COUNT = 0;
    const Packet decoded = unwrap(wire_format::unpack_packet(bytes));
    const size_t decode_allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(decoded.packet_id(), expected);
    EXPECT_EQ(decode_allocations, 1u) << "receipt targets used temporary owned storage";
    ALLOCATION_COUNT = 0;
    for (int i = 0; i < 64; ++i) EXPECT_EQ(unwrap(wire_format::packet_id_from_wire(bytes)), expected);
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u) << "receipt identity built owned endpoint/contract metadata";
}

TEST(MemoryPressureAllocationFreePaths, WireDecodeReusesOwnedMetadataWithoutDuplicateAllocations) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("DECODE_ALLOC_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty = data_type("DECODE_ALLOC_VALUE", static_data(1, MessageDataType::Float32), eps,
                                  ReliableMode::None, 0);
    const Packet packet = unwrap(Packet::make(ty, eps, "DECODE_ALLOC_SOURCE", 123, f32_bytes(1.25f)));
    const auto wire = wire_format::pack_packet(packet);
    // Warm schema/address lookup state before counting retained metadata.
    (void)unwrap(wire_format::unpack_packet(view(wire)));
    ALLOCATION_COUNT = 0;
    const Packet decoded = unwrap(wire_format::unpack_packet(view(wire)));
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_TRUE(std::ranges::equal(decoded.payload(), packet.payload()));
    EXPECT_EQ(decoded.packet_id(), packet.packet_id());
    EXPECT_EQ(allocations, 0u) << "temporary decoded metadata or payload allocations";
}

TEST(MemoryPressureAllocationFreePaths, ExplicitEndpointBitmapDecodesIntoFinalStorage) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint a = endpoint("BITMAP_ALLOC_A");
    const DataEndpoint b = endpoint("BITMAP_ALLOC_B");
    const DataEndpoint both[] = {a, b};
    const DataType ty = data_type("BITMAP_ALLOC_VALUE", static_data(1, MessageDataType::Float32), both,
                                  ReliableMode::None, 0);
    // An explicit subset forces a bitmap instead of the default schema list.
    const Packet packet = unwrap(Packet::make(ty, std::span(&b, 1), "BITMAP_ALLOC_SOURCE", 456, f32_bytes(2.5f)));
    const auto wire = wire_format::pack_packet(packet);
    (void)unwrap(wire_format::unpack_packet(view(wire)));
    ALLOCATION_COUNT = 0;
    const Packet decoded = unwrap(wire_format::unpack_packet(view(wire)));
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_TRUE(std::ranges::equal(decoded.endpoints(), std::span(&b, 1)));
    EXPECT_TRUE(std::ranges::equal(decoded.payload(), packet.payload()));
    EXPECT_EQ(decoded.packet_id(), packet.packet_id());
    EXPECT_EQ(allocations, 1u) << "endpoint bitmap built temporary owned storage";
}

TEST(MemoryPressureAllocationFreePaths, MalformedTargetCountIsRejectedBeforeAllocation) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("TARGET_BOUND_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty = data_type("TARGET_BOUND_VALUE", static_data(1, MessageDataType::Float32), eps,
                                  ReliableMode::None, 0);
    const Packet packet = unwrap(Packet::make(ty, eps, "TARGET_BOUND_SOURCE", 1, f32_bytes(1.0f)));
    const auto packed = wire_format::pack_packet(packet);
    std::vector<uint8_t> wire(view(packed).begin(), view(packed).end());
    // Add a CRC-valid contract claiming 127 target hashes but carrying none.
    // It ends the static header, before the timestamp and nonce.
    wire[0] |= 0x04;
    const size_t prefix = wire.size() - 4 - packet.payload().size() - per_packet_field_len(packet);
    const uint8_t contract[] = {2, 1, 127};
    wire.insert(wire.begin() + static_cast<std::ptrdiff_t>(prefix), std::begin(contract), std::end(contract));
    const size_t crc_offset = wire.size() - 4;
    const uint32_t crc = crc32::crc32_software(std::span<const uint8_t>(wire.data(), crc_offset));
    for (size_t i = 0; i < 4; ++i) wire[crc_offset + i] = static_cast<uint8_t>(crc >> (8 * i));
    ALLOCATION_COUNT = 0;
    const auto result = wire_format::unpack_packet(wire);
    const size_t allocations = take(ALLOCATION_COUNT);
    ASSERT_TRUE(result.is_err());
    EXPECT_TRUE(result.error().is(TelemetryError::Kind::Unpack, "wire contract target count")) << result.error().message();
    EXPECT_EQ(allocations, 0u) << "untrusted target count allocated scratch storage";
}

TEST(MemoryPressureAllocationFreePaths, WaitingOrderedReceiptsDoNotAllocateIdleMaintenanceScratch) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("IDLE_RECEIPT_SINK");
    const auto eps = std::span(&ep, 1);
    const DataType ty = data_type("IDLE_RECEIPT_VALUE", static_data(1, MessageDataType::UInt8), eps,
                                  ReliableMode::Ordered, 0);
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("IDLE_SOURCE"), zero_clock());
    const auto side = router->add_side_packed("receipt-link", ok_side);
    const Packet topology = unwrap(
        discovery::build_discovery_topology("IDLE_DESTINATION", 0, std::vector{board_node("IDLE_DESTINATION", {ep})}));
    unwrap(router->rx_from_side(topology, side));
    unwrap(router->drain_queues_with_timeout(0));
    for (uint64_t timestamp = 1; timestamp <= 3; ++timestamp) {
        unwrap(router->tx(unwrap(Packet::make(ty, eps, "IDLE_SOURCE", timestamp, filled(1, 1)))));
    }
    unwrap(router->drain_queues_with_timeout(0));
    EXPECT_EQ(router->export_runtime_stats().reliable.end_to_end_pending_count, 3u);
    ALLOCATION_COUNT = 0;
    for (int i = 0; i < 100; ++i) unwrap(router->drain_queues_with_timeout(1));
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u) << "waiting receipts repeatedly allocated maintenance scratch";
    EXPECT_EQ(router->export_runtime_stats().reliable.end_to_end_pending_count, 3u);
}

TEST(MemoryPressureAllocationFreePaths, BestEffortTelemetryKeepsSmallFramesAndDoesNotFillReceiptWindow) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("BEST_EFFORT_GS");
    const auto eps = std::span(&ep, 1);
    const DataType ty = data_type("BEST_EFFORT_SIX_FLOATS", static_data(6, MessageDataType::Float32), eps,
                                  ReliableMode::None, 0);
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("FC"), zero_clock());
    struct Sizes {
        std::mutex lock;
        std::vector<size_t> sizes;
    };
    auto sizes = std::make_shared<Sizes>();
    const auto side = router->add_side_packed("radio", [sizes, ty](std::span<const uint8_t> bytes) -> Result<void> {
        auto env = wire_format::peek_envelope(bytes);
        if (env.is_ok() && env.value().ty == ty) {
            const std::lock_guard<std::mutex> guard(sizes->lock);
            sizes->sizes.push_back(bytes.size());
        }
        return Ok();
    });
    const Packet topology =
        unwrap(discovery::build_discovery_topology("GS", 0, std::vector{board_node("GS", {ep})}));
    unwrap(router->rx_from_side(topology, side));
    unwrap(router->drain_queues_with_timeout(0));
    // No receiver receipts: a best-effort stream must still keep sending.
    // Exercise four times the normal retained-receipt window.
    for (uint64_t timestamp = 1; timestamp <= 64; ++timestamp) {
        const Packet packet = unwrap(Packet::make(ty, eps, "FC", timestamp, filled(0, 24)));
        // The router stamps an origin: 2 bytes more than the unstamped field.
        const size_t plain_size = wire_format::pack_packet(packet).len() + 2;
        unwrap(router->tx(packet));
        EXPECT_EQ(router->export_runtime_stats().reliable.end_to_end_pending_count, 0u)
            << "best-effort telemetry retained a receipt/retry record";
        size_t actual = 0;
        {
            const std::lock_guard<std::mutex> guard(sizes->lock);
            ASSERT_FALSE(sizes->sizes.empty()) << "telemetry sent";
            actual = sizes->sizes.back();
        }
        EXPECT_EQ(actual, plain_size) << "best-effort telemetry gained a frozen receipt contract";
        // As upstream, this bound holds only while timestamps 1..=64 are the
        // newest this process has stamped (`next_packet_nonce_for` then
        // leaves the nonce off the wire). Run after tests that stamp later
        // packets in the same process it fails, as upstream's does under
        // `cargo test --test memory_pressure`; ctest runs each test alone.
        EXPECT_LE(actual, 48u) << "six-float telemetry must fit one CAN-FD frame";
    }
    const std::lock_guard<std::mutex> guard(sizes->lock);
    EXPECT_EQ(sizes->sizes.size(), 64u);
}

bool small_restart_probe(size_t additional, size_t largest) { return additional <= 2048 && largest <= 512; }

TEST(MemoryPressureAllocationFreePaths, KnownPeerRestartDoesNotRequireAFullDiscoverySnapshotUnderPressure) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("RESTART_RETURN_PATH");
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig{}, atomic_clock(clock));
    const auto side = router->add_side_packed("known-peer", ok_side);
    discovery::AddressAdvertisement ad;
    ad.hostname = "BOOT_PEER";
    ad.address = 42;
    ad.requested_address = 42;
    ad.mode = discovery::ADDRESS_MODE_STATIC;
    ad.state = discovery::ADDRESS_STATE_APPROVED;
    ad.birth_ms = 0;
    ad.owner_hash = 77;
    ad.reachable_endpoints = {ep};
    ad.link_capabilities = discovery::LinkCapabilities{1, 0, 0, 64, 40, 8};
    unwrap(router->rx_from_side(unwrap(discovery::build_discovery_address("BOOT_PEER", 1, ad)), side));
    router->clear_queues();
    // The peer restarts; ownership and route contents remain identical.
    clock->store(200'000, memory_order_relaxed);
    ad.birth_ms = 200'000;
    const Packet restarted = unwrap(discovery::build_discovery_address("BOOT_PEER", 200'000, ad));
    memory_admission::set_probe(small_restart_probe);
    const auto recovered = router->rx_from_side(restarted, side);
    EXPECT_TRUE(recovered.is_ok()) << "known incarnation must recover with small headroom: "
                                   << (recovered.is_err() ? recovered.error().message() : "");
    const auto routes = router->export_topology().routes;
    EXPECT_TRUE(std::any_of(routes.begin(), routes.end(), [](const discovery::TopologySideRoute& route) {
        return std::any_of(route.announcers.begin(), route.announcers.end(), [](const auto& peer) {
            return peer.sender_id == "BOOT_PEER" && peer.age_ms == 0;
        });
    }));
    // A changed owner still needs normal transactional admission.
    ad.owner_hash += 1;
    memory_admission::set_probe(nullptr);
    const Packet different_owner = unwrap(discovery::build_discovery_address("BOOT_PEER", 200'001, ad));
    memory_admission::set_probe(small_restart_probe);
    EXPECT_TRUE(is_memory_pressure(router->rx_from_side(different_owner, side)));
    // A contender for the same requested address must still trigger collision
    // arbitration, even when the original owner and summary are unchanged.
    memory_admission::set_probe(nullptr);
    discovery::AddressAdvertisement contender = ad;
    contender.hostname = "BOOT_CONTENDER";
    contender.address = 43;
    contender.owner_hash = 88;
    unwrap(router->rx_from_side(unwrap(discovery::build_discovery_address("BOOT_CONTENDER", 200'002, contender)), side));
    const auto book = router->address_book();
    EXPECT_TRUE(std::any_of(book.begin(), book.end(), [](const router::AddressBookEntry& entry) {
        return entry.hostname.view() == "BOOT_CONTENDER" && entry.requested_address == 42;
    }));
    ad.owner_hash = 77;
    ad.birth_ms = 200'003;
    const Packet contested_restart = unwrap(discovery::build_discovery_address("BOOT_PEER", 200'003, ad));
    memory_admission::set_probe(small_restart_probe);
    EXPECT_TRUE(is_memory_pressure(router->rx_from_side(contested_restart, side)));
}

}  // namespace
}  // namespace memory_pressure
#endif
