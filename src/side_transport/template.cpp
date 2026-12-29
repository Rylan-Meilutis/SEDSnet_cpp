// Port of src/side_transport/template.rs.
#include "side_transport/template.hpp"

#include "crc32.hpp"
#include "packet.hpp"
#include "side_transport/frame.hpp"
#include "varint.hpp"
#include "wire_format.hpp"

namespace sedsnet::side_transport {

std::optional<uint32_t> SideHeaderTemplate::source_address() const {
    size_t off = 0;
    auto h = header();
    if (read_uleb128_local(h, off).is_err()) return std::nullopt;
    auto src = read_uleb128_local(h, off);
    if (src.is_err() || src.value() > UINT32_MAX) return std::nullopt;
    return static_cast<uint32_t>(src.value());
}

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
bool SideHeaderTemplate::has_target_contract() const {
    std::vector<uint8_t> frame;
    frame.reserve(1 + header_.size() + 3);
    frame.push_back(base_flags);
    frame.insert(frame.end(), header_.begin(), header_.end());
    frame.push_back(0);  // timestamp
    frame.push_back(0);  // an unstamped origin field
    frame.push_back(0);
    auto parsed = wire_format::parse_frame_header(frame);
    if (parsed.is_err()) return true;
    const auto& contract = parsed.value().contract;
    return contract && !contract->empty() && ((*contract)[0] & 0x01) != 0;
}
#endif

std::optional<DataType> SideHeaderTemplate::data_type() const {
    size_t off = 0;
    auto id = read_uleb128_local(header(), off);
    if (id.is_err() || id.value() > UINT32_MAX) return std::nullopt;
    return DataType::try_from_u32(static_cast<uint32_t>(id.value()));
}

bool SideHeaderTemplate::is_ack() const {
    size_t off = 0;
    auto ty = read_uleb128_local(header(), off);
    return ty.is_ok() && (ty.value() == uint64_t(DataType::RELIABLE_ACK.as_u32()) ||
                          ty.value() == uint64_t(DataType::RELIABLE_PARTIAL_ACK.as_u32()));
}

uint32_t crc32_bytes(std::span<const uint8_t> data) { return crc32::crc32(data); }

void write_uleb128_local(uint64_t value, std::vector<uint8_t>& out) {
    for (;;) {
        uint8_t byte = static_cast<uint8_t>(value & 0x7F);
        value >>= 7;
        if (value != 0) byte |= 0x80;
        out.push_back(byte);
        if (value == 0) break;
    }
}

Result<SideFramePartsOwned> extract_side_header_template(std::span<const uint8_t> bytes) {
    SEDS_TRY_ASSIGN(auto parts, extract_side_header_template_view(bytes));
    return SideFramePartsOwned{parts.template_.into_owned(), parts.timestamp, parts};
}

Result<SideFrameParts> extract_side_header_template_view(std::span<const uint8_t> bytes) {
    if (bytes.size() < wire_format::CRC32_BYTES + 3) return Err(TelemetryError::Unpack("short buffer"));
    size_t data_len = bytes.size() - wire_format::CRC32_BYTES;
    auto data = bytes.first(data_len);
    SEDS_TRY_ASSIGN(auto header, wire_format::parse_frame_header(data));
    if (header.reliable) return Err(TelemetryError::Unpack("reliable frames have no side template"));
    uint8_t flags = header.flags;
    uint8_t base_flags =
        flags & static_cast<uint8_t>(~(SIDE_TRANSPORT_FLAG_PAYLOAD_COMPRESSED | SIDE_TRANSPORT_FLAG_PACKET_NONCE));
    auto static_header = data.subspan(1, header.static_end - 1);
    uint64_t hash = 0xD1B54A329C7E01F3ull;
    hash = packet::hash_bytes_u64(hash, std::span<const uint8_t>(&base_flags, 1));
    hash = packet::hash_bytes_u64(hash, static_header);
    SideFrameParts parts;
    parts.template_ = SideHeaderTemplateView{hash, base_flags, static_header};
    parts.ty = DataType(header.ty);
    parts.flags = flags;
    parts.timestamp = header.timestamp_ms;
    parts.size = header.size;
    parts.nonce = header.nonce;
    // The origin field (no reliable header here: it directly follows the
    // nonce) travels with the payload bytes, unchanged.
    parts.payload = data.subspan(header.origin_off);
    return parts;
}

SideHeaderBytes compact_frame_head(const SideFrameParts& parts, uint32_t template_id, uint8_t generation,
                                   uint64_t base) {
    SideHeaderBytes head;
    uint8_t kind = SIDE_TRANSPORT_KIND_COMPACT;
    if (parts.flags & SIDE_TRANSPORT_FLAG_PAYLOAD_COMPRESSED) kind |= SIDE_TRANSPORT_COMPACT_COMPRESSED;
    if (parts.flags & SIDE_TRANSPORT_FLAG_PACKET_NONCE) kind |= SIDE_TRANSPORT_COMPACT_NONCE;
    head.push(kind);
    head.uleb128((uint64_t(template_id) << TEMPLATE_GEN_BITS) | uint64_t(generation & TEMPLATE_GEN_MASK));
    head.uleb128(zigzag(static_cast<int64_t>(parts.timestamp - base)));
    if (parts.size) head.uleb128(static_cast<uint64_t>(*parts.size));
    if (parts.flags & SIDE_TRANSPORT_FLAG_PACKET_NONCE) head.uleb128(uint64_t(parts.nonce));
    return head;
}

Result<std::tuple<uint8_t, SideHeaderBytes, size_t>> compact_fields(const SideHeaderTemplate& tmpl,
                                                                    std::span<const uint8_t> bytes, size_t off,
                                                                    uint64_t base) {
    if (bytes.empty()) return Err(TelemetryError::Unpack("short side compact frame"));
    uint8_t kind = bytes[0];
    SEDS_TRY_ASSIGN(uint64_t raw_delta, read_uleb128_local(bytes, off));
    int64_t delta = unzigzag(raw_delta);
    uint64_t timestamp = base + static_cast<uint64_t>(delta);
    uint8_t flags = tmpl.base_flags;
    if (kind & SIDE_TRANSPORT_COMPACT_COMPRESSED) flags |= SIDE_TRANSPORT_FLAG_PAYLOAD_COMPRESSED;
    if (kind & SIDE_TRANSPORT_COMPACT_NONCE) flags |= SIDE_TRANSPORT_FLAG_PACKET_NONCE;
    SideHeaderBytes fields;
    fields.uleb128(timestamp);
    if (flags & SIDE_TRANSPORT_FLAGS_SIZED) {
        SEDS_TRY_ASSIGN(uint64_t size, read_uleb128_local(bytes, off));
        fields.uleb128(size);
    }
    if (flags & SIDE_TRANSPORT_FLAG_PACKET_NONCE) {
        SEDS_TRY_ASSIGN(uint64_t nonce, read_uleb128_local(bytes, off));
        fields.uleb128(nonce);
    }
    if (bytes.size() < off + wire_format::CRC32_BYTES) return Err(TelemetryError::Unpack("short side compact frame"));
    return std::make_tuple(flags, fields, off);
}

Result<SharedBytes> reconstruct_side_compact_frame(const SideHeaderTemplate& tmpl, std::span<const uint8_t> bytes,
                                                   size_t off, uint64_t base) {
    SEDS_TRY_ASSIGN(auto fields_tuple, compact_fields(tmpl, bytes, off, base));
    auto& [flags, fields, payload_off] = fields_tuple;
    size_t crc_at = bytes.size() - wire_format::CRC32_BYTES;
    return shared_bytes::convert<SharedBytes>(
        frame_with_crc_from_parts({std::span<const uint8_t>(&flags, 1), tmpl.header(), fields.as_slice(),
                                   bytes.subspan(payload_off, crc_at - payload_off)}));
}

}  // namespace sedsnet::side_transport
