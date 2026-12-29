// Port of the upstream side_transport tests: src/side_transport/
// {chunk_slot,expiry_chunk_cache,incremental_chunk_cache,streamed_chunk,
// template_codec,template_storage}_tests.rs and the parts of
// src/tests/chunk_assembly_memory_tests.rs that do not need the router's
// SideTransportState (its rx_chunks map and byte counter are modelled with a
// std::map and a size_t here).
#include <gtest/gtest.h>

#include <atomic>
#include <map>

#include "memory_admission.hpp"
#include "side_transport.hpp"
#include "side_transport/assembly.hpp"
#include "side_transport/frame.hpp"
#include "side_transport/template.hpp"
#include "side_transport/tx_progress.hpp"
#include "side_transport_test_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::side_transport;
using sedsnet::test::Bytes;

using Chunks = std::map<uint32_t, SideChunkAssembly>;

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

SharedSlice<uint8_t> filled(size_t n, uint8_t v) { return test::shared(Bytes(n, v)); }

/// The upstream `#[cfg(test)] insert`: `insert_with` at the assembly's own
/// clock, unwrapped.
void insert(SideChunkAssembly& a, uint16_t index, SharedSlice<uint8_t> bytes) {
    ASSERT_TRUE(a.insert_with(index, a.last_seen_ms, [&] { return bytes; }).is_ok());
}

SideChunkAssembly assembly(uint16_t total, uint64_t last_seen_ms = 0) {
    SideChunkAssembly a;
    a.total = total;
    a.last_seen_ms = last_seen_ms;
    return a;
}

size_t sum_cost(const Chunks& chunks) {
    size_t s = 0;
    for (const auto& [id, a] : chunks) s += a.byte_cost();
    return s;
}

// ---------------------------------------------------------- chunk_slot_tests

TEST(SideTransportChunkSlot, FortyReorderedFragmentsReuseOneBoundedDescriptorBuffer) {
    auto a = assembly(40, 42);
    size_t cost = 0;
    for (int index = 39; index >= 0; --index) {
        auto added = a.insert_with(static_cast<uint16_t>(index), 0, [&] { return filled(84, static_cast<uint8_t>(index)); });
        ASSERT_TRUE(added.is_ok());
        cost += added.value();
        EXPECT_EQ(a.received.capacity(), 40u);
        EXPECT_EQ(a.byte_cost(), cost);
        auto dup = a.insert_with(static_cast<uint16_t>(index), 0, []() -> SharedSlice<uint8_t> {
            ADD_FAILURE() << "duplicate allocated";
            return {};
        });
        EXPECT_EQ(dup.value(), 0u);
    }
    EXPECT_EQ(a.received_len(), 40u);
    auto bytes = std::move(a).assemble();
    ASSERT_TRUE(bytes.is_ok());
    ASSERT_EQ(bytes.value().size(), 40u * 84);
    for (size_t i = 0; i < bytes.value().size(); ++i) EXPECT_EQ(bytes.value()[i], i / 84);
}

TEST(SideTransportChunkSlot, OnlyNewlyAcceptedFragmentsExtendAssemblyLifetime) {
    auto a = assembly(2, 10);
    ASSERT_TRUE(a.insert_with(0, 100, [] { return filled(1, 1); }).is_ok());
    EXPECT_EQ(a.last_seen_ms, 100u);
    EXPECT_EQ(a.insert_with(0, 1800, []() -> SharedSlice<uint8_t> {
                   ADD_FAILURE() << "duplicate allocated";
                   return {};
               }).value(),
              0u);
    EXPECT_TRUE(a.insert_with(2, 1900, []() -> SharedSlice<uint8_t> {
                     ADD_FAILURE() << "invalid allocated";
                     return {};
                 }).is_err());
    EXPECT_EQ(a.last_seen_ms, 100u);
    Chunks chunks;
    chunks.emplace(1, a);
    size_t buffered = chunks.at(1).byte_cost();
    // A repeated fragment cannot extend the original two-second expiry.
    SideChunkAssembly::expire(chunks, buffered, 2101);
    EXPECT_TRUE(chunks.empty());
    EXPECT_EQ(buffered, 0u);
}

bool deny(size_t, size_t) { return false; }

