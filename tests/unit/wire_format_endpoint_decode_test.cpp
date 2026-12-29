// Port of upstream src/wire_format/endpoint_decode_tests.rs and
// src/wire_format/bootstrap_compression_tests.rs.
#include <gtest/gtest.h>

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "config.hpp"
#include "macros.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "side_transport/template.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"
#if SEDSNET_FEATURE_COMPACT_BUNDLE
#include "wire_bundle.hpp"
#endif

namespace {

using namespace sedsnet;
using namespace sedsnet::wire_format;

template <class T>
SharedSlice<uint8_t> le(std::initializer_list<T> vals) {
    std::vector<uint8_t> out;
    for (T v : vals) {
        uint8_t b[le_width_v<T>];
        write_le<T>(v, b);
        out.insert(out.end(), b, b + le_width_v<T>);
    }
    return SharedSlice<uint8_t>::from_vector(std::move(out));
}

std::vector<uint8_t> vec(std::span<const uint8_t> s) { return {s.begin(), s.end()}; }

const MessageElement U32X2 = MessageElement::Static(2, MessageDataType::UInt32, MessageClass::Data);

TEST(WireFormatEndpointDecode, TimeEpochRoundTripsInTheHeader) {
    DataEndpoint ep = message_meta(DataType::TIME_SYNC_ANNOUNCE).endpoints_ref()[0];
    std::vector<DataEndpoint> eps{ep};
    Packet plain =
        Packet::new_with_nonce(DataType::TIME_SYNC_ANNOUNCE, eps, "GS", 1'793'000'000'000, 77, le<uint64_t>({5, 6}))
            .value();
    SharedSlice<uint8_t> bytes = pack_packet(plain);
    EXPECT_EQ(bytes[0] & FLAG_TIME_EPOCH, 0) << "epoch 0 adds nothing";
    EXPECT_EQ(unpack_packet(bytes).value().time_epoch(), 0);
    std::set<uint64_t> ids;
    for (uint16_t epoch : {uint16_t{1}, uint16_t{127}, uint16_t{128}, uint16_t{300}, packet::MAX_TIME_EPOCH}) {
        Packet pkt = plain.with_time_epoch(epoch);
        SharedSlice<uint8_t> b = pack_packet(pkt);
        EXPECT_NE(b[0] & FLAG_TIME_EPOCH, 0);
        EXPECT_EQ(b[0] & FLAG_WIRE_CONTRACT, 0) << "an epoch alone is no contract";
        EXPECT_EQ(b.size(), packet_wire_size(pkt));
        Packet back = unpack_packet(b).value();
        EXPECT_EQ(back.time_epoch(), epoch);
        EXPECT_EQ(back.timestamp(), pkt.timestamp());
        EXPECT_EQ(back.packet_id(), pkt.packet_id());
        EXPECT_EQ(packet_id_from_wire(b).value(), pkt.packet_id());
        EXPECT_EQ(peek_envelope(b).value().time_epoch, epoch);
        EXPECT_TRUE(peek_envelope(b).value().target_senders.empty());
        EXPECT_TRUE(ids.insert(pkt.packet_id()).second) << "epoch is part of identity";
    }
    EXPECT_FALSE(ids.contains(plain.packet_id()));

    // With a frozen delivery contract (shape and targets).
    auto ack_eps = message_meta(DataType::RELIABLE_ACK).endpoints;
    Packet frozen = Packet::new_with_wire_contract(DataType::RELIABLE_ACK, ack_eps.span(), "E2EACK:GS", 100, 1,
                                                   le<uint64_t>({42}), U32X2,
                                                   SharedSlice<uint64_t>::copy_from({123ULL, 456ULL}))
                        .value()
                        .with_time_epoch(9);
    bytes = pack_packet(frozen);
    EXPECT_EQ(bytes.size(), packet_wire_size(frozen));
    Packet back = unpack_packet(bytes).value();
    EXPECT_EQ(back.time_epoch(), 9);
    EXPECT_EQ(std::vector<uint64_t>(back.wire_target_senders().begin(), back.wire_target_senders().end()),
              (std::vector<uint64_t>{123, 456}));
    EXPECT_EQ(back.packet_id(), frozen.packet_id());
    EXPECT_EQ(packet_id_from_wire(bytes).value(), frozen.packet_id());

    // Compact bundles rebuild the canonical frames byte for byte.
    SharedSlice<uint8_t> a = pack_packet(plain.with_time_epoch(3));
    SharedSlice<uint8_t> d = pack_packet(plain.with_time_epoch(200));
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    {
        SharedSlice<uint8_t> b = pack_packet(frozen);
        SharedSlice<uint8_t> c0 = pack_packet(plain);
        const std::span<const uint8_t> abc[] = {a.span(), b.span(), c0.span()};
        auto bundle = wire_bundle::pack_bundle(abc).value();
        auto frames = wire_bundle::unpack_bundle_frames(bundle).value();
        EXPECT_EQ(frames, (std::vector<std::vector<uint8_t>>{a.to_vec(), b.to_vec(), c0.to_vec()}));
        // Consecutive epoch-only contracts (the second one elided), a
        // two-byte epoch, and a full contract between them.
        SharedSlice<uint8_t> a2 = pack_packet(plain.with_time_epoch(3).with_nonce(78));
        const std::span<const uint8_t> mixed[] = {a.span(), a2.span(), d.span(), b.span(), a.span()};
        bundle = wire_bundle::pack_bundle(mixed).value();
        frames = wire_bundle::unpack_bundle_frames(bundle).value();
        EXPECT_EQ(frames,
                  (std::vector<std::vector<uint8_t>>{a.to_vec(), a2.to_vec(), d.to_vec(), b.to_vec(), a.to_vec()}));
    }
#endif
    // The side transport reads past an epoch-only contract.
    for (const auto* frame : {&a, &d}) {
        EXPECT_TRUE(side_transport::extract_side_header_template(frame->span()).is_ok());
    }

    // The epoch follows the type and source: one byte below epoch 128.
    SharedSlice<uint8_t> c = pack_packet(plain);
    SharedSlice<uint8_t> one = pack_packet(plain.with_time_epoch(1));
    EXPECT_EQ(one.size(), c.size() + 1) << "a step costs one byte below epoch 128";
    EXPECT_EQ(pack_packet(plain.with_time_epoch(128)).size(), c.size() + 2);
    size_t at = 1 + uleb128_size(DataType::TIME_SYNC_ANNOUNCE.as_u32()) +
                uleb128_size(packet::sender_address_u32("GS"));
    EXPECT_EQ(one[at], 1);
    // A present zero epoch is malformed.
    std::vector<uint8_t> zero(one.begin(), one.end() - 4);
    zero[at] = 0;
    append_crc32(zero);
    EXPECT_TRUE(unpack_packet(zero).is_err());
    EXPECT_TRUE(peek_envelope(zero).is_err());
}

// Upstream uses "FC"; a name no other test uses keeps the process-wide
// sender address book (first name wins) from leaking into other tests.
TEST(WireFormatEndpointDecode, NumericSenderAliasKeepsPacketWireAndReceiptIdentity) {
    DataType ty = DataType::RELIABLE_ACK;
    auto make = [&](const std::string& sender) {
        auto eps = message_meta(ty).endpoints;
        return Packet::new_with_wire_contract(ty, eps.span(), sender, 200, 9, le<uint64_t>({42}), U32X2,
                                              SharedSlice<uint64_t>::copy_from({123ULL}))
            .value();
    };
    Packet named = make("ALIAS_TEST_FC");
    std::string alias = "@addr:" + std::to_string(packet::sender_address_u32("ALIAS_TEST_FC"));
    Packet unresolved = make(alias);
    EXPECT_EQ(unresolved.packet_id(), named.packet_id());
    SharedSlice<uint8_t> named_wire = pack_packet(named);
    SharedSlice<uint8_t> alias_wire = pack_packet(unresolved);
    EXPECT_EQ(vec(alias_wire), vec(named_wire));
    EXPECT_EQ(packet_id_from_wire(alias_wire).value(), named.packet_id());
    EXPECT_EQ(unpack_packet(alias_wire).value().packet_id(), named.packet_id());
}

TEST(WireFormatEndpointDecode, SchedulingTypeIsBoundedAndNeverReplacesFrameValidation) {
    auto eps = message_meta(DataType::RELIABLE_ACK).endpoints;
    Packet pkt = Packet::new_with_wire_contract(DataType::RELIABLE_ACK, eps.span(), "E2EACK:GS", 100, 1,
                                                le<uint64_t>({42}), U32X2, SharedSlice<uint64_t>::copy_from({123ULL}))
                     .value();
    std::vector<uint8_t> bytes = vec(pack_packet(pkt));
    EXPECT_EQ(scheduling_type(bytes), std::optional<DataType>(DataType::RELIABLE_ACK));
    bytes.back() ^= 1;
    EXPECT_EQ(scheduling_type(bytes), std::optional<DataType>(DataType::RELIABLE_ACK));
    EXPECT_TRUE(peek_routing_envelope(bytes).is_err());
    EXPECT_TRUE(unpack_packet(bytes).is_err());
    const uint8_t short_frame[] = {0, 0x80};
    EXPECT_EQ(scheduling_type(short_frame), std::nullopt);
    std::vector<uint8_t> overlong(1024, 0xff);
    overlong[0] = 0x1f;
    EXPECT_EQ(scheduling_type(overlong), std::nullopt);
    const uint8_t marker[] = {0x60, 1};
    EXPECT_EQ(scheduling_type(marker), std::nullopt) << "side-transport kinds have no type";
    EXPECT_EQ(scheduling_type(std::span<const uint8_t>()), std::nullopt);
    const uint8_t unknown_prefix[] = {0, 0xff, 0xff, 0xff, 0xff, 0x0f};
    EXPECT_EQ(scheduling_type(unknown_prefix), std::optional<DataType>(DataType(UINT32_MAX)));
    EXPECT_TRUE(peek_routing_envelope(unknown_prefix).is_err());
    EXPECT_TRUE(unpack_packet(unknown_prefix).is_err());
}

TEST(WireFormatEndpointDecode, ReceiptContractOmitsRedundantBuiltinEndpoints) {
    for (DataType ty : {DataType::RELIABLE_ACK, DataType::RELIABLE_PARTIAL_ACK, DataType::RELIABLE_PACKET_REQUEST}) {
        std::vector<uint64_t> targets{0xa7fcbb129e92435fULL, 0x41426f62de53eb28ULL};
        SharedSlice<uint8_t> payload = le<uint64_t>({0x9c2a63d6d7d44100ULL});
        auto make = [&](std::span<const DataEndpoint> eps) {
            return Packet::new_with_wire_contract(ty, eps, "E2EACK:GS", 1791737696510, 1234, payload, U32X2,
                                                  SharedSlice<uint64_t>::copy_from(targets))
                .value();
        };
        auto meta_eps = message_meta(ty).endpoints;
        Packet packet = make(meta_eps.span());
        SharedSlice<uint8_t> packed = pack_packet(packet);
        EXPECT_EQ(packed[0] & FLAG_ENDPOINTS_MASK, 0);
        EXPECT_NE(packed[0] & FLAG_WIRE_CONTRACT, 0);
        RoutingEnvelope routing = peek_routing_envelope(packed).value();
        auto rep = routing.endpoints();
        EXPECT_EQ(std::vector<DataEndpoint>(rep.begin(), rep.end()),
                  std::vector<DataEndpoint>(packet.endpoints().begin(), packet.endpoints().end()));
        EXPECT_EQ(routing.target_senders(), targets);
        Packet decoded = unpack_packet(packed).value();
        EXPECT_EQ(decoded.packet_id(), packet.packet_id());
        EXPECT_EQ(vec(decoded.payload()), vec(packet.payload()));
        EXPECT_EQ(std::vector<uint64_t>(decoded.wire_target_senders().begin(), decoded.wire_target_senders().end()),
                  targets);
        // An explicit endpoint is one ID with no count.
        DataEndpoint disc[] = {DataEndpoint::DISCOVERY};
        SharedSlice<uint8_t> explicit_ = pack_packet(make(disc));
        EXPECT_EQ(explicit_[0] & FLAG_ENDPOINTS_MASK, ENDPOINTS_ONE);
        EXPECT_EQ(explicit_.size(), packed.size() + uleb128_size(DataEndpoint::DISCOVERY.value));
        Packet back = unpack_packet(explicit_).value();
        ASSERT_EQ(back.endpoints().size(), 1u);
        EXPECT_EQ(back.endpoints()[0], DataEndpoint::DISCOVERY);
    }
}

TEST(WireFormatEndpointDecode, BorrowedRoutingHeaderPreservesTargetsAndValidatesTruncatedContracts) {
    std::vector<uint64_t> targets{1, UINT64_MAX, 42};
    DataEndpoint disc[] = {DataEndpoint::DISCOVERY};
    Packet packet =
        Packet::new_with_wire_contract(DataType::DISCOVERY_SCHEMA, disc, "PEER", 1234, 7,
                                       SharedSlice<uint8_t>::copy_from({1, 2, 3}),
                                       MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data),
                                       SharedSlice<uint64_t>::copy_from(targets))
            .value();
    SharedSlice<uint8_t> packed = pack_packet(packet);
    RoutingEnvelope routing = peek_routing_envelope(packed).value();
    Packet full = unpack_packet(packed).value();
    EXPECT_EQ(routing.ty, full.data_type());
    auto rep = routing.endpoints();
    EXPECT_EQ(std::vector<DataEndpoint>(rep.begin(), rep.end()),
              std::vector<DataEndpoint>(full.endpoints().begin(), full.endpoints().end()));
    EXPECT_EQ(routing.target_senders(), targets);
    EXPECT_EQ(routing.timestamp_ms, full.timestamp());
    // Cut through the header, recomputing CRC so truncation validation runs.
    auto data = verify_crc32(packed).value();
    size_t header_end = parse_frame_header(data).value().static_end;
    for (size_t end = 0; end < header_end; ++end) {
        std::vector<uint8_t> truncated(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(end));
        append_crc32(truncated);
        EXPECT_TRUE(peek_routing_envelope(truncated).is_err()) << "accepted cut at " << end;
    }
}

