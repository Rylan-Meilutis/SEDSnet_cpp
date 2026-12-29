// Wire-level checks derived from upstream tests/relay_wire_compatibility.rs,
// tests/wire_overhead_report.rs, tests/decoded_payload_memory.rs and
// tests/packet_packing_memory.rs. The faithful ports of the first two are
// tests/router/p2p_relay_wire_compatibility_test.cpp
// (`public_relay_preserves_legacy_wire_and_canonical_identity`) and
// tests/integration/wire_overhead_report_test.cpp (`wire_overhead_table`);
// the tests here add byte-exact goldens of the same frames.
#include <gtest/gtest.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "memory_admission.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::wire_format;
using sedsnet::test::hex;
using sedsnet::test::unhex;

std::vector<uint8_t> to_vec(std::span<const uint8_t> b) { return std::vector<uint8_t>(b.begin(), b.end()); }

// --- tests/relay_wire_compatibility.rs ------------------------------------
//
// The unique canonical packets of tests/fixtures/relay-wire-c324.json
// (SEDSnet 10 canonical frames re-encoded from the c324 capture). Upstream
// feeds recorded relay transmissions through a Relay and checks that the
// sink re-packs exactly these bytes (ported in
// tests/router/p2p_relay_wire_compatibility_test.cpp); here: each frame
// decodes, keeps its recorded packet id / timestamp / source, and re-packs
// to the identical bytes.
struct RelayCanonical {
    uint64_t packet_id;
    uint64_t timestamp;
    const char* wire_hex;
};
const RelayCanonical kRelayCanonical[] = {
    {12761515441814073733ULL, 1000, "2863ccf5a1eb0b32e807b5350000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff1e9fd0c2"},
    {14806123372299672324ULL, 1010, "2863ccf5a1eb0b32f207f385020000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeffda824f89"},
    {916452591863528854ULL, 1000, "2863ccf5a1eb0b32e807896f0000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeffae1fb192"},
    {14568807200999496668ULL, 1010, "2863ccf5a1eb0b32f207c3010000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff34c0f3e1"},
    {11794407646579997995ULL, 1000, "2863ccf5a1eb0b32e807dbbc010000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff6782ee16"},
    {8349344992387256759ULL, 1010, "2863ccf5a1eb0b32f207d5d9010000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff509da7af"},
    {11101864015536222567ULL, 1000, "2863ccf5a1eb0b32e807cdcd010000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfefff0069469"},
    {8797454749232902802ULL, 1010, "2863ccf5a1eb0b32f207e7d8020000000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfefff7f2026b"},
};

void register_relay_fixture_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!DataEndpoint::try_from_u32(50)) {
            ASSERT_TRUE(config::register_endpoint_id_with_description(DataEndpoint(50), "LEGACY_INTEROP_SINK",
                                                                      "explicit application fixture", false)
                            .is_ok());
        }
        if (!DataType::try_from_u32(99)) {
            std::vector<DataEndpoint> eps{DataEndpoint(50)};
            ASSERT_TRUE(config::register_data_type_id_with_description(
                            DataType(99), "LEGACY_INTEROP_SAMPLES", "explicit application fixture",
                            MessageElement::Static(256, MessageDataType::UInt8, MessageClass::Data), eps,
                            ReliableMode::None, 37)
                            .is_ok());
        }
    });
}

TEST(RelayWireCompatibility, LegacyCanonicalFramesKeepBytesAndIdentity) {
    register_relay_fixture_schema();
    const uint32_t source = packet::sender_address_u32("WIRE_SOURCE");
    EXPECT_EQ(source, 3177741004u);  // upstream value
    for (const auto& row : kRelayCanonical) {
        auto wire = unhex(row.wire_hex);
        auto env = peek_envelope(wire);
        ASSERT_TRUE(env.is_ok()) << env.error().to_string();
        EXPECT_EQ(env.value().source_address, source);
        EXPECT_EQ(env.value().ty, DataType(99));
        EXPECT_EQ(env.value().timestamp_ms, row.timestamp);
        EXPECT_EQ(packet_id_from_wire(wire).value(), row.packet_id);
        auto pkt = unpack_packet(wire);
        ASSERT_TRUE(pkt.is_ok()) << pkt.error().to_string();
        EXPECT_EQ(pkt.value().packet_id(), row.packet_id);
        EXPECT_EQ(pkt.value().timestamp(), row.timestamp);
        EXPECT_EQ(pkt.value().data_size(), 256u);
        EXPECT_EQ(hex(pack_packet(pkt.value())), row.wire_hex) << row.packet_id;
        // Rebuilt from its parts under the WIRE_SOURCE name, too.
        auto rebuilt = Packet::new_with_nonce(DataType(99), pkt.value().endpoints(), "WIRE_SOURCE", row.timestamp,
                                              pkt.value().nonce(), SharedSlice<uint8_t>::copy_from(pkt.value().payload()));
        ASSERT_TRUE(rebuilt.is_ok());
        EXPECT_EQ(rebuilt.value().packet_id(), row.packet_id);
        EXPECT_EQ(hex(pack_packet(rebuilt.value())), row.wire_hex);
    }
}