TEST(SideTransportChunkSlot, DescriptorAdmissionPrecedesPayloadAllocationAndInvalidIndicesAreRejected) {
    auto a = assembly(40, 42);
    ProbeReset reset;
    memory_admission::set_probe(deny);
    EXPECT_TRUE(a.insert_with(0, 1000, []() -> SharedSlice<uint8_t> {
                     ADD_FAILURE() << "unadmitted descriptors allocated payload";
                     return {};
                 }).is_err());
    EXPECT_TRUE(a.received.empty());
    EXPECT_EQ(a.received_len(), 0u);
    EXPECT_EQ(a.last_seen_ms, 42u);
    EXPECT_TRUE(a.insert_with(40, 0, []() -> SharedSlice<uint8_t> {
                     ADD_FAILURE() << "invalid index allocated payload";
                     return {};
                 }).is_err());
}

// ---------------------------------------------------- expiry_chunk_cache_tests

std::pair<Chunks, size_t> fixture(std::initializer_list<std::tuple<uint32_t, uint64_t, size_t>> entries) {
    Chunks chunks;
    size_t buffered = 0;
    for (auto [id, last_seen_ms, length] : entries) {
        auto a = assembly(2, last_seen_ms);
        buffered += a.insert_with(0, last_seen_ms, [&] { return filled(length, static_cast<uint8_t>(id)); }).value();
        chunks.emplace(id, std::move(a));
    }
    return {std::move(chunks), buffered};
}

TEST(SideTransportExpiryChunkCache, ChunkExpiryKeepsExactBoundaryAndFutureClockEntries) {
    auto [chunks, buffered] = fixture({{1, 0, 3}, {2, 2000, 4}, {3, UINT64_MAX, 5}, {4, 1, 1}});
    size_t original = buffered;
    EXPECT_EQ(SideChunkAssembly::expire(chunks, buffered, 2000), 0u);
    EXPECT_EQ(buffered, original);
    EXPECT_EQ(SideChunkAssembly::expire(chunks, buffered, 2001), 1u);
    EXPECT_EQ(buffered, original - 51 - SideChunkAssembly::descriptor_bytes(2));
    EXPECT_FALSE(chunks.contains(1));
    EXPECT_EQ(SideChunkAssembly::expire(chunks, buffered, 2001), 0u);
    EXPECT_EQ(SideChunkAssembly::expire(chunks, buffered, 0), 0u);
    EXPECT_EQ(SideChunkAssembly::expire(chunks, buffered, 4001), 2u);
    ASSERT_EQ(chunks.size(), 1u);
    EXPECT_EQ(chunks.begin()->first, 3u);
    EXPECT_EQ(buffered, 53 + SideChunkAssembly::descriptor_bytes(2));
}

TEST(SideTransportExpiryChunkCache, ChunkExpiryMatchesRetentionModelForEveryFourEntrySubset) {
    const uint32_t ids[] = {0, 1, 7, UINT32_MAX};
    for (uint32_t expired_mask = 0; expired_mask < 16; ++expired_mask) {
        Chunks chunks;
        size_t buffered = 0;
        for (size_t index = 0; index < 4; ++index) {
            uint64_t seen = (expired_mask & (1u << index)) ? 0 : 1001;
            auto a = assembly(2, seen);
            buffered += a.insert_with(0, seen, [&] { return filled(1 + index * 112, static_cast<uint8_t>(ids[index])); }).value();
            chunks.emplace(ids[index], std::move(a));
        }
        Chunks expected;
        for (const auto& [id, a] : chunks)
            if ((3001 > a.last_seen_ms ? 3001 - a.last_seen_ms : 0) <= 2000) expected.emplace(id, a);
        size_t expected_bytes = sum_cost(expected);
        EXPECT_EQ(SideChunkAssembly::expire(chunks, buffered, 3001), static_cast<uint32_t>(__builtin_popcount(expired_mask)));
        EXPECT_EQ(chunks, expected);
        EXPECT_EQ(buffered, expected_bytes);
    }
}

TEST(SideTransportExpiryChunkCache, ChunkExpiryReleasesFullCostAfterSmallPayloadCacheSaturates) {
    auto [chunks, buffered] = fixture({{1, 0, 80000}, {2, 2001, 20}});
    EXPECT_EQ(chunks.at(1).received_len(), 1u);
    EXPECT_EQ(buffered, 80048 + 68 + 2 * SideChunkAssembly::descriptor_bytes(2));
    EXPECT_EQ(SideChunkAssembly::expire(chunks, buffered, 2001), 1u);
    EXPECT_EQ(buffered, 68 + SideChunkAssembly::descriptor_bytes(2));
    ASSERT_EQ(chunks.size(), 1u);
    EXPECT_EQ(chunks.begin()->first, 2u);
}

