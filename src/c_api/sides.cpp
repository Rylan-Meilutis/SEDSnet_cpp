// Port of src/c_api/sides.rs: router side registration, side flags and route
// policy, plus the relay's latest-value egress setter.
#include <cstdint>
#include "platform.hpp"
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "sedsnet.h"
#include "../binding_options.hpp"
#include "../router.hpp"
#include "c_api/router.hpp"
#include "c_api/router_group_helpers.hpp"
#include "c_api/relay_handle.hpp"
#include "c_api/router_handle.hpp"

using sedsnet::DataType;
using sedsnet::Result;
using sedsnet::TelemetryError;
using sedsnet::c_api::with_packet_view;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::dtype_from_u32;
using sedsnet::c_api::router_group::ok_or_status;
using sedsnet::c_api::router_group::route_selection_mode_from_i32;
using sedsnet::c_api::router_group::side_callback_result;
using sedsnet::c_api::router_group::side_transport_profile_from_code;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::c_api::router_group::utf8_arg;
using sedsnet::router::RouterSideId;
using sedsnet::router::RouterSideOptions;
using sedsnet::router::SideTransportProfile;

namespace {

/// `PackedSideMode`.
struct PackedSideMode {
    enum class Kind { Normal, SmallPackets, Profile };
    Kind kind = Kind::Normal;
    size_t max_frame_bytes = 0;
    SideTransportProfile profile = SideTransportProfile::Canonical;
    size_t compact_header_target_bytes = 0;
    size_t max_side_transport_templates = 0;
};

int32_t bad_arg() { return status_from_err(TelemetryError::BadArg()); }

/// Side name: empty for NULL / zero length, and (as upstream) for invalid
/// UTF-8.
std::string side_name_from(const char* name, size_t name_len) {
    if (name == nullptr || name_len == 0) {
        return std::string();
    }
    auto s = utf8_arg(name, name_len);
    return s ? std::string(*s) : std::string();
}

/// `src_side_id < 0` -> `None` (only -1 reaches here).
std::optional<RouterSideId> src_side(int32_t src_side_id) {
    if (src_side_id < 0) {
        return std::nullopt;
    }
    return static_cast<RouterSideId>(src_side_id);
}

int32_t seds_router_add_side_packed_impl(SedsRouter* r, const char* name, size_t name_len, SedsTransmitFn tx,
                                         void* tx_user, bool reliable_enabled, PackedSideMode mode) {
    if (r == nullptr) {
        return bad_arg();
    }

    std::string side_name = side_name_from(name, name_len);

    const auto& router = *r->inner;

    if (tx == nullptr) {
        return bad_arg();
    }
    SedsTransmitFn f = tx;
    auto tx_fn = [f, tx_user](std::span<const uint8_t> bytes) -> Result<void> {
        const int32_t code = static_cast<int32_t>(f(bytes.data(), bytes.size(), tx_user));
        return side_callback_result(code, "router side tx error");
    };

    RouterSideOptions opts;
    switch (mode.kind) {
        case PackedSideMode::Kind::Normal:
            opts.reliable_enabled = reliable_enabled;
            opts.link_local_enabled = false;
            break;
        case PackedSideMode::Kind::SmallPackets:
            opts.reliable_enabled = reliable_enabled;
            opts.link_local_enabled = false;
            opts.header_template_enabled = true;
            opts.max_frame_bytes = mode.max_frame_bytes;
            break;
        case PackedSideMode::Kind::Profile:
            opts = sedsnet::binding_options::router_side_options_for_profile(
                reliable_enabled, mode.profile, mode.max_frame_bytes, mode.compact_header_target_bytes,
                mode.max_side_transport_templates);
            opts.link_local_enabled = false;
            break;
    }

    const RouterSideId side_id = router.add_side_packed_with_options(side_name, std::move(tx_fn), opts);
    // Rust `side_id as i32` (truncating).
    return static_cast<int32_t>(side_id);
}

}  // namespace

extern "C" SEDSNET_EXPORT int32_t seds_router_add_side_packed(SedsRouter* r, const char* name, size_t name_len, SedsTransmitFn tx,
                                               void* tx_user, bool reliable_enabled) {
    return seds_router_add_side_packed_impl(r, name, name_len, tx, tx_user, reliable_enabled, PackedSideMode{});
}

extern "C" SEDSNET_EXPORT int32_t seds_router_add_side_packed_small_packets(SedsRouter* r, const char* name, size_t name_len,
                                                             SedsTransmitFn tx, void* tx_user, bool reliable_enabled,
                                                             size_t max_frame_bytes) {
    PackedSideMode mode;
    mode.kind = PackedSideMode::Kind::SmallPackets;
    mode.max_frame_bytes = max_frame_bytes;
    return seds_router_add_side_packed_impl(r, name, name_len, tx, tx_user, reliable_enabled, mode);
}

