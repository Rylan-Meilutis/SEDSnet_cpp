// PARTIAL PORT: src/binding_options.rs — see binding_options.hpp.
#include "binding_options.hpp"

namespace sedsnet::binding_options {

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
