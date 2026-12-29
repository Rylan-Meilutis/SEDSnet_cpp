// Port of the packet / wire_format / config-only tests of upstream
// src/tests/mod.rs, src/tests/tests2.rs and src/tests/tests_extra.rs.
// Their router-, relay- and discovery-dependent tests are in
// tests/router/routing_tests_mod_test.cpp, routing_tests2_test.cpp and
// tx_tests_extra_test.cpp.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "config.hpp"
#include "config/tuning.hpp"
#include "error.hpp"
#include "lib.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
namespace wf = sedsnet::wire_format;

template <class T>
std::vector<T> vec_of(std::span<const T> s) {
    return std::vector<T>(s.begin(), s.end());
}

SharedSlice<uint8_t> bytes_of(const std::vector<uint8_t>& v) { return SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(v)); }

Packet gps(std::vector<float> vals, std::vector<DataEndpoint> eps, uint64_t ts) {
    auto r = Packet::from_f32_slice(DataType::named("GPS_DATA"), std::span<const float>(vals), eps, ts);
    EXPECT_TRUE(r.is_ok());
    return r.value();
}

std::vector<DataEndpoint> sd_radio() { return {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}; }

/// Upstream `test_payload_len_for` (src/tests/mod.rs).
size_t test_payload_len_for(DataType ty) {
    if (message_meta(ty).element.is_static()) return get_needed_message_size(ty);
    switch (get_data_type(ty)) {
        case MessageDataType::String:
            return config::STATIC_STRING_LENGTH;
        case MessageDataType::Binary:
            return config::STATIC_HEX_LENGTH;
        default: {
            size_t w = 0;
            switch (get_data_type(ty)) {
                case MessageDataType::UInt8:
                case MessageDataType::Int8:
                case MessageDataType::Bool:
                    w = 1;
                    break;
                case MessageDataType::UInt16:
                case MessageDataType::Int16:
                    w = 2;
                    break;
                case MessageDataType::UInt32:
                case MessageDataType::Int32:
                case MessageDataType::Float32:
                    w = 4;
                    break;
                case MessageDataType::UInt64:
                case MessageDataType::Int64:
                case MessageDataType::Float64:
                    w = 8;
                    break;
                case MessageDataType::UInt128:
                case MessageDataType::Int128:
                    w = 16;
                    break;
                case MessageDataType::String:
                case MessageDataType::Binary:
                    w = 1;
                    break;
                case MessageDataType::NoData:
                    w = 0;
                    break;
            }
            size_t elems = std::max<size_t>(get_message_meta(ty).element.into(), 1);
            return w * elems;
        }
    }
}

// ---------------------------------------------------------------------------
// src/tests/mod.rs
// ---------------------------------------------------------------------------

/// `fake_telemetry_packet_bytes`.
Packet fake_telemetry_packet_bytes() {
    return gps({float(0x13), float(0x21), float(0x34)}, sd_radio(), 1123581321);
}

/// `copy_telemetry_packet_raw`: "null packet" on null, no-op on the same
/// object, else a deep copy through `Packet::new`.
const char* copy_telemetry_packet_raw(Packet* dest, const Packet* src) {
    if (dest == nullptr || src == nullptr) return "null packet";
    if (dest == src) return nullptr;
    std::vector<DataEndpoint> eps = vec_of(src->endpoints());
    auto payload = SharedSlice<uint8_t>::copy_from(src->payload());
    auto made = Packet::make(src->data_type(), eps, src->sender(), src->timestamp(), payload);
    if (made.is_err()) return "packet validation failed";
    *dest = made.value();
    return nullptr;
}