extern "C" SEDSNET_EXPORT int32_t seds_router_add_side_packed_profile(SedsRouter* r, const char* name, size_t name_len,
                                                       SedsTransmitFn tx, void* tx_user, bool reliable_enabled,
                                                       SedsSideTransportProfile profile, size_t max_frame_bytes,
                                                       size_t compact_header_target_bytes,
                                                       size_t max_side_transport_templates) {
    auto p = side_transport_profile_from_code(static_cast<uint32_t>(profile));
    if (p.is_err()) {
        return status_from_err(p.error());
    }
    PackedSideMode mode;
    mode.kind = PackedSideMode::Kind::Profile;
    mode.profile = *p;
    mode.max_frame_bytes = max_frame_bytes;
    mode.compact_header_target_bytes = compact_header_target_bytes;
    mode.max_side_transport_templates = max_side_transport_templates;
    return seds_router_add_side_packed_impl(r, name, name_len, tx, tx_user, reliable_enabled, mode);
}

extern "C" SEDSNET_EXPORT int32_t seds_router_add_side_packed_profile_with_priority(
    SedsRouter* r, const char* name, size_t name_len, SedsTransmitPriorityFn tx, void* tx_user, bool reliable_enabled,
    SedsSideTransportProfile profile, size_t max_frame_bytes, size_t compact_header_target_bytes,
    size_t max_side_transport_templates) {
    if (r == nullptr) {
        return bad_arg();
    }
    auto p = side_transport_profile_from_code(static_cast<uint32_t>(profile));
    if (p.is_err()) {
        return status_from_err(p.error());
    }
    std::string side_name = side_name_from(name, name_len);
    if (tx == nullptr) {
        return bad_arg();
    }
    SedsTransmitPriorityFn callback = tx;
    auto tx_fn = [callback, tx_user](std::span<const uint8_t> bytes, uint8_t priority) -> Result<void> {
        const int32_t code = static_cast<int32_t>(callback(bytes.data(), bytes.size(), priority, tx_user));
        return side_callback_result(code, "router side tx error");
    };
    RouterSideOptions opts = sedsnet::binding_options::router_side_options_for_profile(
        reliable_enabled, *p, max_frame_bytes, compact_header_target_bytes, max_side_transport_templates);
    opts.link_local_enabled = false;
    return static_cast<int32_t>(
        r->inner->add_side_packed_with_priority_and_options(side_name, std::move(tx_fn), opts));
}

