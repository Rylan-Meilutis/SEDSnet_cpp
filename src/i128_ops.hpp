// Arithmetic on `sedsnet::i128` (macros.hpp) for the code paths where
// upstream computes in Rust `i128`: time sync calendar conversion, the
// four-timestamp offset/delay math and the slewed clock's wide readings.
//
// C++-only helper (no upstream file): Rust has a native `i128`, and 32-bit
// GCC has no `__int128`, so the few operations upstream uses are spelled
// out here on the two-halves representation. All arithmetic wraps modulo
// 2^128 exactly like Rust's release-mode `i128` (upstream never relies on
// overflow in these paths; the values stay far inside the range).
#pragma once

#include <compare>
#include <cstdint>
#include <optional>

#include "macros.hpp"

namespace sedsnet {

/// `i128::from(i64)`.
constexpr i128 i128_from_i64(int64_t v) {
    i128 out;
    out.lo = static_cast<uint64_t>(v);
    out.hi = v < 0 ? -1 : 0;
    return out;
}
/// `i128::from(u64)`.
constexpr i128 i128_from_u64(uint64_t v) {
    i128 out;
    out.lo = v;
    out.hi = 0;
    return out;
}
/// `i128::MAX`.
constexpr i128 i128_max() {
    i128 out;
    out.lo = UINT64_MAX;
    out.hi = INT64_MAX;
    return out;
}
/// `i128::MIN`.
constexpr i128 i128_min() {
    i128 out;
    out.lo = 0;
    out.hi = INT64_MIN;
    return out;
}

constexpr bool i128_is_negative(const i128& v) { return v.hi < 0; }

constexpr i128 operator+(const i128& a, const i128& b) {
    i128 out;
    out.lo = a.lo + b.lo;
    uint64_t carry = out.lo < a.lo ? 1 : 0;
    out.hi = static_cast<int64_t>(static_cast<uint64_t>(a.hi) + static_cast<uint64_t>(b.hi) + carry);
    return out;
}
constexpr i128 operator-(const i128& a) {
    i128 out;
    out.lo = ~a.lo + 1;
    out.hi = static_cast<int64_t>(~static_cast<uint64_t>(a.hi) + (out.lo == 0 ? 1 : 0));
    return out;
}
constexpr i128 operator-(const i128& a, const i128& b) { return a + (-b); }

constexpr std::strong_ordering operator<=>(const i128& a, const i128& b) {
    if (a.hi != b.hi) return a.hi <=> b.hi;
    return a.lo <=> b.lo;
}

namespace i128_detail {
/// Full 64x64 -> 128 unsigned product.
constexpr void mul_u64(uint64_t a, uint64_t b, uint64_t& hi, uint64_t& lo) {
    uint64_t a_lo = a & 0xFFFF'FFFFu, a_hi = a >> 32;
    uint64_t b_lo = b & 0xFFFF'FFFFu, b_hi = b >> 32;
    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;
    uint64_t mid = (p0 >> 32) + (p1 & 0xFFFF'FFFFu) + (p2 & 0xFFFF'FFFFu);
    lo = (p0 & 0xFFFF'FFFFu) | (mid << 32);
    hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
}
}  // namespace i128_detail

/// Wrapping `i128 * i128` (two's complement, low 128 bits of the product).
constexpr i128 operator*(const i128& a, const i128& b) {
    uint64_t hi = 0, lo = 0;
    i128_detail::mul_u64(a.lo, b.lo, hi, lo);
    hi += a.lo * static_cast<uint64_t>(b.hi) + static_cast<uint64_t>(a.hi) * b.lo;
    i128 out;
    out.lo = lo;
    out.hi = static_cast<int64_t>(hi);
    return out;
}

/// Truncating division by a positive 64-bit divisor (Rust `/` on `i128`
/// rounds toward zero). Returns the quotient.
constexpr i128 i128_div_small(const i128& a, uint64_t d) {
    bool neg = i128_is_negative(a);
    i128 m = neg ? -a : a;
    uint64_t mhi = static_cast<uint64_t>(m.hi);
    uint64_t qhi = mhi / d;
    uint64_t rem = mhi % d;
    // Long division of (rem:lo) by d, one bit at a time (rem < d).
    uint64_t lo = m.lo, qlo = 0;
    for (int i = 0; i < 64; ++i) {
        bool carry = (rem >> 63) != 0;
        rem = (rem << 1) | (lo >> 63);
        lo <<= 1;
        qlo <<= 1;
        if (carry || rem >= d) {
            rem -= d;
            qlo |= 1;
        }
    }
    i128 q;
    q.lo = qlo;
    q.hi = static_cast<int64_t>(qhi);
    return neg ? -q : q;
}

/// `u64::try_from(i128)`.
constexpr std::optional<uint64_t> i128_to_u64(const i128& v) {
    if (v.hi != 0) return std::nullopt;
    return v.lo;
}
/// `i64::try_from(i128)`.
constexpr std::optional<int64_t> i128_to_i64(const i128& v) {
    int64_t lo = static_cast<int64_t>(v.lo);
    if (v.hi != (lo < 0 ? -1 : 0)) return std::nullopt;
    return lo;
}
/// `v as i64` (truncation to the low 64 bits).
constexpr int64_t i128_as_i64(const i128& v) { return static_cast<int64_t>(v.lo); }
/// `v as u64` (truncation to the low 64 bits).
constexpr uint64_t i128_as_u64(const i128& v) { return v.lo; }

}  // namespace sedsnet
