// Port of the types of src/router/admission.rs: side TX admission, routing
// state generations, route plan sides and fair bulk-victim scan helpers.
// `Tracked<T>` (generic) is complete here; the other bodies are in
// router/admission.cpp.
#pragma once

#include "small_map.hpp"
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "admission_fairness.hpp"
#include "lock.hpp"
#include "payload_codec.hpp"
#include "queue.hpp"
#include "router/common.hpp"
#include "router/handlers.hpp"

namespace sedsnet::router {

/// `SideTxAdmission<'a>`: a side's options and handler, held with the side's
/// TX reentry guard for the duration of one offer. Move-only.
struct SideTxAdmission {
    RouterSideId side = 0;
    RouterSideOptions opts;
    RouterTxHandlerFn handler;
#if SEDSNET_FEATURE_STD
    lock::ActiveSideTxGuard _guard;
#else
    lock::ReentryGate::Guard _guard;
#endif
};

#if SEDSNET_FEATURE_STD
/// Reliable deliveries given up kept for `take_exhausted_reliable` (std).
inline constexpr size_t EXHAUSTED_RECENT = 8;
#endif

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
/// Both queues' bulk summaries at one threshold, with their victim
/// candidates: (receive, transmit) (`QueueSummaries`).
using QueueSummaries = std::array<std::pair<queue::BulkSummary, std::optional<std::pair<size_t, uint8_t>>>, 2>;

/// Per-queue candidates of one owner's bulk victim scan (`BulkVictimScan`;
/// `Default` has `one_stream = true`).
struct BulkVictimScan {
    std::array<std::optional<std::pair<size_t, uint8_t>>, 2> any{};
    std::optional<std::optional<uint32_t>> first_stream;
    bool one_stream = true;
    size_t count = 0;

    // ---- router/admission.rs ----
    static void better(std::optional<std::pair<size_t, uint8_t>>& slot, size_t index, uint8_t priority);
    void note(size_t queue, std::optional<uint32_t> stream, uint8_t priority, size_t index);
    std::optional<std::array<std::optional<std::pair<size_t, uint8_t>>, 2>> positions(
        std::optional<uint32_t> stream) const;
};

/// `summary_loads`.
void summary_loads(const QueueSummaries& summaries, admission_fairness::Loads& loads);
/// `summary_victim_scan`.
BulkVictimScan summary_victim_scan(uint32_t owner, const QueueSummaries& summaries);
/// `scan_bulk_loads`: `runs` are the receive queue's two tag runs then the
/// transmit queue's.
std::array<std::optional<queue::BulkSummary>, 2> scan_bulk_loads(std::array<std::span<const queue::ItemTag>, 4> runs,
                                                                 uint8_t priority, admission_fairness::Loads& loads);
#endif

/// Routing state whose every mutable access advances a generation
/// (`Tracked<T>`). `Deref` is `get()`, `DerefMut` is `get_mut()` (which
/// advances the generation); there is deliberately no `operator->`, so a
/// read never bumps the generation by accident.
template <class T>
class Tracked {
public:
    Tracked() = default;
    /// `generation`.
    uint32_t generation() const { return generation_; }
    /// `Deref::deref`.
    const T& get() const { return value_; }
    /// `DerefMut::deref_mut`: `generation = generation.wrapping_add(1)`.
    T& get_mut() {
        generation_ += 1;
        return value_;
    }

private:
    T value_{};
    uint32_t generation_ = 0;
};

/// A queued send's payload-codec reservation, if it holds one
/// (`SideReservation<'a>`).
using SideReservation = std::optional<payload_codec::QueueReservation<RouterInner>>;

/// A route plan's sides (`PlannedSides`): `One(Option<RouterSideId>)` or
/// `Many(Vec<RouterSideId>)`.
struct PlannedSides {
    std::variant<std::optional<RouterSideId>, std::vector<RouterSideId>> v;

    static PlannedSides One(std::optional<RouterSideId> side) { return PlannedSides{decltype(v)(std::in_place_index<0>, side)}; }
    static PlannedSides Many(std::vector<RouterSideId> sides) { return PlannedSides{decltype(v)(std::in_place_index<1>, std::move(sides))}; }

    // ---- router/admission.rs ----
    std::span<const RouterSideId> as_slice() const;
};

/// Route permissions by (source side, destination side) (`RouteOverrides`).
using RouteOverrides = OrdMap<std::pair<std::optional<RouterSideId>, RouterSideId>, bool>;
/// Route permissions by (source side, data type, destination side)
/// (`TypedRouteOverrides`).
using TypedRouteOverrides = OrdMap<std::tuple<std::optional<RouterSideId>, uint32_t, RouterSideId>, bool>;

}  // namespace sedsnet::router