extern "C" SEDSNET_EXPORT int32_t seds_router_add_side_packet(SedsRouter* r, const char* name, size_t name_len,
                                               SedsEndpointHandlerFn tx, void* tx_user, bool reliable_enabled) {
    if (r == nullptr) {
        return bad_arg();
    }

    std::string side_name = side_name_from(name, name_len);

    const auto& router = *r->inner;

    if (tx == nullptr) {
        return bad_arg();
    }
    SedsEndpointHandlerFn cb_fn = tx;

    auto tx_closure = [cb_fn, tx_user](const sedsnet::Packet& pkt) -> Result<void> {
        const int32_t code = with_packet_view(
            pkt, [&](const SedsPacketView& view) { return static_cast<int32_t>(cb_fn(&view, tx_user)); });
        return side_callback_result(code, "router side tx error");
    };

    RouterSideOptions opts;
    opts.reliable_enabled = reliable_enabled;
    opts.link_local_enabled = false;

    return static_cast<int32_t>(router.add_side_packet_with_options(side_name, std::move(tx_closure), opts));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_remove_side(SedsRouter* r, int32_t side_id) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->remove_side(static_cast<RouterSideId>(side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_side_ingress_enabled(SedsRouter* r, int32_t side_id, bool enabled) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->set_side_ingress_enabled(static_cast<RouterSideId>(side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_side_egress_enabled(SedsRouter* r, int32_t side_id, bool enabled) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->set_side_egress_enabled(static_cast<RouterSideId>(side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_note_side_link_probe_sample(SedsRouter* r, int32_t side_id, size_t bytes,
                                                              uint64_t duration_ms) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(
        r->inner->note_side_link_probe_sample(static_cast<RouterSideId>(side_id), bytes, duration_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_side_link_estimate(SedsRouter* r, int32_t side_id, uint64_t rate_bps,
                                                         uint32_t latency_us) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->set_side_link_estimate(static_cast<RouterSideId>(side_id), rate_bps, latency_us)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_route(SedsRouter* r, int32_t src_side_id, int32_t dst_side_id, bool enabled) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->set_route(src_side(src_side_id), static_cast<RouterSideId>(dst_side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_route(SedsRouter* r, int32_t src_side_id, int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->clear_route(src_side(src_side_id), static_cast<RouterSideId>(dst_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_typed_route(SedsRouter* r, int32_t src_side_id, uint32_t ty, int32_t dst_side_id,
                                                  bool enabled) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    auto dt = dtype_from_u32(ty);
    if (dt.is_err()) {
        return as_result(status_from_err(dt.error()));
    }
    return as_result(ok_or_status(
        r->inner->set_typed_route(src_side(src_side_id), *dt, static_cast<RouterSideId>(dst_side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_typed_route(SedsRouter* r, int32_t src_side_id, uint32_t ty,
                                                    int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    auto dt = dtype_from_u32(ty);
    if (dt.is_err()) {
        return as_result(status_from_err(dt.error()));
    }
    return as_result(
        ok_or_status(r->inner->clear_typed_route(src_side(src_side_id), *dt, static_cast<RouterSideId>(dst_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_source_route_mode(SedsRouter* r, int32_t src_side_id,
                                                        SedsRouteSelectionMode mode) {
    if (r == nullptr || src_side_id < -1) {
        return as_result(bad_arg());
    }
    auto m = route_selection_mode_from_i32(static_cast<int32_t>(mode));
    if (m.is_err()) {
        return as_result(status_from_err(m.error()));
    }
    return as_result(ok_or_status(r->inner->set_source_route_mode(src_side(src_side_id), *m)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_source_route_mode(SedsRouter* r, int32_t src_side_id) {
    if (r == nullptr || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->clear_source_route_mode(src_side(src_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_route_weight(SedsRouter* r, int32_t src_side_id, int32_t dst_side_id,
                                                   uint32_t weight) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(
        r->inner->set_route_weight(src_side(src_side_id), static_cast<RouterSideId>(dst_side_id), weight)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_route_weight(SedsRouter* r, int32_t src_side_id, int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->clear_route_weight(src_side(src_side_id), static_cast<RouterSideId>(dst_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_route_priority(SedsRouter* r, int32_t src_side_id, int32_t dst_side_id,
                                                     uint32_t priority) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(
        r->inner->set_route_priority(src_side(src_side_id), static_cast<RouterSideId>(dst_side_id), priority)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_route_priority(SedsRouter* r, int32_t src_side_id, int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->clear_route_priority(src_side(src_side_id), static_cast<RouterSideId>(dst_side_id))));
}

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
// The header declares these only for consumers built with
// SEDS_ENABLE_LATEST_VALUE_EGRESS (an interface definition the library's own
// compile does not see), so declare them here with C linkage.
extern "C" int32_t seds_router_set_latest_value_side(SedsRouter* r, int32_t side);

/// Opt one packed egress into latest pending reports. -1 disables; IDs 0..126.
extern "C" SEDSNET_EXPORT int32_t seds_router_set_latest_value_side(SedsRouter* r, int32_t side) {
    if (r == nullptr || !(side >= -1 && side < 127)) {
        return bad_arg();
    }
    std::optional<RouterSideId> s;
    if (side >= 0) {
        s = static_cast<RouterSideId>(side);
    }
    return ok_or_status(r->inner->set_latest_value_side(s));
}

extern "C" int32_t seds_relay_set_latest_value_side(SedsRelay* r, int32_t side);

/// Opt one relay packed egress into latest pending reports. -1 disables; IDs 0..126.
extern "C" SEDSNET_EXPORT int32_t seds_relay_set_latest_value_side(SedsRelay* r, int32_t side) {
    if (r == nullptr || !(side >= -1 && side < 127)) {
        return bad_arg();
    }
    std::optional<sedsnet::relay::RelaySideId> s;
    if (side >= 0) {
        s = static_cast<sedsnet::relay::RelaySideId>(side);
    }
    return ok_or_status(r->inner->set_latest_value_side(s));
}
#endif

/// Declare a side point to point (one peer): header templates are used
/// before discovery has heard that peer.
extern "C" SEDSNET_EXPORT int32_t seds_router_set_side_point_to_point(SedsRouter* r, uint32_t side_id, bool enabled) {
    if (r == nullptr) {
        return bad_arg();
    }
    return ok_or_status(r->inner->set_side_point_to_point(static_cast<RouterSideId>(side_id), enabled));
}