// ------------------------------------------------ incremental_chunk_cache_tests

TEST(SideTransportIncrementalChunkCache, LargeAssembliesKeepExactCostAfterSmallCacheSaturates) {
    auto a = assembly(2);
    EXPECT_EQ(a.insert_with(0, 0, [] { return filled(60000, 3); }).value(), 60048 + SideChunkAssembly::descriptor_bytes(2));
    EXPECT_EQ(a.insert_with(1, 0, [] { return filled(20000, 7); }).value(), 20048u);
    EXPECT_EQ(a.received_len(), 2u);
    EXPECT_EQ(a.byte_cost(), 80096 + SideChunkAssembly::descriptor_bytes(2));
    auto out = std::move(a).assemble().value();
    ASSERT_EQ(out.size(), 80000u);
    for (size_t i = 0; i < 60000; ++i) ASSERT_EQ(out[i], 3);
    for (size_t i = 60000; i < 80000; ++i) ASSERT_EQ(out[i], 7);
}

TEST(SideTransportIncrementalChunkCache, DuplicateDoesNotAllocateOrChangeCachedCost) {
    auto a = assembly(2);
    ASSERT_TRUE(a.insert_with(0, 0, [] { return filled(112, 9); }).is_ok());
    EXPECT_EQ(a.insert_with(0, 0, []() -> SharedSlice<uint8_t> {
                   ADD_FAILURE() << "duplicate called payload factory";
                   return {};
               }).value(),
              0u);
    EXPECT_EQ(a.byte_cost(), 160 + SideChunkAssembly::descriptor_bytes(2));
}

// ---------------------------------------------------------- streamed_chunk_tests

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
TEST(SideTransportStreamedChunk, CursorHistoryClassificationNeverWeakensARetainedOwner) {
    SideTxProgress progress;
    EXPECT_EQ(progress.begin(1, 0, false).value(), 0u);
    progress.finish(1, 1, 0, Result<void>(TelemetryError::Io("busy")));
    EXPECT_FALSE(progress.blocks_latest());
    EXPECT_EQ(progress.begin(1, 1, true).value(), 1u);
    EXPECT_TRUE(progress.blocks_latest());
    EXPECT_EQ(progress.begin(1, 2, false).value(), 1u);
    EXPECT_TRUE(progress.blocks_latest()) << "matching keys cannot weaken history protection";
    progress.finish(1, 2, 2, Ok());
    EXPECT_FALSE(progress.blocks_latest());
}
#endif

std::atomic<bool> ALLOW{true};
std::atomic<size_t> LARGEST{0};
bool probe(size_t, size_t largest) {
    LARGEST.store(largest);
    return ALLOW.load();
}

TEST(SideTransportStreamedChunk, LazyChunksRecheckFragmentationAndResumeWithoutSkipping) {
    const uint8_t gb[] = {'G', 'B'};
    SharedBytes source = shared_bytes::convert<SharedBytes>(filled(3000, 0x55));
    auto expected_frames = SideTransportFrames::split(source, 1024, gb).value();
    std::vector<Bytes> expected;
    while (auto f = expected_frames.next()) expected.push_back(f->to_vec());
    auto frames = SideTransportFrames::split(source, 1024, gb).value();
    std::vector<Bytes> actual;
    size_t next = 0;
    ALLOW.store(true);
    memory_admission::set_probe(probe);
    ProbeReset reset;
    auto result = frames.send_resuming(next, [&](std::span<const uint8_t> bytes) -> Result<void> {
        actual.emplace_back(bytes.begin(), bytes.end());
        // Retained TX data leaves only small holes before the next chunk.
        ALLOW.store(false);
        return Ok();
    });
    ASSERT_TRUE(result.is_err());
    EXPECT_TRUE(result.error().is(TelemetryError::Kind::Io, "memory pressure"));
    EXPECT_EQ(next, 1u);
    EXPECT_EQ(actual.size(), 1u);
    EXPECT_EQ(LARGEST.load(), 1056u);
    ALLOW.store(true);
    ASSERT_TRUE(frames
                    .send_resuming(next,
                                   [&](std::span<const uint8_t> bytes) -> Result<void> {
                                       actual.emplace_back(bytes.begin(), bytes.end());
                                       return Ok();
                                   })
                    .is_ok());
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(next, expected.size());
}