TEST(PacketMod, HelpersPacketHexToString) {
    test::ensure_common_test_schema();
    Packet pkt = fake_telemetry_packet_bytes();
    EXPECT_EQ(pkt.to_hex_string(),
              "Type: GPS_DATA, Data Size: 12, Sender: TEST_PLATFORM, Endpoints: [SD_CARD, RADIO], Timestamp: "
              "1123581321 (312h 06m 21s 321ms), Data (hex): 0x00 0x00 0x98 0x41 0x00 0x00 0x04 0x42 0x00 0x00 "
              "0x50 0x42");
}

TEST(PacketMod, HelpersCopyTelemetryPacket) {
    test::ensure_common_test_schema();
    Packet src = fake_telemetry_packet_bytes();
    EXPECT_NE(copy_telemetry_packet_raw(nullptr, &src), nullptr);

    Packet same = fake_telemetry_packet_bytes();
    EXPECT_EQ(copy_telemetry_packet_raw(&same, &same), nullptr);

    auto made = Packet::make(src.data_type(), src.endpoints(), src.sender(), src.timestamp(),
                             SharedSlice<uint8_t>::copy_from(src.payload()));
    ASSERT_TRUE(made.is_ok());
    Packet dest = made.value();
    EXPECT_EQ(copy_telemetry_packet_raw(&dest, &src), nullptr);
    EXPECT_EQ(dest.timestamp(), src.timestamp());
    EXPECT_EQ(dest.data_type(), src.data_type());
    EXPECT_EQ(dest.data_size(), src.data_size());
    ASSERT_EQ(dest.endpoints().size(), src.endpoints().size());
    for (size_t i = 0; i < dest.endpoints().size(); ++i) EXPECT_EQ(dest.endpoints()[i], src.endpoints()[i]);
    EXPECT_EQ(vec_of(dest.payload()), vec_of(src.payload()));
}

TEST(PacketMod, SchedulerReservesDiscoveryAndSharedStatePriorityBands) {
    uint8_t discovery = scheduler_priority(DataType::DISCOVERY_ADDRESS);
    uint8_t schema = scheduler_priority(DataType::DISCOVERY_SCHEMA);
    uint8_t managed = scheduler_priority(DataType::MANAGED_VARIABLE_VALUE);
    uint8_t timesync = scheduler_priority(DataType::TIME_SYNC_ANNOUNCE);
    uint8_t user = scheduler_priority(DataType::P2P_MESSAGE);
    EXPECT_EQ(discovery, 255);
    EXPECT_EQ(schema, managed);
    EXPECT_EQ(managed, timesync);
    EXPECT_GT(discovery, managed);
    EXPECT_GT(managed, user);
}

// ---------------------------------------------------------------------------
// src/tests/tests2.rs
// ---------------------------------------------------------------------------

TEST(PacketTests2, PackRoundtripGps) {
    test::ensure_common_test_schema();
    Packet pkt = gps({5.2141414f, 3.1342144f, 1.1231232f}, sd_radio(), 0);
    ASSERT_TRUE(pkt.validate().is_ok());
    auto bytes = wf::pack_packet(pkt);
    auto r = wf::unpack_packet(bytes);
    ASSERT_TRUE(r.is_ok());
    const Packet& rpkt = r.value();
    ASSERT_TRUE(rpkt.validate().is_ok());
    EXPECT_EQ(rpkt.data_type(), pkt.data_type());
    EXPECT_EQ(rpkt.data_size(), pkt.data_size());
    EXPECT_EQ(rpkt.timestamp(), pkt.timestamp());
    EXPECT_EQ(vec_of(rpkt.endpoints()), vec_of(pkt.endpoints()));
    EXPECT_EQ(vec_of(rpkt.payload()), vec_of(pkt.payload()));
}

TEST(PacketTests2, HeaderStringMatchesExpectation) {
    test::ensure_common_test_schema();
    Packet pkt = gps({1.0f, 2.0f, 3.0f}, sd_radio(), 0);
    EXPECT_EQ(pkt.header_string(),
              "Type: GPS_DATA, Data Size: 12, Sender: TEST_PLATFORM, Endpoints: [SD_CARD, RADIO], Timestamp: 0 (0s "
              "000ms)");
}

