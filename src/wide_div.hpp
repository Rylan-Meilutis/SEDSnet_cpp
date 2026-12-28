// Port of src/wide_div.rs: 128-by-64-bit division without 128-bit `/`.
#pragma once

#include <cstdint>
#include <optional>
#include <utility>

namespace sedsnet::wide_div {

/// `div_wide`: `(hi * 2^64 + lo) / d` and the remainder, or `nullopt` when
/// the quotient does not fit 64 bits (`hi >= d`, including `d == 0`).
std::optional<std::pair<uint64_t, uint64_t>> div_wide(uint64_t hi, uint64_t lo, uint64_t d);

}  // namespace sedsnet::wide_div
