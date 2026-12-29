// Wire-format unit tests ported from upstream:
// - src/wire_format/envelope/envelope_memo_tests.rs
// - src/packet/accounting_cost_equivalence.rs (byte costs and identities
//   also checked against values printed by upstream for the same packets)
// - src/crc32.rs `frames_built_and_verified_through_the_hook_interoperate_with_software`
// - src/tests/zstd_frame_golden.rs
// - src/tests/compression_memory_tests.rs
//
// src/tests/crc_once.rs drives a Router bridge, so it lives with the router
// suites: tests/router/rx_crc_once_test.cpp.
#include <gtest/gtest.h>
#include <zstd.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "crc32.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "packet_store.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"
#include "zstd_codec.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::wire_format;

std::vector<uint8_t> vec(std::span<const uint8_t> s) { return {s.begin(), s.end()}; }

// ===========================================================================
// envelope_memo_tests.rs
// ===========================================================================

DataEndpoint memo_endpoint(const char* name) {
    if (auto ep = DataEndpoint::try_named(name)) return *ep;
    return config::register_endpoint_with_description(name, "memo test endpoint", false).value();
}

TelemetryEnvelope owned(std::span<const uint8_t> bytes) {
    return peek_routing_envelope_unchecked(bytes).value().into_owned();
}