TEST(WireFormatEndpointDecode, LargePacketWithLongPrefixDoesNotGrowPackingBuffer) {
    std::vector<uint8_t> payload;
    for (size_t i = 0; i < 3500; ++i) payload.push_back(static_cast<uint8_t>((i * 73 + i / 251) % 256));
    DataEndpoint disc[] = {DataEndpoint::DISCOVERY};
    Packet packet = Packet::make(DataType::DISCOVERY_SCHEMA, disc, "LONG_PREFIX_SENDER", UINT64_MAX,
                                 SharedSlice<uint8_t>::from_vector(payload))
                        .value()
                        .with_nonce(UINT16_MAX);
    EXPECT_GT(header_size_bytes(packet), 16u);
    SharedSlice<uint8_t> packed = pack_packet(packet);
    Packet unpacked = unpack_packet(packed).value();
    EXPECT_EQ(vec(unpacked.payload()), vec(packet.payload()));
    EXPECT_EQ(unpacked.timestamp(), UINT64_MAX);
    EXPECT_EQ(unpacked.nonce(), UINT16_MAX);
}

#if SEDSNET_FEATURE_STD
TEST(WireFormatEndpointDecode, EndpointEncodingsRoundTripAndRejectNoncanonicalLists) {
    test::ensure_common_test_schema();
    DataEndpoint two[] = {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")};
    const float vals[] = {1.0f, 2.0f, 3.0f};
    for (size_t n : {size_t{1}, size_t{2}}) {
        std::span<const DataEndpoint> eps(two, n);
        Packet pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 5).value();
        SharedSlice<uint8_t> bytes = pack_packet(pkt);
        EXPECT_EQ(bytes[0] & FLAG_ENDPOINTS_MASK, n == 1 ? ENDPOINTS_ONE : ENDPOINTS_LIST);
        EXPECT_EQ(bytes.size(), packet_wire_size(pkt));
        Packet back = unpack_packet(bytes).value();
        EXPECT_EQ(back.packet_id(), pkt.packet_id());
        EXPECT_EQ(packet_id_from_wire(bytes).value(), pkt.packet_id());
    }
    // A counted list of one ID is not canonical (0x20 encodes it).
    Packet pkt =
        Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, std::span<const DataEndpoint>(two, 1), 5).value();
    SharedSlice<uint8_t> bytes = pack_packet(pkt);
    std::span<const uint8_t> data = bytes.span().first(bytes.size() - 4);
    FrameHeader header = parse_frame_header(data).value();
    size_t id_at = header.static_end - header.endpoint_list->size();
    std::vector<uint8_t> listed{static_cast<uint8_t>((data[0] & ~FLAG_ENDPOINTS_MASK) | ENDPOINTS_LIST)};
    listed.insert(listed.end(), data.begin() + 1, data.begin() + static_cast<std::ptrdiff_t>(id_at));
    listed.push_back(1);
    listed.insert(listed.end(), data.begin() + static_cast<std::ptrdiff_t>(id_at), data.end());
    append_crc32(listed);
    EXPECT_TRUE(unpack_packet(listed).is_err());
    // Both endpoint bits set is a side-transport marker, never a frame.
    std::vector<uint8_t> marker(data.begin(), data.end());
    marker[0] |= FLAG_ENDPOINTS_MASK;
    append_crc32(marker);
    EXPECT_TRUE(unpack_packet(marker).is_err());
    EXPECT_TRUE(peek_envelope(marker).is_err());
}
#endif

