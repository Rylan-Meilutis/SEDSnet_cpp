// Port of the types of src/router/latest.rs (feature `latest-value-egress`):
// canonical latest-value egress. The `impl RouterInner` / `impl Router`
// methods are declared in router/state.hpp and router.hpp; all bodies are in
// router/latest.cpp.
#pragma once

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS

#include <cstdint>
#include <optional>
#include <utility>
#include <variant>

#include "endpoint_list.hpp"
#include "packet.hpp"
#include "router/common.hpp"
#include "router/queue_items.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

/// `managed_turn_item`.
bool managed_turn_item(const TxQueued& queued, std::optional<RouterSideId> side, size_t max_frame_bytes);

/// `Endpoints<'a>`: a frame's endpoints, from a `Packet` or a packed frame's
/// routing envelope. The C++ wire_format port has no lazy
/// `RoutingEndpointIter`, so this is the collected list (inline up to four).
using Endpoints = EndpointList;

/// `View<'a>`: a queued item seen as a packet or a packed frame's routing
/// info (borrowed; valid while the inspected item is).
struct View {
    std::variant<const Packet*, wire_format::RoutingFrameInfo> v;

    // ---- router/latest.rs ----
    DataType ty() const;
    uint32_t source() const;
    std::pair<uint16_t, uint64_t> stamp() const;
    Endpoints endpoints() const;
};

/// `with_view`: `inspect(view)` for a packet or a parseable packed frame.
/// Generic upstream; `R` is `bool` or `Option<..>` at its call sites, so the
/// definition belongs in this header (or router/latest.cpp with explicit
/// instantiations).
template <class R, class F>
std::optional<R> with_view(const RouterItem& data, F&& inspect);

/// `same_endpoints`.
bool same_endpoints(Endpoints a, Endpoints b);

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS
