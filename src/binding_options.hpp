// PARTIAL PORT: src/binding_options.rs — `fixed_payload_size_if_static` and
// `route_selection_mode_name` are ported. Still missing:
// `router_side_options_for_profile` / `relay_side_options_for_profile`,
// which need `routing_config::SideOptions` (`RouterSideOptions`,
// `RelaySideOptions`) and `router::SideTransportProfile` from the router layer.
#pragma once

#include <cstddef>
#include <optional>

#include "lib.hpp"
#include "message_meta.hpp"

namespace sedsnet::binding_options {

/// `fixed_payload_size_if_static`.
std::optional<size_t> fixed_payload_size_if_static(DataType ty);
/// `route_selection_mode_name`.
const char* route_selection_mode_name(RouteSelectionMode mode);

}  // namespace sedsnet::binding_options
