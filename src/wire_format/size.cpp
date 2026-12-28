// Port of src/wire_format/size.rs: wire size helpers, packet ID extraction
// and payload compression.
#include "wire_format.hpp"
#include "zstd_codec.hpp"

namespace sedsnet::wire_format {

namespace {

Result<uint64_t> packet_id_from_data(std::span<const uint8_t> data) {
    SEDS_TRY_ASSIGN(auto parts, routing_parts(data));
    const RoutingEnvelope& envelope = parts.first;
    const FrameHeader& header = parts.second;
    uint8_t flags = header.flags;
    bool payload_is_compressed = (flags & FLAG_COMPRESSED_PAYLOAD) != 0;
    if (header.reliable && (header.reliable->flags & RELIABLE_FLAG_ACK_ONLY) != 0) {
        return Err(TelemetryError::Unpack("reliable control frame"));
    }
    std::span<const uint8_t> region = data.subspan(header.payload_off);
    size_t dsz = header.size.value_or(region.size());
    std::vector<uint8_t> payload_wire_owned;
    std::span<const uint8_t> payload_wire = region;
    if ((flags & FLAG_E2E_ENCRYPTED_PAYLOAD) != 0) {
        ByteReader r(data, header.payload_off);
        SEDS_TRY_ASSIGN(payload_wire_owned, read_encrypted_payload(r, data.first(header.payload_off), dsz));
        payload_wire = payload_wire_owned;
    }
    if (payload_is_compressed && payload_wire.empty()) return Err(TelemetryError::Unpack("short buffer"));
    std::vector<uint8_t> payload_decompressed;
    std::span<const uint8_t> payload_bytes;
    if (payload_is_compressed) {
        SEDS_TRY_ASSIGN(payload_decompressed, payload_compression::decompress(payload_wire, dsz));
        payload_bytes = payload_decompressed;
    } else {
        if (payload_wire.size() != dsz) return Err(TelemetryError::Unpack("payload length mismatch"));
        payload_bytes = payload_wire;
    }
    return packet_identity_hash(envelope, header.nonce, dsz, payload_bytes);
}

}  // namespace

size_t header_size_bytes(const Packet& pkt) {
    uint32_t source_address = packet::sender_address_u32(pkt.sender());
    return 1 + uleb128_size(pkt.data_type().as_u32()) + uleb128_size(source_address) +
           (pkt.time_epoch() != 0 ? uleb128_size(pkt.time_epoch()) : 0) + uleb128_size(pkt.timestamp()) +
           (pkt.nonce() != 0 ? uleb128_size(pkt.nonce()) : 0);
}

size_t packet_wire_size(const Packet& pkt) {
    auto shape = pkt.wire_shape();
    auto targets = pkt.wire_target_senders();
    size_t contract_len = (shape || !targets.empty()) ? contract_field_size(shape, targets) : 0;
    size_t endpoint_len = packet_endpoints_explicit(pkt, shape, targets) ? endpoint_field_size(pkt.endpoints()) : 0;
    WirePayload payload_wire = payload_for_wire(pkt);
    size_t reliable_len =
        (is_reliable_type(pkt.data_type()) ? reliable_wire_size(ReliableHeader{RELIABLE_FLAG_UNSEQUENCED, 0, 0}) : 0) +
        (type_carries_origin(pkt.data_type().as_u32()) ? origin_wire_size(pkt.reliable_origin()) : 0);
    return header_size_bytes(pkt) + endpoint_len + contract_len + reliable_len +
           (payload_wire.compressed ? uleb128_size(pkt.data_size()) : 0) + payload_wire.bytes().size() + CRC32_BYTES;
}

Result<uint64_t> packet_id_from_wire(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto data, verify_crc32(buf));
    return packet_id_from_data(data);
}

Result<uint64_t> packet_id_from_wire_unchecked(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto data, admitted_data(buf));
    return packet_id_from_data(data);
}

namespace payload_compression {

WirePayload compress_if_beneficial(std::span<const uint8_t> payload) {
    WirePayload raw;
    raw.view = payload;
    if (payload.size() < config::runtime_payload_compress_threshold()) return raw;
    size_t max_output = payload.size() >= 2 ? payload.size() - 2 : 0;
    if (payload.empty() || max_output == 0) return raw;
    std::vector<uint8_t> out(max_output, 0);
    auto written = zstd_codec::compress(payload, out, 1);
    if (!written) return raw;
    out.resize(*written);
    if (out.size() + 1 >= payload.size()) return raw;
    WirePayload compressed;
    compressed.compressed = true;
    compressed.owned = std::move(out);
    return compressed;
}

Result<std::vector<uint8_t>> decompress(std::span<const uint8_t> compressed, size_t expected_len) {
    std::vector<uint8_t> out(expected_len, 0);
    auto written = zstd_codec::decompress(compressed, out);
    if (!written) return Err(TelemetryError::Unpack("decompression failed"));
    if (*written != expected_len) return Err(TelemetryError::Unpack("decompressed size mismatch"));
    return out;
}

}  // namespace payload_compression

}  // namespace sedsnet::wire_format
