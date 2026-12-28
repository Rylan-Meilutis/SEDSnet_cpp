// Port of src/varint.rs: bounded ULEB128 decoding.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "error.hpp"

namespace sedsnet::varint {

/// `read_u64`: decode a ULEB128 `u64` at `*off`, advancing it. Errors:
/// `Unpack("short read")` past the end, `Unpack("uleb128 too long")` for
/// more than ten bytes or a tenth byte above 1. The offset advances over
/// every byte read, also on error, exactly like upstream.
Result<uint64_t> read_u64(std::span<const uint8_t> buf, size_t& off);

/// The 32-bit-target decoder (`read_u64_32`), kept so tests can check both
/// decoders agree, as upstream's tests do.
Result<uint64_t> read_u64_32(std::span<const uint8_t> buf, size_t& off);

}  // namespace sedsnet::varint
