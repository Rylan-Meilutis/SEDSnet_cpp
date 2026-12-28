// Port of src/peer_record.rs: pointer-sized peer index values with staged
// allocation. `OrdMap<String, Box<T>>` maps onto
// `std::map<std::string, std::unique_ptr<T>>`.
#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "error.hpp"
#include "memory_admission.hpp"

namespace sedsnet::peer_record {

template <class T>
using PeerMap = std::map<std::string, std::unique_ptr<T>, std::less<>>;

/// `allocation_bytes::<T>()`: pointee + `Box<T>` + four words of slack.
template <class T>
constexpr size_t allocation_bytes() {
    return sizeof(T) + sizeof(void*) + 4 * sizeof(size_t);
}

/// `try_string`.
inline Result<std::string> try_string(std::string_view value) { return std::string(value); }

/// `try_box_with`: admission-checked allocation.
template <class T, class F>
Result<std::unique_ptr<T>> try_box_with(F&& make) {
    if constexpr (sizeof(T) != 0) {
        SEDS_TRY(memory_admission::check(allocation_bytes<T>(), sizeof(T)));
    }
    return std::make_unique<T>(make());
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
    std::string key;
    T value{};
    std::unique_ptr<T> boxed;

    /// `commit`.
    void commit(PeerMap<T>& map) {
        if (existing) {
            *map.find(key)->second = std::move(value);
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
        out.key = std::string(key);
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
