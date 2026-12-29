// Port of tests/compact_packet_store.rs, the inline tests of
// src/packet_store.rs (shared_address_tests), src/shared_bytes.rs
// (scoped_inspection_tests) and src/small_payload.rs
// (queue_parking_tests, inline_view_safety).
//
// Not here: tests/compact_packet_no_alloc.rs (counts global allocations;
// the port's store/pin/compact paths contain no allocation by
// construction). `router_raw_queue_uses_arena_and_dispatches_after_default_replacement`
// and the ignored ten-minute codec soak are in
// tests/integration/compact_packet_store_test.cpp.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE

#include <atomic>
#include <barrier>
#include <thread>
#include <vector>

#include "memory_admission.hpp"
#include "sedsnet.h"
#include "packet.hpp"
#include "packet_store.hpp"
#include "shared_bytes.hpp"
#include "small_payload.hpp"

using namespace sedsnet;
using namespace sedsnet::packet_store;

namespace {

std::shared_ptr<PacketStore> mk(size_t capacity, size_t handles, size_t movable) {
    auto r = PacketStore::make(capacity, handles, movable);
    if (r.is_err()) std::abort();
    return std::move(r).value();
}
std::vector<uint8_t> fill(size_t n, uint8_t v) { return std::vector<uint8_t>(n, v); }
StoredBytes put(const std::shared_ptr<PacketStore>& s, const std::vector<uint8_t>& v) {
    auto r = s->store(v);
    if (r.is_err()) std::abort();
    return std::move(r).value();
}
bool same(std::span<const uint8_t> a, const std::vector<uint8_t>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
}

}  // namespace

TEST(PacketStore, CompactionPreservesPinnedAndSharedHandles) {
    auto store = mk(100, 10, SIZE_MAX);
    std::optional<StoredBytes> a = put(store, fill(20, 1));
    std::optional<StoredBytes> b = put(store, fill(20, 2));
    std::optional<StoredBytes> c = put(store, fill(20, 3));
    std::optional<StoredBytes> d = put(store, fill(20, 4));
    std::optional<StoredBytes> shared = *c;
    std::optional<PinnedBytes> pin = b->pin().value();
    const uint8_t* address = pin->data();
    a.reset();
    d.reset();
    store->compact();
    EXPECT_EQ(pin->data(), address);
    EXPECT_TRUE(same(pin->as_slice(), fill(20, 2)));
    pin.reset();
    store->compact();
    EXPECT_TRUE(same(shared->pin().value().as_slice(), fill(20, 3)));
    std::optional<StoredBytes> e = put(store, fill(50, 5));
    EXPECT_TRUE(same(e->pin().value().as_slice(), fill(50, 5)));
    EXPECT_GT(store->stats().moves, 0u);
    c.reset();
    shared.reset();
    b.reset();
    e.reset();
    EXPECT_EQ(store->stats().live_bytes, 0u);
}

TEST(PacketStore, LargeBuffersAreBarriersAndExhaustionDoesNotCorrupt) {
    auto store = mk(100, 8, 20);
    std::optional<StoredBytes> a = put(store, fill(20, 1));
    std::optional<StoredBytes> b = put(store, fill(40, 2));
    StoredBytes c = put(store, fill(20, 3));
    const uint8_t* address = b->pin().value().data();
    a.reset();
    store->compact();
    EXPECT_EQ(b->pin().value().data(), address);
    EXPECT_TRUE(store->store(fill(30, 9)).is_err());
    EXPECT_TRUE(same(c.pin().value().as_slice(), fill(20, 3)));
    EXPECT_EQ(store->stats().rejected, 1u);
    b.reset();
    StoredBytes d = put(store, fill(70, 4));
    EXPECT_EQ(d.len(), 70u);
}