TEST(SideTransportStreamedChunk, ChunkPositionRoundTripsAndStaysAsShortAsTwoFields) {
    std::vector<uint32_t> totals;
    for (uint32_t t = 1; t <= 300; ++t) totals.push_back(t);
    for (uint32_t t : {1000u, 16384u, 40000u, 65535u}) totals.push_back(t);
    for (uint32_t total : totals) {
        for (uint32_t index = 0; index < total; ++index) {
            if (!(index < 4 || index + 4 > total || index % 97 == 0)) continue;
            uint64_t position = chunk_position(static_cast<uint16_t>(index), static_cast<uint16_t>(total));
            auto decoded = decode_chunk_position(position);
            ASSERT_TRUE(decoded);
            EXPECT_EQ(decoded->first, index);
            EXPECT_EQ(decoded->second, total);
            // At most one byte longer than separate fields, and never longer
            // below 23171 chunks.
            size_t separate = uleb128_len(index) + uleb128_len(total);
            EXPECT_LE(uleb128_len(position), separate + (total > 23170 ? 1 : 0));
        }
    }
    EXPECT_EQ(uleb128_len(chunk_position(14, 15)), 1u);
    EXPECT_FALSE(decode_chunk_position(chunk_position(UINT16_MAX - 1, UINT16_MAX) + 1));
    // Every chunk fits the frame, including multi-byte positions.
    const std::pair<size_t, size_t> cases[] = {{1, 12}, {3000, 1024}, {2000, 64}, {100000, 64}, {1053, 192}};
    for (auto [len, max] : cases) {
        auto [budget, total] = chunk_layout(len, max).value();
        size_t longest = SIDE_TRANSPORT_CHUNK_FIXED_BYTES + uleb128_len(chunk_position(static_cast<uint16_t>(total - 1), total));
        EXPECT_LE(budget + longest, max) << len << " " << max;
        EXPECT_EQ(size_t(total), (len + budget - 1) / budget);
    }
    auto layout = chunk_layout(1053, 192).value();
    EXPECT_EQ(layout.first, 184u);
    EXPECT_EQ(layout.second, 6u);
    EXPECT_TRUE(chunk_layout(10, SIDE_TRANSPORT_CHUNK_OVERHEAD).is_err());
}

TEST(SideTransportStreamedChunk, StreamedChunksMatchCanonicalFrameAndStopOnCallbackError) {
    Bytes payload;
    for (int i = 0; i < 3600; ++i) payload.push_back(static_cast<uint8_t>(i % 251));
    auto made = Packet::make(DataType::DISCOVERY_SCHEMA, std::span<const DataEndpoint>(&DataEndpoint::DISCOVERY, 1), "GB",
                             UINT64_MAX, test::shared(payload));
    ASSERT_TRUE(made.is_ok());
    const Packet& packet = made.value();
    auto raw = wire_format::pack_packet(packet);
    const uint8_t gb[] = {'G', 'B'};
    for (size_t max_bytes : {32, 128, 1024, 4096}) {
        auto split = SideTransportFrames::split(shared_bytes::convert<SharedBytes>(raw), max_bytes, gb).value();
        std::vector<Bytes> expected;
        while (auto f = split.next()) expected.push_back(f->to_vec());
        std::vector<Bytes> actual;
        size_t next = 0;
        ASSERT_TRUE(send_packet_chunks(packet, max_bytes, gb, next, [&](std::span<const uint8_t> c) -> Result<void> {
                        actual.emplace_back(c.begin(), c.end());
                        return Ok();
                    }).is_ok());
        EXPECT_EQ(actual, expected) << max_bytes;
    }
    int calls = 0;
    size_t next = 0;
    auto result = send_packet_chunks(packet, 32, gb, next, [&](std::span<const uint8_t>) -> Result<void> {
        calls += 1;
        return Err(TelemetryError::Io("test stop"));
    });
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(calls, 1);
}

