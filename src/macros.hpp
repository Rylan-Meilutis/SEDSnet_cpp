// Port of src/macros.rs: what the C++ port needs of it.
//
// - `ReprU32Enum` / `ReprI32Enum` and `try_enum_from_*` (lib.rs) become
//   plain range checks at each enum's conversion helper.
// - `LeBytes` / `impl_letype_num!` / `LeDecode` / `impl_ledecode_auto!`
//   become the little-endian `write_le` / `read_le` templates below.
// - `impl_from_prim_slices!` / `impl_data_as_prim!` are expanded by hand in
//   packet.hpp; `do_vec_log_typed!` belongs to the C API (not ported here).
//
// Rust's `u128` / `i128` have no portable C++ equivalent (32-bit GCC has no
// `__int128`), so `sedsnet::u128` / `sedsnet::i128` carry the two halves.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace sedsnet {

/// Rust `u128`, stored as two little-endian halves.
struct u128 {
    uint64_t lo = 0;
    uint64_t hi = 0;
    friend bool operator==(const u128& a, const u128& b) { return a.lo == b.lo && a.hi == b.hi; }
    friend bool operator!=(const u128& a, const u128& b) { return !(a == b); }
};

/// Rust `i128` (two's complement), stored as two little-endian halves.
struct i128 {
    uint64_t lo = 0;
    int64_t hi = 0;
    friend bool operator==(const i128& a, const i128& b) { return a.lo == b.lo && a.hi == b.hi; }
    friend bool operator!=(const i128& a, const i128& b) { return !(a == b); }
};

/// `LeBytes::WIDTH` / `LeDecode::WIDTH`.
template <class T>
inline constexpr size_t le_width_v = sizeof(T);
template <>
inline constexpr size_t le_width_v<u128> = 16;
template <>
inline constexpr size_t le_width_v<i128> = 16;

/// `LeBytes::write_le`: `out` must have `le_width_v<T>` bytes.
template <class T>
inline void write_le(T value, uint8_t* out) {
    if constexpr (std::is_same_v<T, u128>) {
        write_le<uint64_t>(value.lo, out);
        write_le<uint64_t>(value.hi, out + 8);
    } else if constexpr (std::is_same_v<T, i128>) {
        write_le<uint64_t>(value.lo, out);
        write_le<uint64_t>(static_cast<uint64_t>(value.hi), out + 8);
    } else if constexpr (std::is_same_v<T, bool>) {
        out[0] = value ? 1 : 0;
    } else if constexpr (std::is_floating_point_v<T>) {
        using U = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
        U bits;
        std::memcpy(&bits, &value, sizeof(T));
        write_le<U>(bits, out);
    } else {
        using U = std::make_unsigned_t<T>;
        U v = static_cast<U>(value);
        for (size_t i = 0; i < sizeof(T); ++i) {
            out[i] = static_cast<uint8_t>(v & 0xFF);
            if constexpr (sizeof(T) > 1) v = static_cast<U>(v >> 8);
        }
    }
}

/// `LeBytes::from_le_slice` / `LeDecode::from_le`.
template <class T>
inline T read_le(const uint8_t* in) {
    if constexpr (std::is_same_v<T, u128>) {
        return u128{read_le<uint64_t>(in), read_le<uint64_t>(in + 8)};
    } else if constexpr (std::is_same_v<T, i128>) {
        return i128{read_le<uint64_t>(in), static_cast<int64_t>(read_le<uint64_t>(in + 8))};
    } else if constexpr (std::is_same_v<T, bool>) {
        return in[0] != 0;
    } else if constexpr (std::is_floating_point_v<T>) {
        using U = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
        U bits = read_le<U>(in);
        T value;
        std::memcpy(&value, &bits, sizeof(T));
        return value;
    } else {
        using U = std::make_unsigned_t<T>;
        U v = 0;
        for (size_t i = sizeof(T); i-- > 0;) {
            if constexpr (sizeof(T) > 1) v = static_cast<U>(v << 8);
            v = static_cast<U>(v | in[i]);
        }
        return static_cast<T>(v);
    }
}

/// `u32::to_le_bytes` style helper appending to a byte container.
template <class T, class Out>
inline void push_le(Out& out, T value) {
    uint8_t buf[le_width_v<T>];
    write_le<T>(value, buf);
    out.insert(out.end(), buf, buf + le_width_v<T>);
}

}  // namespace sedsnet
