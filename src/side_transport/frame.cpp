// PARTIAL PORT: src/side_transport/frame.rs — only `frame_with_crc_from_parts`;
// see frame.hpp for what is still missing.
#include "side_transport/frame.hpp"

#include <cstring>

#include "crc32.hpp"

namespace sedsnet::side_transport {

SharedBytes frame_with_crc_from_parts(std::span<const std::span<const uint8_t>> parts) {
    size_t body_len = 0;
    for (const auto& part : parts) body_len += part.size();
    return SharedBytes::build(body_len + 4, [&](uint8_t* dst) {
        size_t off = 0;
        for (const auto& part : parts) {
            if (!part.empty()) std::memcpy(dst + off, part.data(), part.size());
            off += part.size();
        }
        // One CRC pass over the assembled body rather than one per part.
        crc32::Crc32 hasher;
        hasher.update(std::span<const uint8_t>(dst, body_len));
        uint32_t crc = hasher.finalize();
        for (int i = 0; i < 4; ++i) dst[body_len + i] = static_cast<uint8_t>(crc >> (8 * i));
    });
}

}  // namespace sedsnet::side_transport
