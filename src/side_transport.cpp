// Port of src/side_transport.rs.
#include "side_transport.hpp"

#include "side_transport/template.hpp"

namespace sedsnet::side_transport {

std::optional<std::pair<uint16_t, uint16_t>> decode_chunk_position(uint64_t position) {
    // Largest n with T(n) <= position, n + 1 being the chunk count.
    uint64_t lo = 0;
    uint64_t hi = uint64_t(UINT16_MAX) - 1;
    while (lo < hi) {
        uint64_t mid = (lo + hi + 1) / 2;  // div_ceil(2)
        if (chunk_triangle(mid) <= position) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    uint64_t index = position - chunk_triangle(lo);
    uint64_t total = lo + 1;
    if (index < total) return std::make_pair(static_cast<uint16_t>(index), static_cast<uint16_t>(total));
    return std::nullopt;
}

Result<std::tuple<uint32_t, uint16_t, uint16_t, size_t>> parse_chunk_header(std::span<const uint8_t> body) {
    const auto SHORT = TelemetryError::Unpack("short side chunk frame");
    if (body.size() < 4) return Err(SHORT);
    uint32_t transfer = uint32_t(body[0]) | (uint32_t(body[1]) << 8);
    size_t off = 2;
    auto position = read_uleb128_local(body, off);
    if (position.is_err()) return Err(SHORT);
    auto decoded = decode_chunk_position(position.value());
    if (!decoded) return Err(TelemetryError::Unpack("invalid side chunk index"));
    if (off == body.size()) return Err(TelemetryError::Unpack("invalid side chunk index"));
    return std::make_tuple(transfer, decoded->first, decoded->second, off);
}

Result<std::span<const uint8_t>> checked_chunk_body(std::span<const uint8_t> frame) {
    if (frame.empty() || frame[0] != SIDE_TRANSPORT_KIND_CHUNK || frame.size() < 1 + wire_format::CRC32_BYTES + 4)
        return Err(TelemetryError::Unpack("short side chunk frame"));
    size_t data_len = frame.size() - wire_format::CRC32_BYTES;
    uint32_t crc = crc32_bytes(frame.first(data_len));
    for (size_t i = 0; i < 4; ++i) {
        if (static_cast<uint8_t>(crc >> (8 * i)) != frame[data_len + i])
            return Err(TelemetryError::Unpack("side chunk crc32 mismatch"));
    }
    return frame.subspan(1, data_len - 1);
}

Result<std::pair<size_t, uint16_t>> chunk_layout(size_t len, size_t max_frame_bytes) {
    for (size_t position_bytes = 1; position_bytes <= 5; ++position_bytes) {
        size_t overhead = SIDE_TRANSPORT_CHUNK_FIXED_BYTES + position_bytes;
        if (max_frame_bytes <= overhead) return Err(TelemetryError::BadArg());
        size_t budget = max_frame_bytes - overhead;
        size_t chunks = len / budget + (len % budget != 0 ? 1 : 0);
        if (chunks < 1) chunks = 1;
        if (chunks > UINT16_MAX) return Err(TelemetryError::PacketTooLarge("too many chunks"));
        uint16_t total = static_cast<uint16_t>(chunks);
        if (uleb128_len(chunk_position(static_cast<uint16_t>(total - 1), total)) <= position_bytes)
            return std::make_pair(budget, total);
    }
    return Err(TelemetryError::PacketTooLarge("too many chunks"));
}

size_t chunk_wire_overhead(uint16_t total) {
    size_t sum = 0;
    for (uint32_t index = 0; index < total; ++index)
        sum += SIDE_TRANSPORT_CHUNK_FIXED_BYTES + uleb128_len(chunk_position(static_cast<uint16_t>(index), total));
    return sum;
}

std::array<uint8_t, 2> chunk_transfer_id(uint64_t hash) {
    uint64_t folded = (hash >> 48) ^ (hash >> 32) ^ (hash >> 16) ^ hash;
    uint16_t id = static_cast<uint16_t>(folded);
    if (id < 1) id = 1;
    return {static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8)};
}

}  // namespace sedsnet::side_transport