TEST(PacketStore, HandleTableAndRangesAreBounded) {
    auto store = mk(64, 1, 64);
    std::optional<StoredBytes> h = put(store, {1, 2, 3, 4});
    EXPECT_TRUE(store->store(std::vector<uint8_t>{5}).is_err());
    uint8_t out[2] = {};
    ASSERT_TRUE(h->read_range(1, out));
    EXPECT_EQ(out[0], 2);
    EXPECT_EQ(out[1], 3);
    EXPECT_TRUE(h->read_range(SIZE_MAX, out).is_err());
    StoredBytes empty = put(store, {});
    EXPECT_TRUE(empty.pin().value().is_empty());
    h.reset();
    EXPECT_TRUE(store->store(std::vector<uint8_t>{5}).is_ok());
}

TEST(PacketStore, PinsSurviveConcurrentCompactionAndDefaultReplacement) {
    auto store = mk(256, 16, 256);
    StoredBytes h = put(store, fill(40, 7));
    PinnedBytes pin = h.pin().value();
    auto other = store;
    std::thread thread([other] {
        for (int i = 0; i < 1000; ++i) {
            StoredBytes x = put(other, fill(20, 3));
            other->compact();
        }
    });
    for (int i = 0; i < 1000; ++i) ASSERT_TRUE(same(pin.as_slice(), fill(40, 7)));
    thread.join();
    EXPECT_TRUE(same(pin.as_slice(), fill(40, 7)));
}

TEST(PacketStore, AllocationCompactsAutomaticallyAfterPinsAreReleased) {
    auto store = mk(64, 8, 64);
    std::optional<StoredBytes> a = put(store, fill(16, 1));
    std::optional<StoredBytes> b = put(store, fill(16, 2));
    std::optional<StoredBytes> c = put(store, fill(16, 3));
    StoredBytes d = put(store, fill(16, 4));
    std::optional<PinnedBytes> pin = b->pin().value();
    a.reset();
    c.reset();
    EXPECT_TRUE(store->store(fill(28, 5)).is_err());
    EXPECT_TRUE(same(pin->as_slice(), fill(16, 2)));
    pin.reset();
    StoredBytes e = put(store, fill(28, 5));
    EXPECT_TRUE(same(d.pin().value().as_slice(), fill(16, 4)));
    EXPECT_TRUE(same(e.pin().value().as_slice(), fill(28, 5)));
    EXPECT_GT(store->stats().moves, 0u);
}

TEST(PacketStore, RandomizedReuseCompactionAndPinningPreserveEveryLivePayload) {
    auto store = mk(1024, 32, 100);
    std::vector<std::pair<StoredBytes, std::vector<uint8_t>>> live;
    uint32_t rng = 7;
    for (int i = 0; i < 3000; ++i) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        if (rng % 3 == 0 && !live.empty()) {
            size_t index = rng % live.size();
            std::swap(live[index], live.back());  // swap_remove
            live.pop_back();
        } else {
            size_t len = 1 + rng % 120;
            auto expected = fill(len, static_cast<uint8_t>(rng));
            auto h = store->store(expected);
            if (h.is_ok()) live.emplace_back(std::move(h).value(), expected);
        }
        if (rng % 5 == 0) store->compact();
        for (const auto& [h, expected] : live) {
            PinnedBytes pin = h.pin().value();
            store->compact();
            ASSERT_TRUE(same(pin.as_slice(), expected));
        }
    }
    live.clear();
    EXPECT_EQ(store->stats().live_bytes, 0u);
    EXPECT_EQ(store->stats().live_handles, 0u);
}

TEST(PacketStore, SharedOwnersUseOneArenaAllocation) {
    auto store = mk(256, 8, 256);
    std::optional<SharedSlice<uint8_t>> original = SharedSlice<uint8_t>::from_vector(fill(100, 7));
    std::optional<StoredBytes> a = store->store_shared(*original).value();
    std::optional<StoredBytes> b = store->store_shared(*original).value();
    EXPECT_EQ(store->stats().live_handles, 1u);
    EXPECT_EQ(store->stats().live_bytes, 100u);
    original.reset();
    std::optional<PinnedBytes> pin = a->pin().value();
    a.reset();
    store->compact();
    EXPECT_TRUE(same(b->pin().value().as_slice(), fill(100, 7)));
    pin.reset();
    b.reset();
    EXPECT_EQ(store->stats().live_bytes, 0u);
}