// ---- bootstrap_compression_tests.rs ----

TEST(WireFormatBootstrapCompression, BootstrapPayloadsRemainDecodableWithoutOptionalCompression) {
    std::vector<uint8_t> raw(4096, 'A');
    SharedSlice<uint8_t> payload = SharedSlice<uint8_t>::from_vector(raw);
    EXPECT_TRUE(payload_compression::compress_if_beneficial(payload).compressed);
    DataEndpoint disc[] = {DataEndpoint::DISCOVERY};
    for (DataType ty : {DataType::DISCOVERY_SCHEMA, DataType::DISCOVERY_TOPOLOGY, DataType::MANAGED_VARIABLE_VALUE}) {
        Packet packet = Packet::make(ty, disc, "HOST", 123, payload).value();
        SharedSlice<uint8_t> wire = pack_packet(packet);
        EXPECT_EQ(wire[0] & FLAG_COMPRESSED_PAYLOAD, 0) << ty.debug_string();
        EXPECT_EQ(packet_wire_size(packet), wire.size());
        EXPECT_EQ(vec(unpack_packet(wire).value().payload()), raw);
    }
}

TEST(WireFormatBootstrapCompression, OrdinaryDataKeepsOptionalPayloadCompression) {
    std::vector<uint8_t> raw(4096, 'A');
    DataEndpoint te[] = {DataEndpoint::TELEMETRY_ERROR};
    Packet packet =
        Packet::make(DataType::TELEMETRY_ERROR, te, "HOST", 123, SharedSlice<uint8_t>::from_vector(raw)).value();
    SharedSlice<uint8_t> wire = pack_packet(packet);
    EXPECT_NE(wire[0] & FLAG_COMPRESSED_PAYLOAD, 0);
    EXPECT_EQ(packet_wire_size(packet), wire.size());
    EXPECT_EQ(vec(unpack_packet(wire).value().payload()), raw);
}

}  // namespace