TEST(PacketTests2, PacketToStringFormatsFloats) {
    test::ensure_common_test_schema();
    Packet pkt = gps({1.0f, 2.5f, 3.25f}, sd_radio(), 0);
    std::string text = pkt.as_string();
    EXPECT_EQ(text.rfind("{Type: GPS_DATA, Data Size: 12, Sender: TEST_PLATFORM, Endpoints: [SD_CARD, RADIO], "
                         "Timestamp: 0 (0s 000ms), Data: ",
                         0),
              0u);
    EXPECT_NE(text.find("1"), std::string::npos);
    EXPECT_NE(text.find("2.5"), std::string::npos);
    EXPECT_NE(text.find("3.25"), std::string::npos);
}

// ---------------------------------------------------------------------------
// src/tests/tests_extra.rs
// ---------------------------------------------------------------------------

void expect_unpack_err(const TelemetryError& e) {
    EXPECT_TRUE(e.is(TelemetryError::Kind::Unpack)) << "expected Unpack error, got " << e.to_string();
}

void rewrite_crc32(std::vector<uint8_t>& buf) {
    if (buf.size() < wf::CRC32_BYTES) return;
    size_t data_len = buf.size() - wf::CRC32_BYTES;
    uint32_t crc = wf::crc32_bytes(std::span<const uint8_t>(buf.data(), data_len));
    for (size_t i = 0; i < 4; ++i) buf[data_len + i] = static_cast<uint8_t>(crc >> (8 * i));
}

TEST(PacketExtra, ErrorEnumCodeRoundtripAndStrings) {
    const TelemetryError samples[] = {
        TelemetryError::InvalidType(),    TelemetryError::EmptyEndpoints(),  TelemetryError::Unpack("oops"),
        TelemetryError::Io("disk"),       TelemetryError::HandlerError("fail"), TelemetryError::MissingPayload(),
        TelemetryError::TimestampInvalid(),
    };
    for (const auto& e : samples) {
        TelemetryErrorCode code = e.to_error_code();
        EXPECT_EQ(std::string(telemetry_error_code::as_str(code)).rfind('{', 0), 0u);
        EXPECT_TRUE(telemetry_error_code::try_from_i32(static_cast<int32_t>(code)).has_value());
    }
}

TEST(PacketExtra, UnpackHeaderOnlyShortBufferFails) {
    const uint8_t tiny[] = {0x00};
    auto r = wf::peek_envelope(tiny);
    ASSERT_TRUE(r.is_err());
    expect_unpack_err(r.error());
    const uint8_t truncated[] = {0x00, 0x80};
    r = wf::peek_envelope(truncated);
    ASSERT_TRUE(r.is_err());
    expect_unpack_err(r.error());
}

TEST(PacketExtra, HeaderSizeIsPrefixOfWireImage) {
    test::ensure_common_test_schema();
    Packet pkt = gps({1.0f, 2.0f, 3.0f}, sd_radio(), 123);
    auto wire = wf::pack_packet(pkt);
    size_t hdr = wf::header_size_bytes(pkt);
    EXPECT_LE(hdr, wire.size());
    EXPECT_GT(hdr, 0u);
}

TEST(PacketExtra, PackerIsCanonicalRoundtrip) {
    test::ensure_common_test_schema();
    auto r = Packet::from_str_slice(DataType::TELEMETRY_ERROR, "hello world", sd_radio(), 0);
    ASSERT_TRUE(r.is_ok());
    auto wire1 = wf::pack_packet(r.value());
    auto pkt2 = wf::unpack_packet(wire1);
    ASSERT_TRUE(pkt2.is_ok());
    auto wire2 = wf::pack_packet(pkt2.value());
    EXPECT_EQ(vec_of(wire1.span()), vec_of(wire2.span())) << "packer must be canonical";
}

