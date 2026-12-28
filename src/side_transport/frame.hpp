// PARTIAL PORT: src/side_transport/frame.rs — only `frame_with_crc_from_parts`
// (used by the canonical wire format) is ported. Still missing: the
// side-transport frame kinds, `frame_kind` / parsing helpers and every other
// item of frame.rs, plus the rest of src/side_transport.rs and
// src/side_transport/*.
#pragma once

#include <cstdint>
#include <initializer_list>
#include <span>

#include "shared_bytes.hpp"

namespace sedsnet::side_transport {

/// `frame_with_crc_from_parts`: one allocation holding `parts` back to back,
/// followed by the little-endian CRC-32 of all of them.
SharedBytes frame_with_crc_from_parts(std::span<const std::span<const uint8_t>> parts);
inline SharedBytes frame_with_crc_from_parts(std::initializer_list<std::span<const uint8_t>> parts) {
    return frame_with_crc_from_parts(std::span<const std::span<const uint8_t>>(parts.begin(), parts.size()));
}

}  // namespace sedsnet::side_transport