// --- tests/wire_overhead_report.rs (canonical frames) ---------------------
//
// `canonical_rows()`, with the exact frames upstream 11.0.0 produces (from
// a scratch run of the same construction). The whole report, with the
// templated-link, discovery and compact-bundle rows, is ported in
// tests/integration/wire_overhead_report_test.cpp.
constexpr uint64_t NOW_MS = 1'795'000'000'000ull;

struct OverheadSchema {
    DataType vector;
    DataEndpoint sink;
    DataType command;
    DataEndpoint actuator;
};

const OverheadSchema& overhead_schema() {
    static OverheadSchema s = [] {
        OverheadSchema o{};
        o.sink = config::register_endpoint("OVERHEAD_TELEMETRY_SINK", false).value();
        o.actuator = config::register_endpoint("OVERHEAD_COMMAND_SINK", false).value();
        std::vector<DataEndpoint> sink{o.sink}, act{o.actuator};
        o.vector = config::register_data_type("OVERHEAD_VECTOR_F32X3",
                                              MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
                                              sink, ReliableMode::None, 0)
                       .value();
        o.command = config::register_data_type("OVERHEAD_COMMAND_U8X2",
                                               MessageElement::Static(2, MessageDataType::UInt8, MessageClass::Data),
                                               act, ReliableMode::Ordered, 0)
                        .value();
        return o;
    }();
    return s;
}

SharedSlice<uint8_t> words(std::initializer_list<uint64_t> values) {
    std::vector<uint8_t> out;
    for (uint64_t v : values) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    return SharedSlice<uint8_t>::from_vector(std::move(out));
}

