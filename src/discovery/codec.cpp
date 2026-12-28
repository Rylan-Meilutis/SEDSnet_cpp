// PARTIAL PORT: src/discovery/codec.rs — only `read_u8`, `read_u32` and
// `borrowed_schema_string` are ported; see discovery.hpp.
#include "discovery.hpp"

#include "macros.hpp"

namespace sedsnet::discovery {

namespace codec {

Result<uint8_t> read_u8(std::span<const uint8_t> payload, size_t& cursor, const char* label) {
    if (payload.size() < cursor || payload.size() - cursor < 1) return Err(TelemetryError::Unpack(label));
    uint8_t out = payload[cursor];
    cursor += 1;
    return out;
}

Result<uint32_t> read_u32(std::span<const uint8_t> payload, size_t& cursor, const char* label) {
    if (payload.size() < cursor || payload.size() - cursor < 4) return Err(TelemetryError::Unpack(label));
    uint32_t out = read_le<uint32_t>(payload.data() + cursor);
    cursor += 4;
    return out;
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
