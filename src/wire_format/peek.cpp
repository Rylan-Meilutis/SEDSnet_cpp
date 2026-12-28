// Port of src/wire_format/peek.rs: header-only peeks, target sender sets
// and in-place header rewrites.
#include <algorithm>

#include "wire_format.hpp"

namespace sedsnet::wire_format {

namespace {

std::optional<std::pair<uint32_t, uint32_t>> prefix_type_and_source(std::span<const uint8_t> buf) {
    ByteReader reader(buf);
    auto first = reader.read_bytes(1);
    if (first.is_err() || is_marker_byte(first.value()[0])) return std::nullopt;
    auto ty_raw = read_uleb128(reader);
    if (ty_raw.is_err()) return std::nullopt;
    auto ty = data_type_id_from_wire(ty_raw.value());
    if (ty.is_err()) return std::nullopt;
    auto source = read_uleb128(reader);
    if (source.is_err() || source.value() > UINT32_MAX) return std::nullopt;
    return std::make_pair(ty.value(), static_cast<uint32_t>(source.value()));
}

RoutingFrameInfo frame_info_from_parts(std::span<const uint8_t> data, RoutingEnvelope envelope,
                                       const FrameHeader& header) {
    RoutingFrameInfo info;
    info.envelope = std::move(envelope);
    info.reliable = header.reliable;
    info.origin_ = header.origin;
    info.empty_payload = header.size.value_or(0) == 0 && data.size() == header.payload_off;
    info.payload_offset = header.payload_off;
    info.nonce = header.nonce;
    return info;
}

Result<RoutingFrameInfo> routing_frame_info(std::span<const uint8_t> data) {
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    return frame_info_from_parts(data, std::move(parts.first), parts.second);
}

}  // namespace

uint64_t packet_identity_hash(const RoutingEnvelope& envelope, uint16_t nonce, size_t dsz,
                              std::span<const uint8_t> payload) {
    using packet::hash_bytes_u64;
    uint64_t h = 0x9E3779B97F4A7C15ull;
    auto hash_le = [&h](auto value) {
        uint8_t buf[sizeof(value)];
        write_le(value, buf);
        h = hash_bytes_u64(h, std::span<const uint8_t>(buf, sizeof(value)));
    };
    hash_le(envelope.source_address);
    hash_le(envelope.ty.value);
    envelope.for_each_endpoint([&](DataEndpoint ep) { hash_le(ep.value); });
    hash_le(envelope.timestamp_ms);
    hash_le(nonce);
    hash_le(static_cast<uint64_t>(dsz));
    if (envelope.time_epoch != 0) hash_le(envelope.time_epoch);
    return hash_bytes_u64(h, payload);
}

bool frame_is_sealed(std::span<const uint8_t> buf) {
    return !buf.empty() && !is_marker_byte(buf[0]) && (buf[0] & FLAG_E2E_ENCRYPTED_PAYLOAD) != 0;
}

std::optional<DataType> scheduling_type(std::span<const uint8_t> buf) {
    ByteReader reader(buf.first(std::min<size_t>(buf.size(), 12)));
    auto first = reader.read_bytes(1);
    if (first.is_err() || is_marker_byte(first.value()[0])) return std::nullopt;
    auto raw = read_uleb128(reader);
    if (raw.is_err()) return std::nullopt;
    auto id = data_type_id_from_wire(raw.value());
    if (id.is_err()) return std::nullopt;
    return DataType(id.value());
}

std::optional<uint32_t> chunked_schema_source(std::span<const uint8_t> prefix) {
    auto ts = prefix_type_and_source(prefix);
    if (!ts || ts->first != DataType::DISCOVERY_SCHEMA.as_u32()) return std::nullopt;
    return ts->second;
}

Result<RoutingEnvelope> peek_routing_envelope(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto data, verify_crc32(buf));
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    return std::move(parts.first);
}