TEST(WireFormatEnvelopeMemo, MemoizedEnvelopesMatchUncachedParses) {
    test::ensure_common_test_schema();
    const float vals[] = {1.0f, 2.0f, 3.0f};
    DataEndpoint eps[] = {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")};
    Packet pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 1'234).value();
    SharedSlice<uint8_t> first = pack_packet(pkt);
    std::vector<uint8_t> copy = vec(first);
    TelemetryEnvelope uncached = [&] {
        auto data = admitted_data(first).value();
        FrameHeader header = parse_frame_header(data).value();
        StaticEnvelope derived = static_envelope(data, header).value();
        EXPECT_TRUE(!derived.schema_endpoints.has_value() && !derived.wire_shape.has_value());
        return routing_parts(data).value().first.into_owned();
    }();
    EXPECT_EQ(owned(first), uncached);
    EXPECT_EQ(owned(first), uncached) << "second parse is a memo hit";
    EXPECT_EQ(owned(copy), uncached) << "content, not buffer identity, is the key";
    RoutingFrameInfo info = peek_routing_frame_info_unchecked(copy).value();
    EXPECT_EQ(info.envelope.into_owned(), uncached);
    EXPECT_EQ(packet_id_from_wire(copy).value(), pkt.packet_id());
    // A different timestamp shares the static header (and its memo).
    SharedSlice<uint8_t> later = pack_packet(Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 1'235).value());
    EXPECT_EQ(owned(later).timestamp_ms, 1'235u);
    EXPECT_EQ(owned(first).timestamp_ms, 1'234u);
}

// Std only, as upstream: sender names come from the hosted wire address book
// (embedded builds report `@addr:N`) and the hosted registry supports removal.
#if SEDSNET_FEATURE_STD
TEST(WireFormatEnvelopeMemo, SchemaChangesRetireMemoizedEnvelopes) {
    test::ensure_common_test_schema();
    const float vals[] = {4.0f, 5.0f, 6.0f};
    DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    Packet pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 9'876).value();
    SharedSlice<uint8_t> bytes = pack_packet(pkt);
    auto full = admitted_data(bytes).value();
    auto data = full.first(parse_frame_header(full).value().static_end);
    std::optional<uint32_t> before;
    for (int i = 0; i < 1000 && !before; ++i) {
        (void)owned(bytes);
        uint32_t generation = config::schema_generation();
        if (envelope_memo_lookup(data, generation)) before = generation;
    }
    ASSERT_TRUE(before.has_value()) << "parse was memoized";
    DataType id(0x7a11);
    (void)config::remove_data_type(id);
    DataEndpoint ep[] = {memo_endpoint("MEMO_TEST_ENDPOINT")};
    ASSERT_TRUE(config::register_data_type_id_with_description(
                    id, "MEMO_TEST_TYPE", "memo test type",
                    MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), ep, ReliableMode::None, 1)
                    .is_ok());
    uint32_t after = config::schema_generation();
    EXPECT_GE(static_cast<uint32_t>(after - *before), 1u) << "registration advances the schema generation";
    EXPECT_FALSE(envelope_memo_lookup(data, after).has_value()) << "a stale entry was reused";
    EXPECT_EQ(owned(bytes).timestamp_ms, 9'876u);
    uint32_t removed = config::schema_generation();
    EXPECT_TRUE(config::remove_data_type(id).value());
    EXPECT_NE(config::schema_generation(), removed) << "removal advances it too";
}
#endif

// ===========================================================================
// accounting_cost_equivalence.rs
// ===========================================================================

Packet cost_packet(const std::vector<uint8_t>& bytes) {
    DataEndpoint eps[] = {DataEndpoint(900002)};
    return Packet::new_with_wire_contract(DataType(900001), eps, "cost-source", 12345, 71,
                                          SharedSlice<uint8_t>::from_vector(bytes),
                                          MessageElement::Static(bytes.size(), MessageDataType::UInt8,
                                                                 MessageClass::Data),
                                          SharedSlice<uint64_t>())
        .value();
}

TEST(PacketAccounting, CanonicalPacketCostPreservesActualInlineHeapFormulaAndWire) {
    std::vector<size_t> lengths{0, 1, config::STACK_PAYLOAD_SIZE, config::STACK_PAYLOAD_SIZE + 1, 1024};
    std::sort(lengths.begin(), lengths.end());
    lengths.erase(std::unique(lengths.begin(), lengths.end()), lengths.end());
    for (size_t len : lengths) {
        std::vector<uint8_t> bytes(len, 0x5a);
        Packet p = cost_packet(bytes);
        auto identity = std::make_pair(p.packet_id(), p.timestamp());
        SharedSlice<uint8_t> wire = pack_packet(p);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        size_t payload_cost = p.payload_storage().is_inline() ? len : len + 2 * sizeof(void*);
#else
        size_t payload_cost =
            p.payload_storage().is_inline() ? len : len + config::STANDARD_SMALL_PAYLOAD_BYTES;
#endif
        size_t expected =
            packet::PACKET_STRUCT_BYTES + p.sender().size() + p.endpoints().size() * sizeof(DataEndpoint) + payload_cost;
        EXPECT_EQ(p.queue_byte_cost_saturated(), expected) << len;
        EXPECT_EQ(p.byte_cost(), expected);
        EXPECT_EQ(std::make_pair(p.packet_id(), p.timestamp()), identity);
        EXPECT_EQ(vec(p.payload()), bytes);
        EXPECT_EQ(vec(pack_packet(p)), vec(wire));
    }
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
// Upstream assigns `p.payload = Managed(ParkedPayload::new(store.store(&bytes)))`
// to the private field; here the packet parks its payload in the same kind
// of store (the default store, which is what `park_for_queue` uses), which
// leaves the packet in that state.
TEST(PacketAccounting, CanonicalManagedCostReadsMetadataWithoutPinOrArenaChange) {
    std::vector<uint8_t> bytes(257, 0x6b);
    Packet p = cost_packet(bytes);
    auto identity = std::make_pair(p.packet_id(), p.timestamp());
    SharedSlice<uint8_t> wire = pack_packet(p);
    auto store = packet_store::PacketStore::make(4096, 16, 16).value();
    packet_store::set_default_store(store);
    ASSERT_TRUE(p.park_for_queue());
    packet_store::set_default_store(nullptr);
    auto before = store->stats();
    EXPECT_EQ(before.pinned_bytes, 0u);
    size_t expected =
        packet::PACKET_STRUCT_BYTES + p.sender().size() + p.endpoints().size() * sizeof(DataEndpoint) + bytes.size();
    EXPECT_EQ(p.queue_byte_cost_saturated(), expected);
    EXPECT_EQ(p.byte_cost(), expected);
    EXPECT_EQ(store->stats(), before) << "cost must not pin/decode/allocate payload views";
    EXPECT_EQ(std::make_pair(p.packet_id(), p.timestamp()), identity);
    EXPECT_EQ(vec(pack_packet(p)), vec(wire));
}
#endif

// Values printed by upstream (64-bit host, default MAX_STACK_PAYLOAD = 64).
TEST(PacketAccounting, CostsIdsAndFramePrefixesMatchUpstream) {
    if (sizeof(void*) != 8 || config::STACK_PAYLOAD_SIZE != 64) GTEST_SKIP() << "64-bit default layout only";
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    GTEST_SKIP() << "values printed by a default (non-compact-store) upstream build";
#endif
    EXPECT_EQ(packet::PACKET_STRUCT_BYTES, 160u);
    EXPECT_EQ(config::STANDARD_SMALL_PAYLOAD_BYTES, 72u);
    struct Row {
        size_t len;
        size_t cost;
        uint64_t id;
        const char* prefix;
    };
    const Row rows[] = {
        {0, 175, 8060686728219576023ULL, "2ca1f736fd86f9cb0ca2f73603024200b960470000471a1e60"},
        {1, 176, 4060075551513071856ULL, "2ca1f736fd86f9cb0ca2f73603024201b9604700005afa961317"},
        {32, 207, 3861064096464117805ULL, "2ca1f736fd86f9cb0ca2f73603024220b9604700005a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a"},
        {63, 238, 5471669109405745331ULL, "2ca1f736fd86f9cb0ca2f7360302423fb9604700005a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a"},
        {64, 239, 11910635307039620881ULL, "2ca1f736fd86f9cb0ca2f73603024240b9604700005a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a"},
        {65, 312, 3302934791019370990ULL, "2ca1f736fd86f9cb0ca2f73603024241b9604700005a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a"},
        {128, 375, 16433051916242192444ULL, "2da1f736fd86f9cb0ca2f7360402428001b960800147000028b52ffd2080450000105a5a01003b05"},
        {1024, 1271, 14695310729857260970ULL, "2da1f736fd86f9cb0ca2f7360402428008b960800847000028b52ffd6000034d0000105a5a0100fb"},
    };
    for (const Row& row : rows) {
        Packet p = cost_packet(std::vector<uint8_t>(row.len, 0x5a));
        EXPECT_EQ(p.queue_byte_cost_saturated(), row.cost) << row.len;
        EXPECT_EQ(p.packet_id(), row.id) << row.len;
        SharedSlice<uint8_t> wire = pack_packet(p);
        EXPECT_EQ(test::hex(wire.span().first(std::min<size_t>(40, wire.size()))), row.prefix) << row.len;
    }
}

// ===========================================================================
// crc32.rs: frames_built_and_verified_through_the_hook_interoperate_with_software
// ===========================================================================

thread_local size_t g_hook_calls = 0;

uint32_t reference(uint32_t crc, const uint8_t* data, size_t len) {
    uint32_t state = ~crc;
    for (size_t i = 0; i < len; ++i) {
        state ^= data[i];
        for (int k = 0; k < 8; ++k) state = (state >> 1) ^ (0xEDB88320u & (0u - (state & 1u)));
    }
    return ~state;
}

uint32_t reference_hook(uint32_t crc, const uint8_t* data, size_t len) {
    ++g_hook_calls;
    return reference(crc, len == 0 ? nullptr : data, len);
}

TEST(Crc32Hook, FramesBuiltAndVerifiedThroughTheHookInteroperateWithSoftware) {
    test::ensure_common_test_schema();
    DataType ty = *DataType::try_named("BATTERY_STATUS");
    DataEndpoint eps[] = {*DataEndpoint::try_named("SD_CARD")};
    Packet packet = Packet::make(ty, eps, "VB", 1234, SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(8, 7))).value();
    SharedSlice<uint8_t> soft = pack_packet(packet);
    crc32::set_crc32_fn(reference_hook);
    size_t before = g_hook_calls;
    SharedSlice<uint8_t> hooked = pack_packet(packet);
    EXPECT_EQ(vec(soft), vec(hooked));
    EXPECT_TRUE(peek_frame_info(soft).is_ok());
    std::vector<uint8_t> bad = vec(soft);
    bad[3] ^= 0x40;
    EXPECT_TRUE(peek_frame_info(bad).is_err());
    EXPECT_GE(g_hook_calls, before + 3);
    crc32::set_crc32_fn(nullptr);
    EXPECT_TRUE(peek_frame_info(hooked).is_ok());
}

// ===========================================================================
// zstd_frame_golden.rs
// ===========================================================================

constexpr uint64_t GOLDEN_FRAMES_FNV1A = 0xbfd93d78ad37443cULL;

std::vector<std::vector<uint8_t>> corpus() {
    uint64_t state = 0x2545f4914f6cdd1dULL;
    auto next = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    std::vector<std::vector<uint8_t>> inputs;
    for (size_t len : {1, 2, 3, 5, 6, 7, 8, 9, 16, 29, 30, 31, 64, 100, 128, 255, 512, 1024, 4096, 8192, 65'536,
                       200'000, 300'001}) {
        std::vector<uint8_t> telemetry;
        telemetry.reserve(len + 4);
        int32_t sample = 1000;
        while (telemetry.size() < len) {
            sample += static_cast<int32_t>(next() % 7) - 3;
            uint8_t b[4];
            write_le<int32_t>(sample, b);
            telemetry.insert(telemetry.end(), b, b + 4);
        }
        telemetry.resize(len);
        inputs.push_back(std::move(telemetry));
        static const char text[] = "FLIGHT_STATE,ASCENT,";
        std::vector<uint8_t> rep;
        for (size_t i = 0; i < len; ++i) rep.push_back(static_cast<uint8_t>(text[i % (sizeof(text) - 1)]));
        inputs.push_back(std::move(rep));
        std::vector<uint8_t> random;
        for (size_t i = 0; i < len; ++i) random.push_back(static_cast<uint8_t>(next()));
        inputs.push_back(std::move(random));
    }
    return inputs;
}

void fnv1a(uint64_t& hash, std::span<const uint8_t> bytes) {
    for (uint8_t b : bytes) {
        hash ^= b;
        hash *= 0x00000100000001b3ULL;
    }
}

TEST(ZstdFrameGolden, LevelOneFramesMatchGoldenDigestAndRoundtrip) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto& input : corpus()) {
        std::vector<uint8_t> frame(ZSTD_compressBound(input.size()));
        auto written = zstd_codec::compress(input, frame, 1);
        ASSERT_TRUE(written.has_value()) << "compress " << input.size();
        frame.resize(*written);
        uint8_t len_le[8];
        write_le<uint64_t>(input.size(), len_le);
        fnv1a(hash, len_le);
        fnv1a(hash, frame);
        std::vector<uint8_t> output(input.size());
        auto read = zstd_codec::decompress(frame, output);
        ASSERT_TRUE(read.has_value());
        EXPECT_EQ(*read, input.size());
        EXPECT_EQ(output, input);
    }
    EXPECT_EQ(hash, GOLDEN_FRAMES_FNV1A) << "level-1 zstd frames changed: " << std::hex << hash;
}

TEST(ZstdFrameGolden, LinkedZstdIsAVerifiedRelease) {
    unsigned v = ZSTD_versionNumber();
    EXPECT_TRUE(v == 10507 || v == 10600) << "unverified zstd " << v;
}

TEST(ZstdFrameGolden, ReferenceZstd157FramesDecode) {
    std::string fixture = test::read_file(test::data_path("zstd-1.5.7-reference-frames.bin"));
    ASSERT_FALSE(fixture.empty());
    std::span<const uint8_t> frames(reinterpret_cast<const uint8_t*>(fixture.data()), fixture.size());
    auto inputs = corpus();
    for (size_t index = 0; index < inputs.size(); ++index) {
        const auto& input = inputs[index];
        if (!(input.size() <= 8192 || index % 3 == 1)) continue;
        for (int level = 0; level < 2; ++level) {
            size_t size = ZSTD_findFrameCompressedSize(frames.data(), frames.size());
            ASSERT_FALSE(ZSTD_isError(size)) << "frame size";
            auto frame = frames.first(size);
            frames = frames.subspan(size);
            std::vector<uint8_t> output(input.size());
            auto read = zstd_codec::decompress(frame, output);
            ASSERT_TRUE(read.has_value()) << "decompress " << input.size();
            EXPECT_EQ(*read, input.size());
            EXPECT_EQ(output, input);
        }
    }
    EXPECT_TRUE(frames.empty()) << frames.size() << " unread fixture bytes";
}

// ===========================================================================
// compression_memory_tests.rs
// ===========================================================================

Packet make_message_packet(const std::vector<uint8_t>& payload, uint64_t ts) {
    test::ensure_common_test_schema();
    static DataType ty = [] {
        DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
        return config::register_data_type_with_description(
                   "COMPRESSION_MEMORY_DATA", "",
                   MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps, ReliableMode::None, 50)
            .value();
    }();
    DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    return Packet::make(ty, eps, "CMP_NODE", ts, SharedSlice<uint8_t>::from_vector(payload)).value();
}

TEST(CompressionMemory, CompressiblePayloadSetsCompressedFlagAndRoundtrips) {
    std::vector<uint8_t> payload(4096, 0);
    Packet pkt = make_message_packet(payload, 11);
    SharedSlice<uint8_t> wire = pack_packet(pkt);
    EXPECT_EQ(wire[0] & FLAG_COMPRESSED_PAYLOAD, FLAG_COMPRESSED_PAYLOAD);
    EXPECT_EQ(vec(unpack_packet(wire).value().payload()), payload);
}

TEST(CompressionMemory, BelowThresholdPayloadStaysUncompressedAndRoundtrips) {
    std::string s = "small-msg";
    std::vector<uint8_t> payload(s.begin(), s.end());
    Packet pkt = make_message_packet(payload, 22);
    SharedSlice<uint8_t> wire = pack_packet(pkt);
    EXPECT_EQ(wire[0] & FLAG_COMPRESSED_PAYLOAD, 0);
    EXPECT_EQ(vec(unpack_packet(wire).value().payload()), payload);
}

TEST(CompressionMemory, MixedPayloadWorkloadRoundtripsWithoutFailures) {
    for (uint64_t i = 0; i < 1500; ++i) {
        std::vector<uint8_t> payload;
        if (i % 2 == 0) {
            payload.assign(192, 'Z');
        } else {
            for (uint16_t j = 0; j < 192; ++j) {
                payload.push_back(static_cast<uint8_t>(32 + (static_cast<uint8_t>(static_cast<uint16_t>(i) + j) % 95)));
            }
        }
        Packet pkt = make_message_packet(payload, i);
        SharedSlice<uint8_t> wire = pack_packet(pkt);
        auto decoded = unpack_packet(wire);
        ASSERT_TRUE(decoded.is_ok()) << i;
        ASSERT_EQ(vec(decoded.value().payload()), payload) << i;
    }
}

}  // namespace