// ---------------------------------------------------------- template_codec_tests

#if SEDSNET_FEATURE_STD
SharedSlice<uint8_t> codec_frame(uint64_t ts, uint16_t nonce, const Bytes& payload) {
    test::ensure_common_test_schema();
    auto ep = message_meta(DataType::TIME_SYNC_ANNOUNCE).endpoints[0];
    auto pkt = Packet::make(DataType::TIME_SYNC_ANNOUNCE, std::span<const DataEndpoint>(&ep, 1), "CODEC", ts,
                            test::shared(payload));
    if (pkt.is_err()) std::abort();
    return wire_format::pack_packet(std::move(pkt).value().with_nonce(nonce).with_time_epoch(2));
}

Bytes compact(std::span<const uint8_t> raw, uint32_t id, uint8_t generation, uint64_t base) {
    auto parts = extract_side_header_template_view(raw).value();
    auto head = compact_frame_head(parts, id, generation, base);
    return frame_with_crc_from_parts({head.as_slice(), parts.payload}).to_vec();
}

Result<Bytes> rebuild(const SideHeaderTemplate& tmpl, const Bytes& bytes, uint64_t base) {
    SEDS_TRY(check_frame_crc(bytes));
    SEDS_TRY_ASSIGN(auto idgen, template_id_and_gen(bytes));
    SEDS_TRY_ASSIGN(auto frame, reconstruct_side_compact_frame(tmpl, bytes, std::get<2>(idgen), base));
    return frame.to_vec();
}

TEST(SideTransportTemplateCodec, FullFramesRoundTripAndEveryByteIsChecked) {
    auto raw = codec_frame(1795000000000ull, 300, Bytes(16, 7));
    Bytes full = encode_full_frame(raw.span(), 3, 5, -40).to_vec();
    EXPECT_EQ(full.size(), raw.size() + 3) << "kind, one-byte id/generation, one-byte base delta";
    // Any hop can check the frame alone.
    EXPECT_TRUE(check_frame_crc(full).is_ok());
    auto back = decode_full_frame(full).value();
    EXPECT_EQ(std::get<0>(back), 3u);
    EXPECT_EQ(std::get<1>(back), 5u);
    EXPECT_EQ(std::get<2>(back), -40);
    EXPECT_EQ(std::get<3>(back), raw);
    for (size_t at = 0; at < full.size(); ++at) {
        for (int bit = 0; bit < 8; ++bit) {
            Bytes bad = full;
            bad[at] ^= static_cast<uint8_t>(1u << bit);
            EXPECT_TRUE(decode_full_frame(bad).is_err()) << "corruption at " << at << "." << bit << " accepted";
        }
    }
}

TEST(SideTransportTemplateCodec, CompactFramesRebuildExactlyAndDamageIsDetected) {
    const uint64_t base = 1795000000000ull;
    auto first = codec_frame(base, 300, Bytes(16, 7));
    auto tmpl = extract_side_header_template(first.span()).value().template_;
    const std::tuple<uint64_t, uint16_t, uint8_t> cases[] = {{base + 100, 301, 8}, {base - 5, 302, 9}, {base, 1, 0}};
    for (auto [ts, nonce, fill] : cases) {
        auto raw = codec_frame(ts, nonce, Bytes(16, fill));
        Bytes bytes = compact(raw.span(), 1, 6, base);
        EXPECT_LE(bytes.size(), 1u + 1 + 3 + 3 + 16 + 4);
        EXPECT_EQ(side_frame_kind(bytes), std::optional<uint8_t>(SIDE_TRANSPORT_KIND_COMPACT));
        EXPECT_EQ(template_id_and_gen(bytes).value(), std::make_tuple(uint32_t{1}, uint8_t{6}, size_t{2}));
        EXPECT_EQ(rebuild(tmpl, bytes, base).value(), raw.to_vec());
        for (size_t at = 0; at < bytes.size(); ++at) {
            for (int bit = 0; bit < 8; ++bit) {
                Bytes bad = bytes;
                bad[at] ^= static_cast<uint8_t>(1u << bit);
                EXPECT_TRUE(check_frame_crc(bad).is_err()) << "corruption at " << at << "." << bit << " accepted";
            }
        }
    }
    // Ids above 15 or generations wrap within the field.
    auto raw = codec_frame(base, 7, Bytes(16, 1));
    Bytes bytes = compact(raw.span(), 300, 7, base);
    EXPECT_EQ(std::get<0>(template_id_and_gen(bytes).value()), 300u);
    EXPECT_EQ(std::get<1>(template_id_and_gen(bytes).value()), 7u);
    EXPECT_EQ(unpack_template_base(pack_template_base(base, 5)), std::make_pair(base, uint8_t{5}));
}
#endif

