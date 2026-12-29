// Port of the packet / wire_format / config-only tests of upstream
// src/tests/tests_more.rs. Its router-dependent tests are in
// tests/router/rx_tests_more_test.cpp (`encode_slice_le`, a router helper, in
// tests/router/rx_logging_isr_test.cpp).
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

size_t element_width(MessageDataType dt) {
    switch (dt) {
        case MessageDataType::UInt8:
        case MessageDataType::Int8:
        case MessageDataType::Bool:
            return 1;
        case MessageDataType::UInt16:
        case MessageDataType::Int16:
            return 2;
        case MessageDataType::UInt32:
        case MessageDataType::Int32:
        case MessageDataType::Float32:
            return 4;
        case MessageDataType::UInt64:
        case MessageDataType::Int64:
        case MessageDataType::Float64:
            return 8;
        case MessageDataType::UInt128:
        case MessageDataType::Int128:
            return 16;
        case MessageDataType::String:
        case MessageDataType::Binary:
            return 1;
        case MessageDataType::NoData:
            return 0;
    }
    return 0;
}

/// `concrete_len_for_test`.
size_t concrete_len_for_test(DataType ty) {
    if (message_meta(ty).element.is_static()) return get_needed_message_size(ty);
    size_t w = element_width(get_data_type(ty));
    size_t elems = std::max<size_t>(get_message_meta(ty).element.into(), 1);
    return std::max<size_t>(1, w * elems);
}

/// Upstream `test_payload_len_for` (src/tests/mod.rs).
size_t test_payload_len_for(DataType ty) {
    if (message_meta(ty).element.is_static()) return get_needed_message_size(ty);
    switch (get_data_type(ty)) {
        case MessageDataType::String:
            return config::STATIC_STRING_LENGTH;
        case MessageDataType::Binary:
            return config::STATIC_HEX_LENGTH;
        default:
            return element_width(get_data_type(ty)) * std::max<size_t>(get_message_meta(ty).element.into(), 1);
    }
}

Packet gps(std::vector<float> vals, std::vector<DataEndpoint> eps, uint64_t ts) {
    auto r = Packet::from_f32_slice(DataType::named("GPS_DATA"), std::span<const float>(vals), eps, ts);
    EXPECT_TRUE(r.is_ok());
    return r.value();
}

TEST(PacketMore, PacketValidateRejectsEmptyEndpointsAndSizeMismatch) {
    test::ensure_common_test_schema();
    DataType ty = DataType::named("GPS_DATA");
    size_t need = concrete_len_for_test(ty);
    auto r = Packet::make(ty, {}, "x", 0, SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(need, 0)));
    ASSERT_TRUE(r.is_err());
    EXPECT_TRUE(r.error().is(TelemetryError::Kind::EmptyEndpoints)) << r.error().to_string();

    std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD")};
    r = Packet::make(ty, eps, "x", 0, SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(need + 1, 0)));
    ASSERT_TRUE(r.is_err());
    EXPECT_TRUE(r.error().is(TelemetryError::Kind::SizeMismatch)) << r.error().to_string();
}

TEST(PacketMore, EnumConversionBoundsAndRejections) {
    uint32_t max_ty = current_max_data_type_id();
    EXPECT_TRUE(DataType::try_from_u32(max_ty).has_value());
    EXPECT_FALSE(DataType::try_from_u32(MAX_VALUE_DATA_TYPE + 1).has_value());

    uint32_t max_ep = current_max_endpoint_id();
    EXPECT_TRUE(DataEndpoint::try_from_u32(max_ep).has_value());
    EXPECT_FALSE(DataEndpoint::try_from_u32(MAX_VALUE_DATA_ENDPOINT + 1).has_value());

    int32_t min = telemetry_error_code::MIN;
    int32_t max = telemetry_error_code::MAX;
    EXPECT_TRUE(telemetry_error_code::try_from_i32(min).has_value());
    EXPECT_TRUE(telemetry_error_code::try_from_i32(max).has_value());
    EXPECT_FALSE(telemetry_error_code::try_from_i32(min - 1).has_value());
    EXPECT_FALSE(telemetry_error_code::try_from_i32(max + 1).has_value());
}

