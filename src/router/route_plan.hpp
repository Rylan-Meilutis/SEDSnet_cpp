// Port of the types of src/router/route_plan.rs: the plain-transit route plan
// cache and the discovered-routes table with its cached memory charge.
// `DiscoveryRoutes` accessors (Deref/DerefMut) and the generic `touch` are
// here; the other bodies are in router/route_plan.cpp.
#pragma once

#include "small_map.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>

#include "router/common.hpp"
#include "router/discovery_state.hpp"

namespace sedsnet::router {

inline constexpr size_t ROUTE_PLAN_KEY_TARGETS = 4;
inline constexpr size_t ROUTE_PLAN_KEY_LIST_BYTES = 16;
inline constexpr size_t ROUTE_PLAN_KEY_ENDPOINTS = 4;
inline constexpr size_t ROUTE_PLAN_SLOTS = 4;

#if SEDSNET_TEST_HOOKS
/// `#[cfg(test)] route_plan_test_counter`: counts cached route plans that
/// tests re-derived and confirmed (`verify_cached_route_plan`).
namespace route_plan_test_counter {
inline std::atomic<size_t> VERIFIED{0};
inline void note_verified() { VERIFIED.fetch_add(1, std::memory_order_relaxed); }
inline size_t verified() { return VERIFIED.load(std::memory_order_relaxed); }
/// Test convenience (not upstream): restart the count.
inline void reset() { VERIFIED.store(0, std::memory_order_relaxed); }
}  // namespace route_plan_test_counter
#endif

/// Everything a cacheable route plan depends on besides the frame and the
/// clock (`RoutePlanFingerprint`).
struct RoutePlanFingerprint {
    uint32_t schema = 0;
    uint32_t routes = 0;
    uint32_t sides = 0;
    uint32_t overrides = 0;
    uint32_t typed_overrides = 0;
    /// Whether this router is one of a frame's owners depends on its name.
    uint64_t sender = 0;

    friend bool operator==(const RoutePlanFingerprint&, const RoutePlanFingerprint&) = default;
};

/// A frame's endpoint set (`RoutePlanEndpoints`): `Encoded([u8; 16], u8)`
/// (its encoded ID list) or `List([u32; 4], u8)` (sorted distinct endpoints).
struct RoutePlanEndpoints {
    enum class Kind : uint8_t { Encoded, List };
    Kind kind = Kind::Encoded;
    std::array<uint8_t, ROUTE_PLAN_KEY_LIST_BYTES> encoded{};
    std::array<uint32_t, ROUTE_PLAN_KEY_ENDPOINTS> list{};
    uint8_t len = 0;

    static RoutePlanEndpoints Encoded(std::array<uint8_t, ROUTE_PLAN_KEY_LIST_BYTES> bytes, uint8_t len) {
        RoutePlanEndpoints e;
        e.kind = Kind::Encoded;
        e.encoded = bytes;
        e.len = len;
        return e;
    }
    static RoutePlanEndpoints List(std::array<uint32_t, ROUTE_PLAN_KEY_ENDPOINTS> ids, uint8_t len) {
        RoutePlanEndpoints e;
        e.kind = Kind::List;
        e.list = ids;
        e.len = len;
        return e;
    }
    friend bool operator==(const RoutePlanEndpoints& a, const RoutePlanEndpoints& b) {
        if (a.kind != b.kind || a.len != b.len) return false;
        return a.kind == Kind::Encoded ? a.encoded == b.encoded : a.list == b.list;
    }
};

/// The frame facts a cacheable route plan is keyed by (`RoutePlanKey`).
struct RoutePlanKey {
    uint32_t ty = 0;
    std::optional<RouterSideId> exclude;
    RoutePlanEndpoints endpoints;
    /// The frozen owner contract, if any (at most `ROUTE_PLAN_KEY_TARGETS`).
    std::array<uint64_t, ROUTE_PLAN_KEY_TARGETS> targets{};
    uint8_t target_count = 0;

    friend bool operator==(const RoutePlanKey&, const RoutePlanKey&) = default;
};

/// `RoutePlanEntry`.
struct RoutePlanEntry {
    RoutePlanKey key;
    RoutePlanFingerprint fingerprint;
    /// The plan holds while `built_ms <= now <= valid_until_ms`.
    uint64_t built_ms = 0;
    uint64_t valid_until_ms = 0;
    std::optional<RouterSideId> side;
};

/// Recent route plans for plain transit (`RoutePlanCache`).
struct RoutePlanCache {
    std::array<std::optional<RoutePlanEntry>, ROUTE_PLAN_SLOTS> entries{};
    uint8_t next = 0;

    // ---- router/route_plan.rs ----
    std::optional<std::optional<RouterSideId>> lookup(const RoutePlanKey& key, RoutePlanFingerprint fingerprint,
                                                      uint64_t now_ms) const;
    void insert(RoutePlanEntry entry);
};

/// Discovered routes per side, with their memory charge cached
/// (`DiscoveryRoutes`). Any mutable access (`get_mut`, the `DerefMut` and
/// `&mut` iteration of upstream) invalidates the cached charge and advances
/// the generation; `touch` is the liveness-only exception.
class DiscoveryRoutes {
public:
    using Map = OrdMap<RouterSideId, DiscoverySideState>;

    /// `Deref::deref`.
    const Map& get() const { return map_; }
    /// `DerefMut::deref_mut` / `IntoIterator for &mut DiscoveryRoutes`.
    Map& get_mut() {
        cost_.reset();
        generation_ += 1;
        return map_;
    }
    /// Read-only lookup (`self.discovery_routes.get(&side)`).
    const DiscoverySideState* find(RouterSideId side) const {
        auto it = map_.find(side);
        return it == map_.end() ? nullptr : &it->second;
    }
    uint32_t generation() const { return generation_; }

    // ---- router/route_plan.rs ----
    size_t byte_cost() const;
    void note_revival();
    uint64_t liveness_deadline(uint64_t now_ms) const;

    /// `touch`: a liveness refresh that cannot change the memory charge (the
    /// cached charge and the generation stay as they are).
    template <class F>
    auto touch(RouterSideId side, F&& update) -> std::optional<decltype(update(std::declval<DiscoverySideState&>()))>
        requires(!std::is_void_v<decltype(update(std::declval<DiscoverySideState&>()))>)
    {
        auto it = map_.find(side);
        if (it == map_.end()) return std::nullopt;
        return update(it->second);
    }
    /// `touch` with a unit-returning update: `true` when the side exists.
    template <class F>
    bool touch(RouterSideId side, F&& update)
        requires(std::is_void_v<decltype(update(std::declval<DiscoverySideState&>()))>)
    {
        auto it = map_.find(side);
        if (it == map_.end()) return false;
        update(it->second);
        return true;
    }

private:
    Map map_;
    /// `cost: Cell<Option<usize>>`.
    mutable std::optional<size_t> cost_;
    /// Advanced by every mutable access except a liveness refresh of a peer
    /// that was still live (see `touch`). Cached route plans compare it.
    uint32_t generation_ = 0;
};

}  // namespace sedsnet::router
