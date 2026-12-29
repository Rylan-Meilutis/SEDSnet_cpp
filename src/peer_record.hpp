// Port of src/peer_record.rs: pointer-sized peer index values with staged
// allocation. `OrdMap<String, Box<T>>` maps onto
// `OrdMap<std::string, std::unique_ptr<T>>`.
#pragma once

#include "small_map.hpp"
#include <cstddef>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "error.hpp"
#include "memory_admission.hpp"

namespace sedsnet::peer_record {

template <class T>
using PeerMap = OrdMap<std::string, std::unique_ptr<T>, std::less<>>;

/// `size_of::<T>()` of the Rust type `T` stands for. Upstream charges the
/// Rust layout (admission decisions are observable), so every record class
/// boxed here declares it as `static constexpr size_t RUST_SIZE`; scalars
/// (used by tests) have the same size in both languages.
template <class T>
constexpr size_t rust_size_of() {
    if constexpr (std::is_scalar_v<T>) {
        return sizeof(T);
    } else {
        static_assert(requires { T::RUST_SIZE; }, "peer records must declare their Rust size_of as RUST_SIZE");
        return T::RUST_SIZE;
    }
}

/// `allocation_bytes::<T>()`: pointee + `Box<T>` + four words of slack.
template <class T>
constexpr size_t allocation_bytes() {
    return rust_size_of<T>() + sizeof(void*) + 4 * sizeof(size_t);
}

/// `try_string`: `String::try_reserve_exact`, so a refused allocation is
/// retryable pressure rather than a failed process. (Builds without C++
/// exceptions have no way to observe a refused `std::string` allocation;
/// there it fails as an infallible Rust allocation does.)
inline Result<std::string> try_string(std::string_view value) {
    std::string out;
#if defined(__cpp_exceptions)
    try {
        out.reserve(value.size());
    } catch (const std::bad_alloc&) {
        return Err(TelemetryError::Io("memory pressure"));
    }
#else
    out.reserve(value.size());
#endif
    out.append(value);
    return out;
}

/// `try_box_with`: admission-checked allocation.
template <class T, class F>
Result<std::unique_ptr<T>> try_box_with(F&& make) {
    SEDS_TRY(memory_admission::check(allocation_bytes<T>(), rust_size_of<T>()));
    // A null allocation is retryable pressure (upstream allocates T's layout
    // directly and checks for null).
    std::unique_ptr<T> out(new (std::nothrow) T(make()));
    if (!out) return Err(TelemetryError::Io("memory pressure"));
    return out;
}

/// `try_box`.
template <class T>
Result<std::unique_ptr<T>> try_box(T value) {
    return try_box_with<T>([&]() { return std::move(value); });
}

#if SEDSNET_FEATURE_TIMESYNC
/// `Prepared`: an existing key's new value, or a staged new entry.
template <class T>
struct Prepared {
    bool existing = false;
    /// `Existing { key: &'a str, .. }`: borrowed, as upstream, so refreshing
    /// a known peer allocates no key.
    std::string_view existing_key;
    std::string key;
    T value{};
    std::unique_ptr<T> boxed;

    /// `commit`.
    void commit(PeerMap<T>& map) {
        if (existing) {
            *map.find(existing_key)->second = std::move(value);
        } else {
            map.emplace(std::move(key), std::move(boxed));
        }
    }
};

/// `prepare`.
template <class T>
Result<Prepared<T>> prepare(const PeerMap<T>& map, std::string_view key, T value) {
    Prepared<T> out;
    if (map.find(key) != map.end()) {
        out.existing = true;
        out.existing_key = key;
        out.value = std::move(value);
        return out;
    }
    SEDS_TRY_ASSIGN(out.boxed, try_box<T>(std::move(value)));
    SEDS_TRY_ASSIGN(out.key, try_string(key));
    return out;
}
#endif

/// `try_clone_map`.
template <class T>
Result<PeerMap<T>> try_clone_map(const PeerMap<T>& map) {
    PeerMap<T> out;
    for (const auto& [name, value] : map) {
        SEDS_TRY_ASSIGN(auto record, try_box_with<T>([&]() { return *value; }));
        SEDS_TRY_ASSIGN(auto key, try_string(name));
        out.emplace(std::move(key), std::move(record));
    }
    return out;
}

}  // namespace sedsnet::peer_record