TEST(PacketMore, PacketWireSizeMatchesPackedLen) {
    test::ensure_common_test_schema();
    Packet pkt = gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}, 9);
    EXPECT_EQ(wf::packet_wire_size(pkt), wf::pack_packet(pkt).size());
}

TEST(PacketMore, SchemaDefaultEndpointsOmitWireBitmapButCustomEndpointsKeepIt) {
    test::ensure_common_test_schema();
    DataType ty = DataType::named("GPS_DATA");
    std::vector<DataEndpoint> default_eps = vec_of(message_meta(ty).endpoints.span());
    std::sort(default_eps.begin(), default_eps.end());
    std::vector<DataEndpoint> subset_eps(default_eps.begin(), default_eps.begin() + 1);
    std::vector<float> vals{1.0f, 2.0f, 3.0f};

    Packet default_pkt = Packet::from_f32_slice(ty, std::span<const float>(vals), default_eps, 9).value().with_nonce(7);
    Packet subset_pkt = Packet::from_f32_slice(ty, std::span<const float>(vals), subset_eps, 9).value().with_nonce(7);
    auto default_wire = wf::pack_packet(default_pkt);
    auto subset_wire = wf::pack_packet(subset_pkt);
    EXPECT_NE(default_wire.span()[0] & 0x60, 0) << "application destinations stay explicit during schema convergence";
    EXPECT_EQ(subset_wire.span()[0] & 0x60, 0x20) << "a single destination is one ID without a count";
    EXPECT_LT(subset_wire.size(), default_wire.size());

    auto default_round = wf::unpack_packet(default_wire);
    auto subset_round = wf::unpack_packet(subset_wire);
    ASSERT_TRUE(default_round.is_ok());
    ASSERT_TRUE(subset_round.is_ok());
    EXPECT_EQ(vec_of(default_round.value().endpoints()), default_eps);
    EXPECT_EQ(vec_of(subset_round.value().endpoints()), subset_eps);
    EXPECT_EQ(wf::packet_id_from_wire(default_wire).value(), default_pkt.packet_id());
    EXPECT_EQ(wf::packet_id_from_wire(subset_wire).value(), subset_pkt.packet_id());
}

/// `ensure_compact_reliable_test_type`. Upstream pins IDs 199 / 4091 under
/// the names COMPACT_RELIABLE_EP / COMPACT_RELIABLE_TYPE; this binary shares
/// one registry with every other suite, so the port registers PKT_-prefixed
/// names at their name-derived IDs instead (nothing here depends on the ID).
std::pair<DataType, DataEndpoint> ensure_compact_reliable_test_type() {
    auto ep = DataEndpoint::try_named("PKT_COMPACT_RELIABLE_EP");
    if (!ep) {
        auto r = config::register_endpoint_with_description("PKT_COMPACT_RELIABLE_EP",
                                                            "compact reliable test endpoint", false);
        ep = r.is_ok() ? r.value() : DataEndpoint::named("PKT_COMPACT_RELIABLE_EP");
    }
    auto ty = DataType::try_named("PKT_COMPACT_RELIABLE_TYPE");
    if (!ty) {
        std::vector<DataEndpoint> eps{*ep};
        auto r = config::register_data_type_with_description(
            "PKT_COMPACT_RELIABLE_TYPE", "compact reliable test type",
            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::Ordered, 1);
        ty = r.is_ok() ? r.value() : DataType::named("PKT_COMPACT_RELIABLE_TYPE");
    }
    return {*ty, *ep};
}

