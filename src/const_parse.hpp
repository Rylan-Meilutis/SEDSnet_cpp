// Port of src/const_parse.rs: const-evaluable parsers for build-time values.
//
// Upstream panics (a compile error in const context) on malformed input. The
// C++ versions are `constexpr`; malformed input in a constant expression is
// a compile error (calling a non-constexpr function), and at run time it
// aborts like the Rust panic.
#pragma once

#include <cstddef>
#include "platform.hpp"
#include <cstdint>
#include <cstdlib>
#include <string_view>

#include "macros.hpp"

namespace sedsnet {

namespace const_parse_detail {
// Not constexpr: reaching it during constant evaluation is a compile error.
[[noreturn]] inline void parse_panic(const char* msg) { SEDSNET_PANIC(msg); }
}  // namespace const_parse_detail

/// `parse_usize` (no overflow check, like upstream).
constexpr size_t parse_usize(std::string_view s) {
    size_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') const_parse_detail::parse_panic("Invalid digit");
        val = val * 10 + static_cast<size_t>(c - '0');
    }
    return val;
}

/// `parse_f64`.
constexpr double parse_f64(std::string_view s) {
    size_t i = 0;
    if (s.empty()) const_parse_detail::parse_panic("empty string");
    double sign = 1.0;
    if (s[i] == '-') {
        sign = -1.0;
        ++i;
    } else if (s[i] == '+') {
        ++i;
    }
    double int_part = 0.0;
    bool has_digits = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        int_part = int_part * 10.0 + static_cast<double>(s[i] - '0');
        ++i;
        has_digits = true;
    }
    double frac_part = 0.0;
    double scale = 1.0;
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            scale *= 10.0;
            frac_part += static_cast<double>(s[i] - '0') / scale;
            ++i;
            has_digits = true;
        }
    }
    if (!has_digits || i != s.size()) const_parse_detail::parse_panic("invalid f64 literal");
    return sign * (int_part + frac_part);
}

/// `parse_strings`.
constexpr std::string_view parse_strings(std::string_view s) { return s; }

/// `parse_u8`.
constexpr uint8_t parse_u8(std::string_view s) {
    if (s.empty()) const_parse_detail::parse_panic("empty string");
    uint16_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') const_parse_detail::parse_panic("invalid digit in u8");
        val = static_cast<uint16_t>(val * 10 + static_cast<uint16_t>(c - '0'));
        if (val > 255) const_parse_detail::parse_panic("u8 overflow");
    }
    return static_cast<uint8_t>(val);
}

/// `parse_u128`.
constexpr u128 parse_u128(std::string_view s) {
    if (s.empty()) const_parse_detail::parse_panic("empty string");
    uint64_t lo = 0, hi = 0;
    for (char c : s) {
        if (c < '0' || c > '9') const_parse_detail::parse_panic("invalid digit in u128");
        uint64_t digit = static_cast<uint64_t>(c - '0');
        // val * 10 + digit, with overflow detection on the high half.
        uint64_t lo_lo = (lo & 0xFFFFFFFFu) * 10u + digit;
        uint64_t lo_hi = (lo >> 32) * 10u + (lo_lo >> 32);
        uint64_t new_lo = (lo_hi << 32) | (lo_lo & 0xFFFFFFFFu);
        uint64_t carry = lo_hi >> 32;
        if (hi > (UINT64_MAX - carry) / 10u) const_parse_detail::parse_panic("u128 overflow");
        hi = hi * 10u + carry;
        lo = new_lo;
    }
    return u128{lo, hi};
}

}  // namespace sedsnet
