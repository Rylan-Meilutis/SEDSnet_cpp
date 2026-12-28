// Port of src/side_transport.rs: the shared wire codec for router and relay
// side transports.
//
// A side frame is either a canonical frame or a side-transport frame. The
// first byte tells them apart: a canonical frame never has both
// endpoint-encoding bits (`0x60`) set in its flags byte, so every first byte
// with those bits set is a side-transport kind:
//
//   0x60          FULL     template id+generation | base delta | canonical data | CRC32
//   0x61          CHUNK    transfer id u16 LE | position | chunk bytes | CRC32
//   0x62/63/66/67 BUNDLE   see `wire_bundle`
//   0x68          REPAIR   FEC repair: block | k | r,j | tags | parity | CRC32 (see `fec`)
//   0x69          PIECE    split FEC repair: block | k | r,j | offset | [length] | slice | CRC32
//   0x6A          BATCH    delta batch (feature `batch-delta`), see `wire_bundle::batch`
//   0x70..=0x73   COMPACT  template id+generation | ts delta | [size] | [nonce] | payload | CRC32
//
// Integrity: every frame a side emits ends in a CRC32 of all its own prior
// bytes. A COMPACT frame also names its template's generation (three bits
// beside the template id). First bytes `0xE0..=0xFF` are never used by
// SEDSnet.
//
// The Rust submodules (assembly, frame, template, tx_progress) are private
// and re-exported into `side_transport`; their C++ homes are
// side_transport/{assembly,frame,template,tx_progress}.hpp, all in namespace
// `sedsnet::side_transport`. Include the one whose items you need (this
// header holds the items of side_transport.rs itself).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>
#include <utility>

#include "error.hpp"
#include "wire_format.hpp"