TEST(PacketExtra, PackUnpackRoundtripMatchesPacketIdentity) {
    std::vector<DataEndpoint> eps{DataEndpoint::TELEMETRY_ERROR};
    auto r = Packet::from_str_slice(DataType::TELEMETRY_ERROR, "pack/unpack roundtrip check", eps, 456);
    ASSERT_TRUE(r.is_ok());
    const Packet& pkt = r.value();
    auto packed = wf::pack_packet(pkt);
    EXPECT_EQ(vec_of(packed.span()), vec_of(wf::pack_packet(pkt).span()));
    auto unpacked = wf::unpack_packet(packed);
    ASSERT_TRUE(unpacked.is_ok());
    EXPECT_EQ(unpacked.value().packet_id(), pkt.packet_id());
    EXPECT_EQ(vec_of(unpacked.value().payload()), vec_of(pkt.payload()));
}

std::vector<uint8_t> non_rle_ascii(size_t len) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i < len; ++i) out.push_back(static_cast<uint8_t>('a' + (i % 26)));
    return out;
}

Packet pkt_with(size_t len, size_t sender_len, uint64_t ts) {
    auto sb = non_rle_ascii(sender_len);
    std::string s(sb.begin(), sb.end());
    std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD")};
    auto r = Packet::make(DataType::TELEMETRY_ERROR, eps, s, ts, bytes_of(non_rle_ascii(len)));
    EXPECT_TRUE(r.is_ok());
    return r.value();
}

TEST(PacketExtra, PackerVarintScalarsGrowAsExpected) {
    test::ensure_common_test_schema();
    // p1 is fresh (no nonce) only when it is the process's newest timestamp;
    // after earlier tests it draws the next process-wide nonce like p2 does.
    // If that draw lands on the sequence wrap (p1 = 16383, two ULEB bytes;
    // p2 = 1, one byte) the header shrinks. Upstream's test shares this order
    // dependence; restart the sequence so the result is order-independent.
    packet::seed_packet_nonce(0);
    Packet p1 = pkt_with(10, 5, 0x7F);
    auto w1 = wf::pack_packet(p1);
    size_t h1 = wf::header_size_bytes(p1);
    EXPECT_GT(h1, 4u);

    Packet p2 = pkt_with(200, 200, 0x7F);
    auto w2 = wf::pack_packet(p2);
    size_t h2 = wf::header_size_bytes(p2);
    EXPECT_GT(w2.size(), w1.size());
    EXPECT_GE(h2, h1);

    Packet p3 = pkt_with(200, 200, uint64_t{1} << 40);
    auto w3 = wf::pack_packet(p3);
    size_t h3 = wf::header_size_bytes(p3);
    EXPECT_GT(w3.size(), w2.size());
    EXPECT_GT(h3, h2);
    EXPECT_EQ(wf::packet_wire_size(p3), w3.size());
}

TEST(PacketExtra, EndpointsBitpackRoundtripManyAndExtremes) {
    std::vector<DataEndpoint> eps;
    for (uint32_t i = 0; i <= MAX_VALUE_DATA_ENDPOINT; ++i) {
        if (auto ep = DataEndpoint::try_from_u32(i)) eps.push_back(*ep);
    }
    std::vector<DataEndpoint> endpoints;
    for (int k = 0; k < 4; ++k) endpoints.insert(endpoints.end(), eps.begin(), eps.end());

    auto r = Packet::make(DataType::TELEMETRY_ERROR, endpoints, "sender", 123456,
                          bytes_of(std::vector<uint8_t>(257, 0x55)));
    ASSERT_TRUE(r.is_ok()) << r.error().to_string();
    const Packet& pkt = r.value();
    auto wire = wf::pack_packet(pkt);
    auto back = wf::unpack_packet(wire);
    ASSERT_TRUE(back.is_ok());
    for (DataEndpoint ep : back.value().endpoints()) {
        EXPECT_NE(std::find(endpoints.begin(), endpoints.end(), ep), endpoints.end());
    }
    EXPECT_EQ(back.value().data_type(), pkt.data_type());
    EXPECT_EQ(back.value().timestamp(), pkt.timestamp());
    EXPECT_EQ(vec_of(back.value().payload()), vec_of(pkt.payload()));
    EXPECT_EQ(wf::packet_wire_size(pkt), wire.size());
}