Result<RoutingEnvelope> peek_routing_envelope_unchecked(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto data, admitted_data(buf));
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    return std::move(parts.first);
}

TargetSenderSet TargetSenderSet::skip(size_t count) const {
    if (!encoded) return Hashes(count <= hashes.size() ? hashes.subspan(count) : std::span<const uint64_t>());
    size_t bytes_skip = count > SIZE_MAX / 8 ? SIZE_MAX : count * 8;
    return Encoded(bytes_skip <= bytes.size() ? bytes.subspan(bytes_skip) : std::span<const uint8_t>());
}

std::vector<uint64_t> TargetSenderSet::iter() const {
    std::vector<uint64_t> out(hashes.begin(), hashes.end());
    for (size_t off = 0; off + 8 <= bytes.size(); off += 8) out.push_back(read_le<uint64_t>(bytes.data() + off));
    return out;
}

bool TargetSenderSet::contains(uint64_t target) const {
    if (!encoded) return std::find(hashes.begin(), hashes.end(), target) != hashes.end();
    for (size_t off = 0; off + 8 <= bytes.size(); off += 8) {
        if (read_le<uint64_t>(bytes.data() + off) == target) return true;
    }
    return false;
}

Result<std::optional<std::pair<uint32_t, std::span<const uint8_t>>>> peek_plain_discovery_payload_unchecked(
    std::span<const uint8_t> buf, DataType expected) {
    using Out = std::optional<std::pair<uint32_t, std::span<const uint8_t>>>;
    auto ts = prefix_type_and_source(buf);
    if (!ts || ts->first != expected.as_u32()) return Out();
    SEDS_TRY_ASSIGN(auto data, admitted_data(buf));
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    const RoutingEnvelope& envelope = parts.first;
    const FrameHeader& header = parts.second;
    if (envelope.ty != expected || (header.flags & FLAGS_SIZED_PAYLOAD) != 0 || envelope.target_sender_count() != 0 ||
        (envelope.wire_shape && !(*envelope.wire_shape == message_meta(expected).element))) {
        return Out();
    }
    if (header.reliable) {
        const ReliableHeader& reliable = *header.reliable;
        if (reliable.flags != RELIABLE_FLAG_UNSEQUENCED || reliable.seq != 0 || reliable.ack != 0) return Out();
    }
    return Out(std::make_pair(envelope.source_address, data.subspan(header.payload_off)));
}

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
Result<RoutingFrameInfo> peek_latest_plain_frame_info(std::span<const uint8_t> buf) {
    if (buf.empty() || (buf[0] & (FLAGS_SIZED_PAYLOAD | FLAG_RELIABLE_HEADER_PRESENT)) != 0 || is_marker_byte(buf[0])) {
        return Err(TelemetryError::BadArg());
    }
    SEDS_TRY_ASSIGN(auto data, admitted_data(buf));
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    const RoutingEnvelope& envelope = parts.first;
    const FrameHeader& header = parts.second;
    if (envelope.has_reliable_header || envelope.wire_shape || !envelope.targets.empty() ||
        envelope.endpoints().empty()) {
        return Err(TelemetryError::BadArg());
    }
    auto meta = config::try_get_message_meta(envelope.ty);
    if (!meta) return Err(TelemetryError::InvalidType());
    SEDS_TRY(Packet::validate_payload_against_element(meta->element, data.subspan(header.payload_off)));
    return frame_info_from_parts(data, std::move(parts.first), header);
}
#endif

Result<RoutingFrameInfo> peek_routing_frame_info(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto data, verify_crc32(buf));
    return routing_frame_info(data);
}

Result<RoutingFrameInfo> peek_routing_frame_info_unchecked(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto data, admitted_data(buf));
    return routing_frame_info(data);
}

Result<TelemetryFrameInfo> peek_frame_info_inner(std::span<const uint8_t> data) {
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    return TelemetryFrameInfo{parts.first.into_owned(), parts.second.reliable};
}

