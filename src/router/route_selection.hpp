// Port of the types of src/router/route_selection.rs: route scoring
// endpoints and the scheduling constants. The `impl Router` methods are
// declared in router.hpp and implemented in router/route_selection.cpp.
#pragma once

#include <cstdint>
#include <span>
#include <variant>

#include "../config.hpp"
#include "endpoint_list.hpp"

namespace sedsnet::router {

/// Redundant paths whose router-held backlog selection counts.
inline constexpr size_t MAX_SCHEDULED_SIDES = 8;
#if SEDSNET_FEATURE_PATH_ESTIMATION
/// A suspect path's frames get no backup copy on a path whose modelled
/// backlog is longer than this.
inline constexpr uint64_t MAX_BACKUP_BACKLOG_US = 50'000;
/// Queued frames a scheduling decision inspects for router-held backlog.
inline constexpr size_t MAX_PINNED_SCAN = 128;
#endif

/// A packet's endpoints for route scoring (`ScoringEndpoints<'a>`):
/// `Borrowed(&[DataEndpoint])` (all of them) or `Filtered(EndpointList)` (the
/// non-local ones kept in place).
struct ScoringEndpoints {
    std::variant<std::span<const DataEndpoint>, EndpointList> v;

    // ---- router/route_selection.rs (Deref) ----
    std::span<const DataEndpoint> as_slice() const;
};

}  // namespace sedsnet::router