TEST(WireOverheadReport, CanonicalFramesMatchUpstreamBytesAndBudgets) {
    const auto& s = overhead_schema();
    std::vector<uint8_t> payload;
    for (float f : {1.5f, -2.25f, 9.80665f}) {
        uint8_t b[4];
        write_le<float>(f, b);
        payload.insert(payload.end(), b, b + 4);
    }
    std::vector<DataEndpoint> sink{s.sink}, act{s.actuator}, ts{DataEndpoint::TIME_SYNC};
    auto v = Packet::make(s.vector, sink, "NODE_A", NOW_MS, SharedSlice<uint8_t>::from_vector(payload)).value().with_nonce(0).with_time_epoch(1);
    auto vf = pack_packet(v);
    EXPECT_EQ(hex(vf), "a0fbb8ac45e8dafee70301c593841180bcd9f29e3400000000c03f000010c00ae81c41838be693");
    EXPECT_EQ(v.packet_id(), 45573696746812000ull);
    EXPECT_LE(vf.size(), 39u) << "telemetry canonical frame grew";

    auto cmd = Packet::make(s.command, act, "NODE_B", NOW_MS, SharedSlice<uint8_t>::copy_from({1, 0})).value().with_nonce(0).with_time_epoch(1);
    EXPECT_EQ(hex(pack_packet_with_reliable(cmd, ReliableHeader{0, 42, 0})),
              "a29cb6bf268784e5da0d01d3b1961d80bcd9f29e34042a000001006c03330d");
    EXPECT_EQ(hex(pack_packet(cmd)), "a29cb6bf268784e5da0d01d3b1961d80bcd9f29e348000000100737af6b4");
    EXPECT_EQ(cmd.packet_id(), 12653954702451764602ull);
    EXPECT_EQ(hex(pack_reliable_ack("NODE_A", s.command, NOW_MS, 42)),
              "429cb6bf26e8dafee7030080bcd9f29e34092a036f9df2");

    auto timesync = [&](DataType ty, SharedSlice<uint8_t> p) {
        return Packet::make(ty, ts, "NODE_A", NOW_MS, std::move(p)).value().with_nonce(200).with_time_epoch(1);
    };
    auto announce = pack_packet(timesync(DataType::TIME_SYNC_ANNOUNCE, words({0x8000'0000'0001'0203ull, NOW_MS})));
    EXPECT_EQ(hex(announce), "8804e8dafee7030180bcd9f29e34c8010302010000000080005e56eea1010000797b1b7a");
    EXPECT_EQ(packet_id_from_wire(announce).value(), 16197650539565373241ull);
    EXPECT_EQ(hex(pack_packet(timesync(DataType::TIME_SYNC_REQUEST, words({17, 123'456})))),
              "8805e8dafee7030180bcd9f29e34c801110000000000000040e2010000000000626a95fa");
    EXPECT_EQ(hex(pack_packet(timesync(DataType::TIME_SYNC_RESPONSE,
                                       words({17, 123'456, (1ull << 63) | (NOW_MS * 1000 - 3),
                                              (5ull << 56) | (NOW_MS * 1000 - 900)})))),
              "8806e8dafee7030180bcd9f29e34c801110000000000000040e2010000000000fd2f5f018b6006807c2c5f018b6006058cc3f93a");
}

// --- tests/decoded_payload_memory.rs --------------------------------------
//
// Upstream also counts large allocations with a global allocator hook (zero
// before the refusal). Replacing the global allocator would affect every
// test in this shared binary, so only the observable contract is ported.
std::vector<uint8_t> xorshift_bytes(size_t len, uint32_t state) {
    std::vector<uint8_t> out(len);
    for (auto& b : out) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        b = static_cast<uint8_t>(state);
    }
    return out;
}

bool deny_large(size_t, size_t largest) { return largest < 1024; }

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

TEST(DecodedPayloadMemory, DecodedPayloadIsRefusedBeforeLargeAllocationAndCanRetry) {
    constexpr size_t PAYLOAD_LEN = 3600;
    std::vector<DataEndpoint> eps{DataEndpoint::DISCOVERY};
    for (const auto& payload : {xorshift_bytes(PAYLOAD_LEN, 42), std::vector<uint8_t>(PAYLOAD_LEN, 0)}) {
        auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, eps, "PEER", 1, SharedSlice<uint8_t>::copy_from(payload));
        ASSERT_TRUE(packet.is_ok());
        auto wire = pack_packet(packet.value());
        {
            ProbeReset reset;
            memory_admission::set_probe(&deny_large);
            auto rejected = unpack_packet(wire);
            ASSERT_TRUE(rejected.is_err());
            EXPECT_EQ(rejected.error(), TelemetryError::Io("memory pressure"));
        }
        auto back = unpack_packet(wire);
        ASSERT_TRUE(back.is_ok());
        EXPECT_EQ(to_vec(back.value().payload()), payload);
    }
}

// --- tests/packet_packing_memory.rs ---------------------------------------
//
// The allocation-count assertions (one frame-sized buffer) need a global
// allocator hook and are not ported; the chunking tests need the Router.
// The fixture properties and round trips are ported.
TEST(PacketPackingMemory, IncompressibleSchemaPayloadStaysRawAndRoundTrips) {
    std::vector<DataEndpoint> eps{DataEndpoint::DISCOVERY};
    for (uint32_t seed : {0x12345678u, 0x5a5a1234u}) {
        auto payload = xorshift_bytes(3600, seed);
        auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, eps, "GB", 1'790'705'000'000ull,
                                   SharedSlice<uint8_t>::copy_from(payload));
        ASSERT_TRUE(packet.is_ok());
        auto packed = pack_packet(packet.value());
        EXPECT_GT(packed.size(), payload.size()) << "fixture payload must be incompressible";
        EXPECT_EQ(packed.size(), packet_wire_size(packet.value()));
        EXPECT_EQ(to_vec(unpack_packet(packed).value().payload()), payload);
    }
}

TEST(PacketPackingMemory, IncompressibleUserPayloadStaysRawAndRoundTrips) {
    auto ep = config::register_endpoint_with_description("IDT_INCOMPRESSIBLE_PACK_SINK", "", false);
    ASSERT_TRUE(ep.is_ok());
    std::vector<DataEndpoint> eps{ep.value()};
    auto ty = config::register_data_type_with_description(
        "IDT_INCOMPRESSIBLE_PACK", "", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty.is_ok());
    auto payload = xorshift_bytes(3600, 0x77771234u);
    auto packet = Packet::make(ty.value(), eps, "GB", 1'790'705'000'000ull, SharedSlice<uint8_t>::copy_from(payload));
    ASSERT_TRUE(packet.is_ok());
    auto packed = pack_packet(packet.value());
    EXPECT_GT(packed.size(), payload.size()) << "fixture payload must be incompressible";
    EXPECT_EQ(packed[0] & FLAG_COMPRESSED_PAYLOAD, 0);
    EXPECT_EQ(packed.size(), packet_wire_size(packet.value()));
    EXPECT_EQ(to_vec(unpack_packet(packed).value().payload()), payload);
}

}  // namespace