TEST(PacketStore, ConcurrentSharedParkingCoalescesAtomically) {
    auto store = mk(4096, 16, 4096);
    SharedSlice<uint8_t> source = SharedSlice<uint8_t>::from_vector(fill(1000, 5));
    std::barrier sync(4);
    std::vector<std::optional<StoredBytes>> handles(4);
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&, i] {
            sync.arrive_and_wait();
            handles[i] = store->store_shared(source).value();
        });
    }
    for (auto& w : workers) w.join();
    EXPECT_EQ(store->stats().live_handles, 1u);
    EXPECT_EQ(store->stats().live_bytes, 1000u);
    for (auto& h : handles) EXPECT_TRUE(same(h->pin().value().as_slice(), fill(1000, 5)));
    handles.clear();
    EXPECT_EQ(store->stats().live_bytes, 0u);
}

// ---- packet_store.rs shared_address_tests ----

TEST(PacketStore, ArenaPressureDoesNotPreventRetainedWorkFromDraining) {
    auto store = mk(16, 1, 16);
    std::optional<StoredBytes> queued = put(store, fill(16, 7));
    auto background = store->store(fill(16, 8));
    ASSERT_TRUE(background.is_err());
    Result<void> as_void = Err(background.error());
    EXPECT_TRUE(memory_admission::allow_drain(std::move(as_void)).is_ok());
    EXPECT_TRUE(same(queued->pin().value().as_slice(), fill(16, 7)));
    queued.reset();
    EXPECT_TRUE(store->store(fill(16, 8)).is_ok());
}

TEST(PacketStore, ReusedSourceAddressCannotAliasDifferentContent) {
    auto store = mk(256, 8, 256);
    std::optional<SharedSlice<uint8_t>> first = SharedSlice<uint8_t>::from_vector(fill(80, 1));
    StoredBytes a = store->store_shared(*first).value();
    first.reset();
    SharedSlice<uint8_t> second = SharedSlice<uint8_t>::from_vector(fill(80, 2));
    // Model allocator address reuse deterministically.
    store->state().lock()->slots[*a.slot()].source = reinterpret_cast<uintptr_t>(second.data());
    StoredBytes b = store->store_shared(second).value();
    EXPECT_TRUE(same(a.pin().value().as_slice(), fill(80, 1)));
    EXPECT_TRUE(same(b.pin().value().as_slice(), fill(80, 2)));
    EXPECT_EQ(store->stats().live_handles, 2u);
}

// ---- shared_bytes.rs scoped_inspection_tests ----

TEST(PacketStore, QueueInspectionReleasesItsPinAndPreservesExistingConsumerPins) {
    auto store = mk(64, 4, SIZE_MAX);
    auto bytes = shared_bytes::SharedBytes::managed(ParkedPayload(put(store, fill(32, 7))));
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
    for (int i = 0; i < 32; ++i) {
        auto v = shared_bytes::with_slice(bytes, [&](std::span<const uint8_t> view) {
            EXPECT_EQ(store->stats().pinned_bytes, 32u);
            return view[0];
        });
        EXPECT_EQ(v.value(), 7);
        EXPECT_EQ(store->stats().pinned_bytes, 0u);
    }
    auto consumer = bytes.as_slice();
    ASSERT_TRUE(shared_bytes::with_slice(bytes, [&](std::span<const uint8_t> view) {
        EXPECT_TRUE(std::equal(view.begin(), view.end(), consumer.begin(), consumer.end()));
        return 0;
    }));
    EXPECT_EQ(store->stats().pinned_bytes, 32u);
    EXPECT_TRUE(same(consumer, fill(32, 7)));
}

