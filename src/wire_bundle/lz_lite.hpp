// Port of src/wire_bundle/lz_lite.rs (feature `batch-delta`): a small LZ77
// codec for batch bodies on microcontrollers.
//
//   stream   = sequence*
//   sequence = token | [ULEB128(lit - 15), lit >= 15] | literal bytes
//              | [ULEB128(offset - 1) | [ULEB128(match - 3 - 15), match - 3 >= 15]]
//   token    = min(lit, 15) << 4 | min(match - 3, 15)
//
// The decoder is told the raw length: a sequence whose literals end the
// output has no match part. Matches are at least 3 bytes and may overlap
// their own output (runs).
#pragma once

#if SEDSNET_FEATURE_BATCH_DELTA

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace sedsnet::wire_bundle::lz_lite {

/// `compress`: compress `input` (at most 65535 bytes) into `out` (appended).
void compress(std::span<const uint8_t> input, std::vector<uint8_t>& out);

/// `decompress`: exactly `raw_len` bytes from `input` into `out` (cleared
/// first). `false` (upstream `None`) when the stream is malformed, short,
/// or has bytes left.
bool decompress(std::span<const uint8_t> input, size_t raw_len, std::vector<uint8_t>& out);

}  // namespace sedsnet::wire_bundle::lz_lite

#endif
