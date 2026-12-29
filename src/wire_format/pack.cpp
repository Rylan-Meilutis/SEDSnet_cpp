// Port of src/wire_format/pack.rs: packet packing (encode) paths.
#include <cstdlib>
#include "platform.hpp"

#include "discovery.hpp"
#include "memory_admission.hpp"
#include "wire_format.hpp"

namespace sedsnet::wire_format {

namespace {

WirePayload payload_for_encoding(const Packet& pkt, bool compression_allowed) {
    if (!compression_allowed || discovery::is_discovery_type(pkt.data_type())) {
        WirePayload out;
        out.view = pkt.payload();
        return out;
    }
    return payload_compression::compress_if_beneficial(pkt.payload());
}

SharedSlice<uint8_t> pack_packet_inner(const Packet& pkt, std::optional<ReliableHeader> reliable) {
    auto r = pack_packet_inner_with_contract(pkt, reliable, pkt.wire_shape(), pkt.wire_target_senders(), std::nullopt);
    if (r.is_err()) SEDSNET_PANIC("plaintext packet packing failed");  // "plaintext packet packing failed"
    return std::move(r).value();
}

}  // namespace

SharedSlice<uint8_t> pack_packet(const Packet& pkt) {
    if (is_reliable_type(pkt.data_type())) {
        return pack_packet_with_reliable(pkt, ReliableHeader{RELIABLE_FLAG_UNSEQUENCED, 0, 0});
    }
    return pack_packet_inner(pkt, std::nullopt);
}

SharedSlice<uint8_t> pack_packet_with_reliable(const Packet& pkt, ReliableHeader header) {
    return pack_packet_inner(pkt, header);
}

SharedSlice<uint8_t> pack_reliable_ack(std::string_view sender, DataType ty, uint64_t timestamp_ms, uint32_t ack) {
    uint32_t source_address = source_address_for_sender(sender);
    std::array<uint8_t, 48> scratch{};
    HeaderWriter out(scratch, 0);
    out.push(ENDPOINTS_LIST | FLAG_RELIABLE_HEADER_PRESENT);
    write_uleb128(ty.as_u32(), out);
    write_uleb128(source_address, out);
    write_uleb128(0, out);  // endpoint count
    write_uleb128(timestamp_ms, out);
    write_reliable_header_encoded(ReliableHeader{RELIABLE_FLAG_ACK_ONLY, 0, ack}, out);
    return join_frame_with_crc(out.written(), {});
}

WirePayload payload_for_wire(const Packet& pkt) { return payload_for_encoding(pkt, true); }

Result<SharedSlice<uint8_t>> pack_packet_with_wire_contract(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                                   std::optional<MessageElement> shape,
                                                   std::span<const uint64_t> target_senders) {
    return pack_packet_inner_with_contract(pkt, reliable, shape, target_senders, std::nullopt);
}

Result<SharedSlice<uint8_t>> pack_packet_inner_with_contract(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                                    std::optional<MessageElement> shape,
                                                    std::span<const uint64_t> target_senders,
                                                    std::optional<E2eSealConfig> e2e) {
    return detail::with_packet_frame_parts<SharedSlice<uint8_t>>(
        pkt, reliable, shape, target_senders, e2e, true,
        [](std::span<const uint8_t> header, std::span<const uint8_t> payload) -> Result<SharedSlice<uint8_t>> {
            return join_frame_with_crc(header, payload);
        });
}

Result<SharedSlice<uint8_t>> pack_routed_packet(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                       std::optional<MessageElement> shape, std::span<const uint64_t> target_senders,
                                       std::optional<E2eSealConfig> e2e) {
    return detail::with_packet_frame_parts<SharedSlice<uint8_t>>(
        pkt, reliable, shape, target_senders, e2e, false,
        [](std::span<const uint8_t> header, std::span<const uint8_t> payload) -> Result<SharedSlice<uint8_t>> {
            return join_frame_with_crc(header, payload);
        });
}

Result<std::optional<SharedSlice<uint8_t>>> payload_encoding_for_side(std::span<const uint8_t> raw, bool allowed,
                                                             size_t max_decoded_bytes) {
    using Out = std::optional<SharedSlice<uint8_t>>;
    if (raw.empty()) return Err(TelemetryError::Unpack("short prelude"));
    uint8_t flags = raw[0];
    bool compressed = (flags & FLAG_COMPRESSED_PAYLOAD) != 0;
    if ((flags & FLAG_E2E_ENCRYPTED_PAYLOAD) != 0) {
        if (compressed && !allowed) {
            return Err(TelemetryError::Io("opaque compressed payload requires codec-capable peers"));
        }
        return Out();
    }
    if (!compressed && !allowed) return Out();
    if (!compressed && raw.size() < config::runtime_payload_compress_threshold()) return Out();
    SEDS_TRY_ASSIGN(auto data, admitted_data(raw));
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    const RoutingEnvelope& envelope = parts.first;
    const FrameHeader& header = parts.second;
    allowed = allowed && !discovery::is_discovery_type(envelope.ty);
    std::span<const uint8_t> payload = data.subspan(header.payload_off);
    if (compressed == allowed) return Out();
    size_t logical = header.size.value_or(payload.size());
    if (!compressed && logical < config::runtime_payload_compress_threshold()) return Out();
    size_t header_len = header.payload_off;
    constexpr size_t isize_max = static_cast<size_t>(PTRDIFF_MAX);
    if (logical > max_decoded_bytes || logical > isize_max - header_len - CRC32_BYTES - 10) {
        if (!compressed) return Out();
        return Err(TelemetryError::Io("payload exceeds routing memory budget"));
    }
    using config::tuning_detail::saturating_add;
    using config::tuning_detail::saturating_mul;
    size_t bytes = saturating_add(saturating_add(saturating_mul(logical, 2), saturating_mul(header_len, 2)), 64);
    size_t largest = saturating_add(saturating_add(saturating_add(logical, header_len), CRC32_BYTES), 32);
    auto admitted = memory_admission::check(bytes, largest);
    if (admitted.is_err()) {
        if (!compressed) return Out();
        return Err(std::move(admitted).error());
    }
    uint8_t new_flags;
    std::vector<uint8_t> new_payload;
    if (compressed) {
        new_flags = flags & static_cast<uint8_t>(~FLAG_COMPRESSED_PAYLOAD);
        SEDS_TRY_ASSIGN(new_payload, payload_compression::decompress(payload, logical));
    } else {
        WirePayload value = payload_compression::compress_if_beneficial(payload);
        if (!value.compressed) return Out();
        new_flags = flags | FLAG_COMPRESSED_PAYLOAD;
        new_payload = std::move(value.owned);
    }
    std::array<uint8_t, HEADER_STACK_BYTES> scratch{};
    HeaderWriter prefix(scratch, header_len + 10);
    prefix.push(new_flags);
    prefix.extend_from_slice(data.subspan(1, header.static_end - 1));
    write_uleb128(header.timestamp_ms, prefix);
    if ((new_flags & FLAGS_SIZED_PAYLOAD) != 0) write_uleb128(logical, prefix);
    if (header.nonce != 0) write_uleb128(header.nonce, prefix);
    prefix.extend_from_slice(data.subspan(header.reliable_off, header.payload_off - header.reliable_off));
    return Out(join_frame_with_crc(prefix.written(), new_payload));
}

Result<size_t> decoded_frame_upper_bound(std::span<const uint8_t> raw) {
    SEDS_TRY_ASSIGN(auto data, admitted_data(raw));
    SEDS_TRY_ASSIGN(FrameHeader header, parse_frame_header(data));
    size_t logical = header.size.value_or(0);
    if (logical > SIZE_MAX - raw.size()) return Err(TelemetryError::Io("memory pressure"));
    return raw.size() + logical;
}

Result<std::optional<SharedSlice<uint8_t>>> payload_encoding_for_retention(std::span<const uint8_t> raw, size_t budget) {
    if (!raw.empty() && (raw[0] & 0x10) != 0) return std::optional<SharedSlice<uint8_t>>();
    return payload_encoding_for_side(raw, false, budget);
}

bool packet_endpoints_explicit(const Packet& pkt, std::optional<MessageElement> shape,
                               std::span<const uint64_t> target_senders) {
    bool carries_wire_contract = shape.has_value() || !target_senders.empty();
    bool endpoints_are_schema_default = endpoints_match_schema(pkt.data_type(), pkt.endpoints());
    DataType ty = pkt.data_type();
    bool fixed_control_endpoints = ty == DataType::RELIABLE_ACK || ty == DataType::RELIABLE_PARTIAL_ACK ||
                                   ty == DataType::RELIABLE_PACKET_REQUEST || ty == DataType::P2P_MESSAGE;
    return ty.value > DataType::P2P_MESSAGE.value || !endpoints_are_schema_default ||
           (carries_wire_contract && !fixed_control_endpoints);
}

size_t endpoint_field_size(std::span<const DataEndpoint> eps) {
    size_t count = unique_sorted_endpoints(eps).size();
    return endpoint_list_size(eps) + (count == 1 ? 0 : uleb128_size(count));
}

Result<void> detail::build_frame_parts(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                       std::optional<MessageElement> shape, std::span<const uint64_t> target_senders,
                                       std::optional<E2eSealConfig> e2e, bool compression_allowed, FrameParts& parts) {
    DataType ty = pkt.data_type();
    if (e2e && (ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
                ty == DataType::TIME_SYNC_RESPONSE)) {
        return Err(TelemetryError::BadArg());
    }
    bool carries_wire_contract = shape.has_value() || !target_senders.empty();
    bool endpoints_explicit = packet_endpoints_explicit(pkt, shape, target_senders);
    EndpointList unique = unique_sorted_endpoints(pkt.endpoints());
    size_t nep_unique = unique.size();
    if (nep_unique > UINT8_MAX) SEDSNET_PANIC("too many endpoints selected to fit the endpoint count");  // "too many endpoints selected to fit the endpoint count"
    size_t endpoint_bytes = endpoints_explicit ? endpoint_field_size(pkt.endpoints()) : 0;

    uint32_t source_address = source_address_for_sender(pkt.sender());

    parts.payload = payload_for_encoding(pkt, compression_allowed);
    bool payload_compressed = parts.payload.compressed;
    bool encrypted = e2e.has_value();
    bool sized = payload_compressed || encrypted;

    bool origin_field =
        type_carries_origin(ty.as_u32()) && (!reliable || (reliable->flags & RELIABLE_FLAG_ACK_ONLY) == 0);
    std::optional<ReliableOrigin> origin = pkt.reliable_origin();
    size_t reliable_len = (reliable ? reliable_wire_size(*reliable) : 0) + (origin_field ? origin_wire_size(origin) : 0);
    size_t contract_len = carries_wire_contract ? contract_field_size(shape, target_senders) : 0;
    size_t header_capacity = header_size_bytes(pkt) + endpoint_bytes + contract_len + reliable_len +
                             (sized ? uleb128_size(pkt.data_size()) : 0);

    HeaderWriter out(parts.stack, header_capacity);

    uint8_t flags = 0;
    if (payload_compressed) flags |= FLAG_COMPRESSED_PAYLOAD;
    if (carries_wire_contract) flags |= FLAG_WIRE_CONTRACT;
    if (pkt.nonce() != 0) flags |= FLAG_PACKET_NONCE;
    if (endpoints_explicit) flags |= nep_unique == 1 ? ENDPOINTS_ONE : ENDPOINTS_LIST;
    if (reliable) flags |= FLAG_RELIABLE_HEADER_PRESENT;
    if (encrypted) flags |= FLAG_E2E_ENCRYPTED_PAYLOAD;
    if (pkt.time_epoch() != 0) flags |= FLAG_TIME_EPOCH;
    out.push(flags);

    write_uleb128(ty.as_u32(), out);
    write_uleb128(source_address, out);
    if (pkt.time_epoch() != 0) write_uleb128(pkt.time_epoch(), out);
    if (endpoints_explicit) {
        if (nep_unique != 1) write_uleb128(nep_unique, out);
        for (DataEndpoint endpoint : unique) write_uleb128(endpoint.value, out);
    }
    if (carries_wire_contract) {
        write_uleb128(wire_contract_size(shape, target_senders), out);
        SEDS_TRY(write_wire_contract(shape, target_senders, reliable.has_value(), out));
    }
    write_uleb128(pkt.timestamp(), out);
    if (sized) write_uleb128(pkt.data_size(), out);
    if (pkt.nonce() != 0) write_uleb128(pkt.nonce(), out);
    if (reliable) write_reliable_header_encoded(*reliable, out);
    if (origin_field) write_origin(origin, out);

    std::span<const uint8_t> header = out.written();
    if (e2e) {
        std::span<const uint8_t> payload_wire = parts.payload.bytes();
        size_t capacity = header.size() + uleb128_size(e2e->key_id) + uleb128_size(payload_wire.size()) +
                          uleb128_size(E2E_NONCE_LEN) + E2E_NONCE_LEN + uleb128_size(E2E_TAG_CAP) + E2E_TAG_CAP +
                          payload_wire.size() + CRC32_BYTES;
        std::vector<uint8_t> frame;
        frame.reserve(capacity);
        frame.insert(frame.end(), header.begin(), header.end());
        SEDS_TRY(write_encrypted_payload(pkt, e2e->key_id, payload_wire, frame));
        parts.header = std::move(frame);
        parts.use_vector = true;
        parts.sealed = true;
        return Ok();
    }
    if (header.data() == parts.stack.data()) {
        parts.stack_len = header.size();
        parts.use_vector = false;
    } else {
        parts.header.assign(header.begin(), header.end());
        parts.use_vector = true;
    }
    return Ok();
}

}  // namespace sedsnet::wire_format