TEST(PacketStore, ArenaAwareEqualityAndOwnership) {
    auto store = mk(256, 8, SIZE_MAX);
    auto a = shared_bytes::SharedBytes::managed(ParkedPayload(put(store, fill(40, 3))));
    auto b = a;  // clone: same slot
    auto c = shared_bytes::convert<shared_bytes::SharedBytes>(SharedSlice<uint8_t>::from_vector(fill(40, 3)));
    EXPECT_TRUE(shared_bytes::same_owner(a, b));
    EXPECT_FALSE(shared_bytes::same_owner(a, c));
    EXPECT_TRUE(shared_bytes::equal_bytes(a, c).value());
    auto d = shared_bytes::convert<shared_bytes::SharedBytes>(SharedSlice<uint8_t>::from_vector(fill(40, 4)));
    EXPECT_FALSE(shared_bytes::equal_bytes(c, d).value());
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
}

// ---- small_payload.rs ----

TEST(PacketStore, QueueParkingKeepsOwnedHeapWhenArenaCannotFit) {
    for (auto [capacity, handles, hold] : {std::tuple<size_t, size_t, bool>{16, 2, false}, {256, 1, true}}) {
        auto store = mk(capacity, handles, 512);
        std::optional<StoredBytes> held;
        if (hold) held = put(store, fill(128, 9));
        SharedSlice<uint8_t> bytes = SharedSlice<uint8_t>::from_vector(fill(80, 7));
        const uint8_t* pointer = bytes.data();
        auto payload = SmallPayload<16>::heap_variant(bytes);
        ASSERT_TRUE(payload.park_for_queue_in_store(store));
        EXPECT_EQ(payload.kind(), SmallPayload<16>::Kind::Heap);
        EXPECT_EQ(payload.as_slice().data(), pointer) << "fallback must retain the existing allocation";
        EXPECT_TRUE(same(payload.as_slice(), fill(80, 7)));
        if (held) EXPECT_TRUE(same(held->pin().value().as_slice(), fill(128, 9)));
    }
}

TEST(PacketStore, LargeInlineConfigurationSpillsLengthsNotRepresentableByU8) {
    auto payload = SmallPayload<512>::make(fill(256, 9));
    EXPECT_TRUE(same(payload.as_slice(), fill(256, 9)));
    EXPECT_FALSE(payload.is_inline());
}

TEST(PacketStore, PacketParksInDefaultStoreAndReleasesPin) {
    auto store = mk(4096, 16, 4096);
    set_default_store(store);
    const DataEndpoint eps[1] = {DataEndpoint::TELEMETRY_ERROR};
    Packet p = Packet::make(DataType::TELEMETRY_ERROR, eps, "PARK", 1, SharedSlice<uint8_t>::from_vector(fill(200, 'A'))).value();
    const size_t heap_cost = p.queue_byte_cost_saturated();
    ASSERT_TRUE(p.park_for_queue());
    EXPECT_EQ(store->stats().live_bytes, 200u);
    // canonical_managed_cost_reads_metadata_without_pin_or_arena_change:
    // a managed payload costs its length, read without pinning.
    auto before = store->stats();
    EXPECT_EQ(p.queue_byte_cost_saturated(), heap_cost - 2 * sizeof(void*));
    EXPECT_EQ(store->stats(), before);
    EXPECT_TRUE(same(p.payload(), fill(200, 'A')));
    EXPECT_EQ(store->stats().pinned_bytes, 200u);
    ASSERT_TRUE(p.park_for_queue());
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
    set_default_store(nullptr);
}