// -------------------------------------------------------- template_storage_tests

TEST(SideTransportTemplateStorage, ImmutableTemplateMetadataStaysSmallInBothPacketStoreModes) {
    // Upstream: size_of::<SideHeaderTemplate>() <= size_of::<Arc<[u8]>>() + 24.
    // The C++ header handle is a shared_ptr plus a length.
    EXPECT_LE(sizeof(SideHeaderTemplate), sizeof(SharedSlice<uint8_t>) + 24);
}

TEST(SideTransportTemplateStorage, ClonesShareTheHeader) {
    const uint8_t header[] = {1, 2, 3, 9, 8};
    SideHeaderTemplateView view{77, 5, header};
    auto owned = std::make_optional(view.into_owned());
    SideHeaderTemplate clone = *owned;
    EXPECT_TRUE(owned->header_.ptr_eq(clone.header_));
    owned.reset();
    EXPECT_EQ(Bytes(clone.header().begin(), clone.header().end()), Bytes(std::begin(header), std::end(header)));
    EXPECT_EQ(clone.hash, 77u);
    EXPECT_EQ(clone.base_flags, 5u);
}

// ------------------------------------------- chunk_assembly_memory_tests (part)

TEST(SideTransportChunkAssemblyMemory, FullChunkBudgetReclaimsOtherPartialTransfersBeforeActiveSchema) {
    Chunks chunks;
    for (uint32_t id = 1; id <= 4; ++id) {
        auto a = assembly(28, id);
        for (uint16_t index = 0; index < 23; ++index) insert(a, index, filled(112, static_cast<uint8_t>(id)));
        chunks.emplace(id, std::move(a));
    }
    insert(chunks.at(1), 23, filled(56, 1));
    size_t buffered = sum_cost(chunks);
    ASSERT_TRUE(SideChunkAssembly::make_room(chunks, buffered, 4, 23, 28, 112, 16384).is_ok());
    EXPECT_FALSE(chunks.contains(1));
    EXPECT_EQ(chunks.at(4).received_len(), 23u);
    for (uint16_t index = 23; index < 28; ++index) {
        buffered = sum_cost(chunks);
        ASSERT_TRUE(SideChunkAssembly::make_room(chunks, buffered, 4, index, 28, 112, 16384).is_ok());
        insert(chunks.at(4), index, filled(112, 4));
    }
    auto done = SideChunkAssembly::remove(chunks, buffered, 4);
    ASSERT_TRUE(done);
    EXPECT_EQ(std::move(*done).assemble().value(), Bytes(28 * 112, 4));
    size_t held = 0;
    for (const auto& [id, a] : chunks)
        for (const auto& p : a.received)
            if (p) held += p->size() + 64;
    EXPECT_LE(held, 16384u);
}

TEST(SideTransportChunkAssemblyMemory, DuplicateChunkKeepsPartialTransfersButOversizeTransferIsRejected) {
    Chunks chunks;
    auto a = assembly(2);
    insert(a, 0, filled(112, 1));
    chunks.emplace(1, a);
    chunks.emplace(2, a);
    size_t buffered = sum_cost(chunks);
    ASSERT_TRUE(SideChunkAssembly::make_room(chunks, buffered, 1, 0, 2, 112, 352).is_ok());
    EXPECT_EQ(chunks.size(), 2u);
    buffered = sum_cost(chunks);
    EXPECT_TRUE(SideChunkAssembly::make_room(chunks, buffered, 1, 1, 2, 400, 352).is_err());
    EXPECT_FALSE(chunks.contains(1));
    EXPECT_TRUE(chunks.contains(2));
}

