// Port of src/discovery/codec.rs: length-checked string and integer readers
// shared by the discovery decoders.
#include "discovery.hpp"

#include "macros.hpp"

namespace sedsnet::discovery {

namespace {
size_t remaining(std::span<const uint8_t> payload, size_t cursor) {
    return payload.size() > cursor ? payload.size() - cursor : 0;
}
}  // namespace

namespace codec {

Result<std::string> decode_string(std::span<const uint8_t> payload, size_t& cursor, const char* label) {
    if (remaining(payload, cursor) < 4) return Err(TelemetryError::Unpack(label));
    size_t len = read_le<uint32_t>(payload.data() + cursor);
    cursor += 4;
    if (remaining(payload, cursor) < len) return Err(TelemetryError::Unpack(label));
    std::span<const uint8_t> raw = payload.subspan(cursor, len);
    cursor += len;
    if (!packet::detail::utf8_valid(raw)) return Err(TelemetryError::Unpack(label));
    return std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
}

Result<void> encode_string(std::vector<uint8_t>& payload, std::string_view value) {
    if (static_cast<uint64_t>(value.size()) > UINT32_MAX) return Err(TelemetryError::Pack("discovery schema string too long"));
    push_le<uint32_t>(payload, static_cast<uint32_t>(value.size()));
    payload.insert(payload.end(), value.begin(), value.end());
    return Ok();
}

Result<uint8_t> read_u8(std::span<const uint8_t> payload, size_t& cursor, const char* label) {
    if (remaining(payload, cursor) < 1) return Err(TelemetryError::Unpack(label));
    uint8_t out = payload[cursor];
    cursor += 1;
    return out;
}

Result<uint32_t> read_u32(std::span<const uint8_t> payload, size_t& cursor, const char* label) {
    if (remaining(payload, cursor) < 4) return Err(TelemetryError::Unpack(label));
    uint32_t out = read_le<uint32_t>(payload.data() + cursor);
    cursor += 4;
    return out;
}

Result<void> skip_string(std::span<const uint8_t> payload, size_t& cursor, const char* label) {
    SEDS_TRY_ASSIGN(uint32_t len32, read_u32(payload, cursor, label));
    size_t len = len32;
    if (remaining(payload, cursor) < len) return Err(TelemetryError::Unpack(label));
    cursor += len;
    return Ok();
}

Result<std::string_view> borrowed_schema_string(std::span<const uint8_t> payload, size_t& cursor,
                                                const char* label) {
    SEDS_TRY_ASSIGN(uint32_t len32, read_u32(payload, cursor, label));
    size_t len = len32;
    if (len > SIZE_MAX - cursor) return Err(TelemetryError::Unpack(label));
    size_t end = cursor + len;
    if (end > payload.size()) return Err(TelemetryError::Unpack(label));
    std::span<const uint8_t> bytes = payload.subspan(cursor, len);
    cursor = end;
    if (!packet::detail::utf8_valid(bytes)) return Err(TelemetryError::Unpack(label));
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

}  // namespace codec

}  // namespace sedsnet::discovery
