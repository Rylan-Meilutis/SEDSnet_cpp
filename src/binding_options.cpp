// Port of src/binding_options.rs.
#include "binding_options.hpp"

namespace sedsnet::binding_options {

routing_config::SideOptions router_side_options_for_profile(bool reliable_enabled,
                                                            router::SideTransportProfile profile,
                                                            size_t max_frame_bytes,
                                                            size_t compact_header_target_bytes,
                                                            size_t max_side_transport_templates) {
    routing_config::SideOptions opts;
    opts.reliable_enabled = reliable_enabled;
    opts.max_frame_bytes = max_frame_bytes;
    opts.max_side_transport_templates = max_side_transport_templates;
    opts.side_transport_profile = profile;
    switch (profile) {
        case router::SideTransportProfile::Canonical:
            break;
        case router::SideTransportProfile::Template:
            opts.header_template_enabled = true;
            break;
        case router::SideTransportProfile::Ipv6Like:
            opts.header_template_enabled = true;
            opts.compact_header_target_bytes = compact_header_target_bytes == 0
                                                   ? router::IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES
                                                   : compact_header_target_bytes;
            break;
        case router::SideTransportProfile::Ipv4Like:
            opts.header_template_enabled = true;
            opts.omit_unchanged_compact_timestamps = true;
            opts.compact_header_target_bytes = compact_header_target_bytes == 0
                                                   ? router::IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES
                                                   : compact_header_target_bytes;
            break;
    }
    return opts;
}

routing_config::SideOptions relay_side_options_for_profile(bool reliable_enabled,
                                                           router::SideTransportProfile profile,
                                                           size_t max_frame_bytes,
                                                           size_t compact_header_target_bytes,
                                                           size_t max_side_transport_templates) {
    return router_side_options_for_profile(reliable_enabled, profile, max_frame_bytes, compact_header_target_bytes,
                                           max_side_transport_templates);
}

std::optional<size_t> fixed_payload_size_if_static(DataType ty) {
    if (message_meta(ty).element.is_static()) return get_needed_message_size(ty);
    return std::nullopt;
}

const char* route_selection_mode_name(RouteSelectionMode mode) {
    switch (mode) {
        case RouteSelectionMode::Fanout: return "Fanout";
        case RouteSelectionMode::Weighted: return "Weighted";
        case RouteSelectionMode::Failover: return "Failover";
    }
    return "Fanout";
}

}  // namespace sedsnet::binding_options
