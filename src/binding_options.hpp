// Port of src/binding_options.rs: transport-profile defaults and small
// helpers shared by the C and Python bindings.
#pragma once

#include <cstddef>
#include <optional>

#include "lib.hpp"
#include "message_meta.hpp"
#include "router/constants.hpp"
#include "routing_config.hpp"

namespace sedsnet::binding_options {

/// `router_side_options_for_profile` (returns `RouterSideOptions`, which is
/// `routing_config::SideOptions`).
routing_config::SideOptions router_side_options_for_profile(bool reliable_enabled,
                                                            router::SideTransportProfile profile,
                                                            size_t max_frame_bytes,
                                                            size_t compact_header_target_bytes,
                                                            size_t max_side_transport_templates);
/// `relay_side_options_for_profile` (returns `RelaySideOptions`, which is
/// `routing_config::SideOptions`).
routing_config::SideOptions relay_side_options_for_profile(bool reliable_enabled,
                                                           router::SideTransportProfile profile,
                                                           size_t max_frame_bytes,
                                                           size_t compact_header_target_bytes,
                                                           size_t max_side_transport_templates);
/// `fixed_payload_size_if_static`.
std::optional<size_t> fixed_payload_size_if_static(DataType ty);
/// `route_selection_mode_name`.
const char* route_selection_mode_name(RouteSelectionMode mode);

}  // namespace sedsnet::binding_options