namespace sedsnet::side_transport {

/// `SIDE_TX_PROGRESS_TIMEOUT_MS`.
inline constexpr uint64_t SIDE_TX_PROGRESS_TIMEOUT_MS = 2000;
/// Template definition: a canonical frame plus its template id.
inline constexpr uint8_t SIDE_TRANSPORT_KIND_FULL = 0x60;
/// Fragment of a larger side frame.
inline constexpr uint8_t SIDE_TRANSPORT_KIND_CHUNK = 0x61;
/// Compact frame base value; bits 0x01 (compressed) and 0x02 (nonce) vary.
inline constexpr uint8_t SIDE_TRANSPORT_KIND_COMPACT = 0x70;
inline constexpr uint8_t SIDE_TRANSPORT_COMPACT_COMPRESSED = 0x01;
inline constexpr uint8_t SIDE_TRANSPORT_COMPACT_NONCE = 0x02;
inline constexpr uint8_t SIDE_TRANSPORT_FLAG_PAYLOAD_COMPRESSED = 0x01;
inline constexpr uint8_t SIDE_TRANSPORT_FLAG_PACKET_NONCE = 0x08;
/// Canonical flags carrying an explicit logical payload size.
inline constexpr uint8_t SIDE_TRANSPORT_FLAGS_SIZED = 0x11;
/// Chunk bytes besides the ULEB128 position: kind, a 16-bit transfer id and
/// the chunk's CRC32.
inline constexpr size_t SIDE_TRANSPORT_CHUNK_FIXED_BYTES = 1 + 2 + wire_format::CRC32_BYTES;
/// Smallest chunk overhead (a one-byte position, up to 15 chunks).
inline constexpr size_t SIDE_TRANSPORT_CHUNK_OVERHEAD = SIDE_TRANSPORT_CHUNK_FIXED_BYTES + 1;
/// A template's base timestamp moves (with a FULL frame) once a compact
/// delta would no longer fit three ULEB128 bytes (about 17 minutes).
inline constexpr uint64_t SIDE_TRANSPORT_MAX_TS_DELTA = (uint64_t{1} << 21) - 1;
/// Bits of the template generation beside the template id.
inline constexpr uint32_t TEMPLATE_GEN_BITS = 3;
inline constexpr uint8_t TEMPLATE_GEN_MASK = (1u << TEMPLATE_GEN_BITS) - 1;

/// `pack_template_base`: a template's base timestamp and generation, as the
/// side state keeps them.
constexpr uint64_t pack_template_base(uint64_t base, uint8_t generation) {
    return (base << TEMPLATE_GEN_BITS) | uint64_t(generation & TEMPLATE_GEN_MASK);
}

/// `unpack_template_base`: `(base, generation)`.
constexpr std::pair<uint64_t, uint8_t> unpack_template_base(uint64_t packed) {
    return {packed >> TEMPLATE_GEN_BITS, static_cast<uint8_t>(static_cast<uint8_t>(packed) & TEMPLATE_GEN_MASK)};
}

/// `side_frame_kind`: the kind of a side frame's first byte, or `nullopt`
/// for a canonical frame.
inline std::optional<uint8_t> side_frame_kind(std::span<const uint8_t> bytes) {
    if (bytes.empty()) return std::nullopt;
    uint8_t first = bytes[0];
    if (!wire_format::is_marker_byte(first)) return std::nullopt;
    return (first & 0xFC) == SIDE_TRANSPORT_KIND_COMPACT ? SIDE_TRANSPORT_KIND_COMPACT : first;
}

/// `zigzag`.
constexpr uint64_t zigzag(int64_t delta) {
    return (static_cast<uint64_t>(delta) << 1) ^ static_cast<uint64_t>(delta >> 63);
}

/// `unzigzag`.
constexpr int64_t unzigzag(uint64_t value) {
    return static_cast<int64_t>(value >> 1) ^ -static_cast<int64_t>(value & 1);
}

/// `chunk_triangle` (private upstream).
constexpr uint64_t chunk_triangle(uint64_t n) { return n * (n + 1) / 2; }

/// `chunk_position`: one ULEB128 value names both a chunk's index and the
/// transfer's chunk count: `total * (total - 1) / 2 + index`.
constexpr uint64_t chunk_position(uint16_t index, uint16_t total) {
    return chunk_triangle(uint64_t(total) - 1) + uint64_t(index);
}

/// `decode_chunk_position`: `(index, total)`, or `nullopt` when the value
/// names more than 65535 chunks.
std::optional<std::pair<uint16_t, uint16_t>> decode_chunk_position(uint64_t position);

/// `parse_chunk_header`: `(transfer id, index, total, header bytes)` of a
/// chunk body (the kind byte and CRC32 already removed and checked).
Result<std::tuple<uint32_t, uint16_t, uint16_t, size_t>> parse_chunk_header(std::span<const uint8_t> body);

/// `checked_chunk_body`: the body of a chunk frame (after its kind byte,
/// before its CRC32), when its CRC32 is intact.
Result<std::span<const uint8_t>> checked_chunk_body(std::span<const uint8_t> frame);

/// `chunk_layout`: payload bytes per chunk and chunk count for a `len`-byte
/// frame split into frames of at most `max_frame_bytes`.
Result<std::pair<size_t, uint16_t>> chunk_layout(size_t len, size_t max_frame_bytes);

/// `chunk_wire_overhead`: bytes the chunk headers of a `total`-chunk
/// transfer add on the wire.
size_t chunk_wire_overhead(uint16_t total);

/// `uleb128_len` (private upstream).
constexpr size_t uleb128_len(uint64_t value) {
    size_t len = 1;
    while (value >= 0x80) {
        value >>= 7;
        len += 1;
    }
    return len;
}

/// `chunk_transfer_id` (private upstream): the 16-bit transfer id of a
/// chunked frame, a stable content id including the sender, never zero.
std::array<uint8_t, 2> chunk_transfer_id(uint64_t hash);

// The `#[cfg(test)]` helpers of side_transport.rs (`test_chunk_frame`,
// `wrap_side_transport_frame`, `test_compact_frame`, `test_parse_chunk_frame`)
// live in tests/unit/side_transport_test_support.hpp.

}  // namespace sedsnet::side_transport