// Std only, as upstream: sender names come from the hosted wire address book
// (embedded builds report `@addr:N`) and the hosted registry supports removal.
#if SEDSNET_FEATURE_STD
TEST(PacketExtra, PeekEnvelopeMatchesFullParseOnLargeValues) {
    test::ensure_common_test_schema();
    std::string sender(10'000, 'S');
    uint64_t ts = (uint64_t{1} << 40) + 123;
    auto r = Packet::make(DataType::TELEMETRY_ERROR, sd_radio(), sender, ts,
                          bytes_of(std::vector<uint8_t>(4096, 'h')));
    ASSERT_TRUE(r.is_ok());
    const Packet& pkt = r.value();
    auto wire = wf::pack_packet(pkt);
    auto w = vec_of(wire.span());
    EXPECT_EQ(std::search(w.begin(), w.end(), sender.begin(), sender.end()), w.end())
        << "sender hostname must be discovery/config metadata, not packet-header bytes";
    auto env = wf::peek_envelope(wire);
    ASSERT_TRUE(env.is_ok());
    auto full = wf::unpack_packet(wire);
    ASSERT_TRUE(full.is_ok());
    EXPECT_EQ(env.value().ty, pkt.data_type());
    EXPECT_EQ(env.value().sender.view(), pkt.sender());
    EXPECT_EQ(env.value().timestamp_ms, pkt.timestamp());
    EXPECT_EQ(vec_of(env.value().endpoints.span()), vec_of(pkt.endpoints()));
    EXPECT_EQ(full.value().data_type(), pkt.data_type());
    EXPECT_EQ(full.value().timestamp(), pkt.timestamp());
    EXPECT_EQ(vec_of(full.value().endpoints()), vec_of(pkt.endpoints()));
    EXPECT_EQ(vec_of(full.value().payload()), vec_of(pkt.payload()));
}
#endif

TEST(PacketExtra, CorruptEndpointBitsYieldsBadEndpointError) {
    // Upstream recomputes the legacy endpoint bit width and returns early when
    // no value above MAX_VALUE_DATA_ENDPOINT is representable (always, with
    // MAX_VALUE_DATA_ENDPOINT = 255).
    uint32_t bits = 0;
    for (uint32_t v = MAX_VALUE_DATA_ENDPOINT; v != 0; v >>= 1) ++bits;
    uint8_t ep_bits = bits == 0 ? 1 : static_cast<uint8_t>(bits);
    uint64_t upper_val = (uint64_t{1} << ep_bits) - 1;
    if (static_cast<uint32_t>(upper_val) <= MAX_VALUE_DATA_ENDPOINT) return;

    test::ensure_common_test_schema();
    Packet pkt = gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD")}, 123);
    auto packed = wf::pack_packet(pkt);
    std::vector<uint8_t> wire = vec_of(packed.span());
    size_t ep_offset = wf::header_size_bytes(pkt);
    ASSERT_LT(ep_offset, wire.size());
    uint64_t v = upper_val;
    for (size_t bitpos = 0; bitpos < ep_bits; ++bitpos) {
        size_t byte_idx = ep_offset + bitpos / 8;
        size_t bit_off = bitpos % 8;
        if (v & 1) {
            wire[byte_idx] |= static_cast<uint8_t>(1u << bit_off);
        } else {
            wire[byte_idx] &= static_cast<uint8_t>(~(1u << bit_off));
        }
        v >>= 1;
    }
    rewrite_crc32(wire);
    auto r = wf::unpack_packet(wire);
    ASSERT_TRUE(r.is_err());
    EXPECT_TRUE(r.error().is(TelemetryError::Kind::Unpack) &&
                r.error().message().find("endpoint") != std::string_view::npos);
}

TEST(PacketExtra, HeaderSizeIsPrefixAndLessThanTotal) {
    test::ensure_common_test_schema();
    Packet pkt = gps({1.0f, 2.0f, 3.0f}, sd_radio(), 999);
    auto wire = wf::pack_packet(pkt);
    size_t hdr = wf::header_size_bytes(pkt);
    EXPECT_TRUE(hdr > 0 && hdr < wire.size());
    EXPECT_EQ(wf::packet_wire_size(pkt), wire.size());
}

TEST(PacketExtra, DataAsUtf8RefTrimsTrailingNuls) {
    test::ensure_common_test_schema();
    DataType ty = DataType::TELEMETRY_ERROR;
    std::vector<uint8_t> buf(test_payload_len_for(ty), 0);
    const char s[] = "hello\0\0";
    std::copy(s, s + 7, buf.begin());
    std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD")};
    auto r = Packet::make(ty, eps, "tester", 0, bytes_of(buf));
    ASSERT_TRUE(r.is_ok());
    auto got = r.value().data_as_utf8_ref();
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(*got, "hello");
}

TEST(PacketExtra, FromF32SliceBuildsValidPacket) {
    test::ensure_common_test_schema();
    size_t need = test_payload_len_for(DataType::named("GPS_DATA")) / 4;
    ASSERT_EQ(need, 3u);
    std::vector<float> vals(need, 5.3f);
    Packet pkt = gps(vals, {DataEndpoint::named("SD_CARD")}, 12345);
    EXPECT_EQ(pkt.payload().size(), 12u);
    EXPECT_EQ(pkt.data_size(), 12u);
    EXPECT_EQ(pkt.timestamp(), 12345u);
}

TEST(PacketExtra, FromNoneSliceBuildsValidPacket) {
    test::ensure_common_test_schema();
    std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD")};
    auto r = Packet::from_no_data(DataType::named("HEARTBEAT"), eps, 12345);
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value().payload().size(), 0u);
    EXPECT_EQ(r.value().data_size(), 0u);
    EXPECT_EQ(r.value().timestamp(), 12345u);
}