TEST(PacketMore, CompactReliableHeaderRoundtripsAndShrinksDataFrames) {
    auto [ty, ep] = ensure_compact_reliable_test_type();
    std::vector<float> vals{1.0f, 2.0f, 3.0f};
    std::vector<DataEndpoint> eps{ep};
    Packet pkt = Packet::from_f32_slice(ty, std::span<const float>(vals), eps, 9).value().with_nonce(7);
    auto compact = wf::pack_packet_with_reliable(pkt, wf::ReliableHeader{0, 1, 0});
    auto fixed = wf::pack_packet_with_reliable(pkt, wf::ReliableHeader{0, UINT32_MAX, UINT32_MAX});
    EXPECT_LE(compact.size() + 9, fixed.size());

    auto info = wf::peek_frame_info(compact);
    ASSERT_TRUE(info.is_ok());
    EXPECT_EQ(info.value().reliable, std::optional<wf::ReliableHeader>(wf::ReliableHeader{0, 1, 0}));
    EXPECT_EQ(wf::unpack_packet(compact).value().packet_id(), pkt.packet_id());
}

TEST(PacketMore, CompactReliableAckAndOwnedRewriteRoundtrip) {
    auto [ty, ep] = ensure_compact_reliable_test_type();
    auto ack = wf::pack_reliable_ack("DST", ty, 0, 3);
    auto ack_info = wf::peek_frame_info(ack);
    ASSERT_TRUE(ack_info.is_ok());
    EXPECT_EQ(ack_info.value().reliable,
              std::optional<wf::ReliableHeader>(wf::ReliableHeader{wf::RELIABLE_FLAG_ACK_ONLY, 0, 3}));

    std::vector<float> vals{4.0f, 5.0f, 6.0f};
    std::vector<DataEndpoint> eps{ep};
    Packet pkt = Packet::from_f32_slice(ty, std::span<const float>(vals), eps, 10).value();
    auto fixed = wf::pack_packet_with_reliable(pkt, wf::ReliableHeader{0, UINT32_MAX, UINT32_MAX});
    auto rewritten = wf::rewrite_reliable_header_owned(fixed, 0, 4, 0);
    ASSERT_TRUE(rewritten.is_ok());
    ASSERT_TRUE(rewritten.value().has_value()) << "reliable header present";
    const SharedSlice<uint8_t>& rw = *rewritten.value();
    EXPECT_LT(rw.size(), fixed.size());
    auto info = wf::peek_frame_info(rw);
    ASSERT_TRUE(info.is_ok());
    EXPECT_EQ(info.value().reliable, std::optional<wf::ReliableHeader>(wf::ReliableHeader{0, 4, 0}));
}

TEST(PacketMore, TestPayloadLenForRespectsElementWidth) {
    for (uint32_t i = 0; i <= MAX_VALUE_DATA_TYPE; ++i) {
        auto ty = DataType::try_from_u32(i);
        if (!ty) continue;
        size_t len = test_payload_len_for(*ty);
        MessageDataType kind = get_data_type(*ty);
        if (kind == MessageDataType::String || kind == MessageDataType::Binary) {
            EXPECT_GE(len, 1u) << "string/hex must have at least 1 byte for " << ty->debug_string();
            continue;
        }
        size_t width = element_width(kind);
        if (width == 0) {
            EXPECT_EQ(len, 0u) << "NoData type must have zero-length payload for " << ty->debug_string();
            return;  // upstream returns here (ends the test at the first NoData type)
        }
        EXPECT_EQ(len % width, 0u) << ty->debug_string();
    }
}

TEST(PacketMore, UnpackPacketRejectsOverflowedVarint) {
    std::vector<uint8_t> wire{0x00};
    wire.insert(wire.end(), 11, 0xFF);
    wf::append_crc32(wire);
    auto r = wf::unpack_packet(wire);
    ASSERT_TRUE(r.is_err());
    EXPECT_EQ(r.error(), TelemetryError::Unpack("uleb128 too long")) << r.error().to_string();
}

TEST(PacketMore, PackPacketIsOrderInvariantForEndpoints) {
    test::ensure_common_test_schema();
    Packet a = gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")}, 0).with_nonce(7);
    Packet b = gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}, 0).with_nonce(7);
    EXPECT_EQ(vec_of(wf::pack_packet(a).span()), vec_of(wf::pack_packet(b).span()))
        << "endpoint order must not affect packed bytes";
}

}  // namespace