TEST(PacketStore, CAbiConfigureCompactAndStats) {
    SedsPacketStoreStats stats{};
    EXPECT_EQ(seds_packet_store_configure(0, 0, 0), 0);
    EXPECT_EQ(seds_packet_store_stats(&stats), -14);
    EXPECT_EQ(seds_packet_store_stats(nullptr), -10);
    EXPECT_EQ(seds_packet_store_configure(1024, 0, 1024), -14);
    EXPECT_EQ(seds_packet_store_configure(1024, 4, 1024), 0);
    seds_packet_store_compact();
    ASSERT_EQ(seds_packet_store_stats(&stats), 0);
    EXPECT_EQ(stats.capacity, 1024u);
    EXPECT_EQ(stats.largest_gap, 1024u);
    EXPECT_EQ(stats.reserved_bytes, 1024u + 4 * RUST_SLOT_BYTES);
    EXPECT_EQ(seds_packet_store_configure(0, 0, 0), 0);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION

TEST(PacketStoreCodec, CompressionSavesTotalBytesAndDecodesOnlyIntersectingChunks) {
    auto store = mk(8192, 16, 8192);
    auto codec = PacketCodec::make(128, SIZE_MAX).value();
    std::vector<uint8_t> data(2048);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i / 128);
    std::vector<uint8_t> encoded(2048);
    StoredBytes h = codec.store(store, data, encoded).value();
    EXPECT_TRUE(h.is_compressed());
    EXPECT_LT(h.stored_len(), h.len());
    size_t occupied = store->stats().live_bytes;
    uint8_t field[12];
    uint8_t scratch[128];
    ASSERT_TRUE(codec.read_range(h, 124, field, scratch));
    EXPECT_TRUE(std::equal(field, field + 12, data.begin() + 124));
    EXPECT_EQ(codec.decoded_chunks(), 2u);
    EXPECT_EQ(store->stats().live_bytes, occupied);
    EXPECT_TRUE(h.pin().is_err());
    // Incompressible tiny values cannot amortize headers. No expansion is stored.
    StoredBytes plain = codec.store(store, std::vector<uint8_t>{1, 9, 8, 7, 6, 5, 4, 3}, encoded).value();
    EXPECT_FALSE(plain.is_compressed());
    EXPECT_EQ(plain.stored_len(), 8u);
    EXPECT_TRUE(codec.read_range(h, 0, field, std::span<uint8_t>()).is_err());
    uint8_t tail[4];
    ASSERT_TRUE(codec.read_range(h, 2044, tail, scratch));
    for (uint8_t t : tail) EXPECT_EQ(t, 15);
}

TEST(PacketStoreCodec, CodecRequiresAnExplicitWorkspaceBudget) {
    EXPECT_TRUE(PacketCodec::make(128, 0).is_err());
    auto codec = PacketCodec::make(128, SIZE_MAX).value();
    size_t workspace = codec.workspace_bytes();
    auto store = mk(4096, 8, 4096);
    std::vector<uint8_t> encode(1024);
    uint8_t decode[128];
    for (int byte = 0; byte < 16; ++byte) {
        auto data = fill(1024, static_cast<uint8_t>(byte));
        StoredBytes h = codec.store(store, data, encode).value();
        uint8_t field[4];
        ASSERT_TRUE(codec.read_range(h, 80, field, decode));
        for (uint8_t f : field) EXPECT_EQ(f, byte);
        EXPECT_EQ(codec.workspace_bytes(), workspace);
    }
}

TEST(PacketStoreCodec, ConsumingPacketReleasesOriginalPayloadAndReadsAFieldWithoutACache) {
    auto store = mk(8192, 32, 8192);
    SharedSlice<uint8_t> original = SharedSlice<uint8_t>::from_vector(fill(4096, 'A'));
    const DataEndpoint eps[1] = {DataEndpoint::TELEMETRY_ERROR};
    Packet packet = Packet::make(DataType::TELEMETRY_ERROR, eps, "FIELD", 123, original).value();
    auto codec = PacketCodec::make(128, SIZE_MAX).value();
    std::vector<uint8_t> encoded(4096);
    std::optional<packet::StoredPacket> stored = std::move(packet).into_stored_compressed(store, codec, encoded).value();
    EXPECT_EQ(stored->sender(), "FIELD");
    EXPECT_TRUE(stored->payload_is_compressed());
    size_t occupied = store->stats().live_bytes;
    uint8_t field[4];
    uint8_t scratch[128];
    ASSERT_TRUE(stored->read_payload_range_with_codec(codec, 900, field, scratch));
    for (uint8_t f : field) EXPECT_EQ(f, 'A');
    EXPECT_EQ(store->stats().live_bytes, occupied);
    EXPECT_LT(occupied, 4096u);
    stored.reset();
    EXPECT_EQ(store->stats().live_bytes, 0u);
}