TEST(SideTransportChunkAssemblyMemory, SchemaSizedReassemblyAllocatesExactlyAndPreservesOrder) {
    Bytes payload;
    for (int i = 0; i < 3652; ++i) payload.push_back(static_cast<uint8_t>(i % 251));
    auto a = assembly(static_cast<uint16_t>((payload.size() + 55) / 56));
    for (int index = static_cast<int>(a.total) - 1; index >= 0; --index) {
        size_t start = size_t(index) * 56;
        size_t end = std::min(start + 56, payload.size());
        insert(a, static_cast<uint16_t>(index), test::shared(std::span<const uint8_t>(payload.data() + start, end - start)));
    }
    EXPECT_EQ(a.received_len(), size_t(a.total));
    auto out = std::move(a).assemble().value();
    EXPECT_EQ(out, payload);
    EXPECT_EQ(out.capacity(), payload.size()) << "do not double discovery reassembly capacity";
}

TEST(SideTransportChunkAssemblyMemory, IncompleteOrNoncontiguousChunksAreRejected) {
    auto a = assembly(2);
    insert(a, 0, filled(1, 1));
    EXPECT_TRUE(SideChunkAssembly(a).assemble().is_err());
    EXPECT_TRUE(a.insert_with(2, 0, [] { return filled(1, 2); }).is_err());
    EXPECT_TRUE(std::move(a).assemble().is_err());
}

// ---------------------------------------------------------- extra coverage

TEST(SideTransport, FrameKindsAndHelpers) {
    const uint8_t compact_kinds[] = {0x70, 0x71, 0x72, 0x73};
    for (uint8_t k : compact_kinds)
        EXPECT_EQ(side_frame_kind(std::span<const uint8_t>(&k, 1)), std::optional<uint8_t>(SIDE_TRANSPORT_KIND_COMPACT));
    const uint8_t canonical = 0x20;
    EXPECT_FALSE(side_frame_kind(std::span<const uint8_t>(&canonical, 1)));
    EXPECT_FALSE(side_frame_kind({}));
    const uint8_t bundle = 0x62;
    EXPECT_EQ(side_frame_kind(std::span<const uint8_t>(&bundle, 1)), std::optional<uint8_t>(0x62));
    for (int64_t v : {int64_t{0}, int64_t{-1}, int64_t{1}, INT64_MIN, INT64_MAX}) EXPECT_EQ(unzigzag(zigzag(v)), v);
    EXPECT_EQ(zigzag(-1), 1u);
    EXPECT_EQ(zigzag(1), 2u);
    // The transfer id is never zero.
    EXPECT_EQ(chunk_transfer_id(0), (std::array<uint8_t, 2>{1, 0}));
}

TEST(SideTransport, HandBuiltChunkFramesParse) {
    const uint8_t payload[] = {1, 2, 3};
    auto frame = test::test_chunk_frame(0xBEEF, 2, 5, payload);
    auto parsed = test::test_parse_chunk_frame(frame);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(std::get<0>(*parsed), 0xBEEFu);
    EXPECT_EQ(std::get<1>(*parsed), 2u);
    EXPECT_EQ(std::get<2>(*parsed), 5u);
    EXPECT_EQ(Bytes(std::get<3>(*parsed).begin(), std::get<3>(*parsed).end()), Bytes({1, 2, 3}));
    EXPECT_TRUE(checked_chunk_body(frame).is_ok());
    frame[4] ^= 1;
    EXPECT_TRUE(checked_chunk_body(frame).error().is(TelemetryError::Kind::Unpack, "side chunk crc32 mismatch"));
}

TEST(SideTransport, TxProgressSlotsSaturateAndExpire) {
    SideTxProgress progress;
    for (uint64_t key = 1; key <= 4; ++key) EXPECT_EQ(progress.begin(key, 0, false).value(), 0u);
    auto full = progress.begin(5, 0, false);
    ASSERT_TRUE(full.is_err());
    EXPECT_TRUE(full.error().is(TelemetryError::Kind::Io, "side chunk progress saturated"));
    // An Io error with progress keeps the cursor; any other result clears it.
    progress.finish(1, 3, 100, Result<void>(TelemetryError::Io("busy")));
    EXPECT_EQ(progress.begin(1, 100, false).value(), 3u);
    progress.finish(2, 3, 100, Result<void>(TelemetryError::BadArg()));
    EXPECT_EQ(progress.begin(2, 100, false).value(), 0u);
    // Cursors idle for more than two seconds are dropped.
    EXPECT_EQ(progress.begin(6, 2101, false).value(), 0u);
}

}  // namespace
