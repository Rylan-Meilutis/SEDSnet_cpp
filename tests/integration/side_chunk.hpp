// Port of upstream tests/support/side_chunk.rs.
//
// Side-transport chunk frames (kind 0x61) for integration tests:
// `0x61 | transfer u16 LE | ULEB128 position | bytes | CRC32 LE`, where
// position = total * (total - 1) / 2 + index.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>
#include <vector>

#include "crc32.hpp"

namespace side_chunk {

/// A chunk frame; `transfer` is truncated to its 16-bit wire form.
inline std::vector<uint8_t> chunk_frame(uint32_t transfer, uint16_t index, uint16_t total,
                                        std::span<const uint8_t> payload) {
    std::vector<uint8_t> out{0x61};
    const auto wire_transfer = static_cast<uint16_t>(transfer);
    out.push_back(static_cast<uint8_t>(wire_transfer & 0xff));
    out.push_back(static_cast<uint8_t>(wire_transfer >> 8));
    uint64_t position = uint64_t{total} * (uint64_t{total} - 1) / 2 + uint64_t{index};
    for (;;) {
        const auto byte = static_cast<uint8_t>(position & 0x7f);
        position >>= 7;
        if (position == 0) {
            out.push_back(byte);
            break;
        }
        out.push_back(static_cast<uint8_t>(byte | 0x80));
    }
    out.insert(out.end(), payload.begin(), payload.end());
    // `crc32fast::hash`: the software CRC-32, whatever is installed.
    const uint32_t crc = sedsnet::crc32::crc32_software(out);
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(crc >> (8 * i)));
    return out;
}

/// `(transfer, index, total, payload)` of a chunk frame.
inline std::optional<std::tuple<uint32_t, uint16_t, uint16_t, std::span<const uint8_t>>> parse_chunk(
    std::span<const uint8_t> frame) {
    if (frame.empty() || frame[0] != 0x61 || frame.size() < 9) return std::nullopt;
    const auto body = frame.subspan(1, frame.size() - 1 - 4);
    const uint32_t transfer = uint32_t{body[0]} | (uint32_t{body[1]} << 8);
    uint64_t position = 0;
    unsigned shift = 0;
    size_t off = 2;
    for (;;) {
        if (off >= body.size()) return std::nullopt;
        const uint8_t byte = body[off];
        off += 1;
        position |= uint64_t{static_cast<uint8_t>(byte & 0x7f)} << shift;
        if ((byte & 0x80) == 0) break;
        shift += 7;
    }
    uint64_t total = 1;
    while (total * (total + 1) / 2 <= position) total += 1;
    const uint64_t index = position - total * (total - 1) / 2;
    return std::make_tuple(transfer, static_cast<uint16_t>(index), static_cast<uint16_t>(total), body.subspan(off));
}

}  // namespace side_chunk