// Std only, as upstream: sender names come from the hosted wire address book
// (embedded builds report `@addr:N`) and the hosted registry supports removal.
#if SEDSNET_FEATURE_STD
TEST(PacketExtra, UnpackHeaderOnlyThenFullParseMatches) {
    test::ensure_common_test_schema();
    Packet pkt = gps({5.25f, 3.5f, 1.0f}, sd_radio(), 42);
    auto wire = wf::pack_packet(pkt);
    auto env = wf::peek_envelope(wire);
    ASSERT_TRUE(env.is_ok());
    EXPECT_EQ(env.value().ty, pkt.data_type());
    EXPECT_EQ(vec_of(env.value().endpoints.span()), vec_of(pkt.endpoints()));
    EXPECT_EQ(env.value().sender.view(), pkt.sender());
    EXPECT_EQ(env.value().timestamp_ms, pkt.timestamp());

    auto round = wf::unpack_packet(wire);
    ASSERT_TRUE(round.is_ok());
    ASSERT_TRUE(round.value().validate().is_ok());
    EXPECT_EQ(round.value().data_type(), pkt.data_type());
    EXPECT_EQ(round.value().data_size(), pkt.data_size());
    EXPECT_EQ(round.value().timestamp(), pkt.timestamp());
    EXPECT_EQ(vec_of(round.value().endpoints()), vec_of(pkt.endpoints()));
    EXPECT_EQ(vec_of(round.value().payload()), vec_of(pkt.payload()));
}
#endif

}  // namespace
