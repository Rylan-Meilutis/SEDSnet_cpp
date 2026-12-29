// Port of upstream tests/support/side_chunk.rs: side-transport chunk frames
// (kind 0x61) for the integration tests:
// `0x61 | transfer u16 LE | ULEB128 position | bytes | CRC32 LE`, where
// position = total * (total - 1) / 2 + index.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "crc32.hpp"

namespace sedsnet_alloc_test::side_chunk {

/// A chunk frame; `transfer` is truncated to its 16-bit wire form.
inline std::vector<uint8_t> chunk_frame(uint32_t transfer, uint16_t index, uint16_t total,
                                        std::span<const uint8_t> payload) {
    std::vector<uint8_t> out{0x61};
    const auto t = static_cast<uint16_t>(transfer);
    out.push_back(static_cast<uint8_t>(t & 0xff));
    out.push_back(static_cast<uint8_t>(t >> 8));
    uint64_t position = uint64_t{total} * (uint64_t{total} - 1) / 2 + uint64_t{index};
    while (true) {
        auto byte = static_cast<uint8_t>(position & 0x7f);
        position >>= 7;
        if (position == 0) {
            out.push_back(byte);
            break;
        }
        out.push_back(byte | 0x80);
    }
    out.insert(out.end(), payload.begin(), payload.end());
    uint32_t crc = sedsnet::crc32::crc32(out);
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(crc >> (8 * i)));
    return out;
}

}  // namespace sedsnet_alloc_test::side_chunk