TEST(PacketStoreCodec, BoundedCodecBudgetAndChunkScratchCoverLargeMixedPackets) {
    auto required = PacketCodec::memory_requirements(128).value();
    EXPECT_EQ(required.decode_scratch_bytes, 128u);
    EXPECT_LT(required.encode_scratch_bytes, 256u);
    EXPECT_TRUE(PacketCodec::memory_requirements(0).is_err());
    EXPECT_TRUE(PacketCodec::make(128, required.workspace_bytes - 1).is_err());
    EXPECT_TRUE(BoundedPacketCodec::make(128, required.total_bytes - 1).is_err());
    auto codec = BoundedPacketCodec::make(128, required.total_bytes).value();
    EXPECT_EQ(codec.reserved_bytes(), required.total_bytes);
    auto store = mk(16384, 8, 16384);
    std::vector<uint8_t> data(8192);
    uint32_t state = 0x98765432u;
    for (size_t i = 0; i < data.size(); ++i) {
        if (i / 128 % 2 == 0) {
            data[i] = static_cast<uint8_t>(i / 128);
        } else {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            data[i] = static_cast<uint8_t>(state);
        }
    }
    StoredBytes h = codec.store(store, data).value();
    EXPECT_TRUE(h.is_compressed());
    EXPECT_LT(h.stored_len(), data.size());
    size_t live = store->stats().live_bytes;
    uint8_t field[12];
    ASSERT_TRUE(codec.read_range(h, 124, field));
    EXPECT_TRUE(std::equal(field, field + 12, data.begin() + 124));
    EXPECT_EQ(codec.decoded_chunks(), 1u);
    for (size_t offset = 0; offset < data.size(); offset += 12) {
        size_t n = std::min<size_t>(12, data.size() - offset);
        ASSERT_TRUE(codec.read_range(h, offset, std::span<uint8_t>(field, n)));
        ASSERT_TRUE(std::equal(field, field + n, data.begin() + static_cast<long>(offset)));
    }
    EXPECT_EQ(store->stats().live_bytes, live);
    EXPECT_EQ(codec.reserved_bytes(), required.total_bytes);
    EXPECT_TRUE(codec.read_range(h, SIZE_MAX, field).is_err());
}

TEST(PacketStoreCodec, BoundedPacketConversionReleasesOriginalAndHasNoDecodeCache) {
    auto memory = PacketCodec::memory_requirements(128).value();
    auto codec = BoundedPacketCodec::make(128, memory.total_bytes).value();
    auto store = mk(8192, 8, 8192);
    const DataEndpoint eps[1] = {DataEndpoint::TELEMETRY_ERROR};
    Packet packet =
        Packet::make(DataType::TELEMETRY_ERROR, eps, "BOUNDED", 123, SharedSlice<uint8_t>::from_vector(fill(4096, 'A'))).value();
    std::optional<packet::StoredPacket> stored = std::move(packet).into_stored_bounded(store, codec).value();
    size_t occupied = store->stats().live_bytes;
    EXPECT_TRUE(stored->payload_is_compressed());
    uint8_t field[12];
    ASSERT_TRUE(stored->read_payload_range_bounded(codec, 124, field));
    for (uint8_t f : field) EXPECT_EQ(f, 'A');
    EXPECT_EQ(codec.decoded_chunks(), 2u);
    EXPECT_EQ(codec.reserved_bytes(), memory.total_bytes);
    EXPECT_EQ(store->stats().live_bytes, occupied);
    stored.reset();
    EXPECT_EQ(store->stats().live_bytes, 0u);
}

#endif  // SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION

#endif  // SEDSNET_FEATURE_COMPACT_PACKET_STORE