Result<TelemetryFrameInfo> peek_frame_info(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto data, verify_crc32(buf));
    return peek_frame_info_inner(data);
}

Result<TelemetryFrameInfo> peek_frame_info_unchecked(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto split, split_crc32(buf));
    return peek_frame_info_inner(split.first);
}

#if SEDSNET_FEATURE_STD
Result<std::optional<size_t>> reliable_header_offset(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto span, reliable_header_span(buf));
    if (!span) return std::optional<size_t>();
    return std::optional<size_t>(span->offset);
}
#endif

Result<std::optional<ReliableSpan>> reliable_header_span(std::span<const uint8_t> buf) {
    if (buf.size() < CRC32_BYTES + 1) return Err(TelemetryError::Unpack("short prelude"));
    SEDS_TRY_ASSIGN(FrameHeader header, parse_frame_header(buf.first(buf.size() - CRC32_BYTES)));
    if (!header.reliable) return std::optional<ReliableSpan>();
    return std::optional<ReliableSpan>(
        ReliableSpan{header.reliable_off, header.origin_off - header.reliable_off, *header.reliable});
}

Result<bool> rewrite_reliable_header(std::span<uint8_t> buf, uint8_t flags, uint32_t seq, uint32_t ack) {
    SEDS_TRY_ASSIGN(auto span, reliable_header_span(buf));
    if (!span) return false;
    ReliableHeader hdr{flags, seq, ack};
    if (reliable_wire_size(hdr) != span->len) {
        return Err(TelemetryError::Unpack("reliable header rewrite changes wire size"));
    }
    size_t data_len = buf.size() - CRC32_BYTES;
    std::array<uint8_t, 24> scratch{};
    HeaderWriter encoded(scratch, span->len);
    write_reliable_header_encoded(hdr, encoded);
    auto written = encoded.written();
    std::copy(written.begin(), written.end(), buf.begin() + static_cast<std::ptrdiff_t>(span->offset));
    uint32_t crc = crc32_bytes(buf.first(data_len));
    write_le<uint32_t>(crc, buf.data() + data_len);
    return true;
}

Result<std::optional<SharedSlice<uint8_t>>> with_reliable_origin(std::span<const uint8_t> buf, ReliableOrigin origin) {
    if (buf.size() < CRC32_BYTES + 1) return Err(TelemetryError::Unpack("short prelude"));
    size_t data_len = buf.size() - CRC32_BYTES;
    SEDS_TRY_ASSIGN(FrameHeader header, parse_frame_header(buf.first(data_len)));
    if (!header.has_origin_field()) return std::optional<SharedSlice<uint8_t>>();
    std::array<uint8_t, 4> scratch{};
    HeaderWriter encoded(scratch, 4);
    write_origin(origin, encoded);
    return std::optional<SharedSlice<uint8_t>>(join_frame_parts_with_crc(
        {buf.first(header.origin_off), encoded.written(), buf.subspan(header.payload_off, data_len - header.payload_off)}));
}

Result<std::optional<SharedSlice<uint8_t>>> rewrite_reliable_header_owned(std::span<const uint8_t> buf, uint8_t flags,
                                                                 uint32_t seq, uint32_t ack) {
    SEDS_TRY_ASSIGN(auto span, reliable_header_span(buf));
    if (!span) return std::optional<SharedSlice<uint8_t>>();
    size_t data_len = buf.size() - CRC32_BYTES;
    ReliableHeader hdr{flags, seq, ack};
    std::array<uint8_t, 24> scratch{};
    HeaderWriter encoded(scratch, reliable_wire_size(hdr));
    write_reliable_header_encoded(hdr, encoded);
    size_t tail = span->offset + span->len;
    return std::optional<SharedSlice<uint8_t>>(join_frame_parts_with_crc(
        {buf.first(span->offset), encoded.written(), buf.subspan(tail, data_len - tail)}));
}

}  // namespace sedsnet::wire_format
