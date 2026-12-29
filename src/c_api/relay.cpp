// Port of src/c_api/relay.rs: relay lifecycle, sides, routes and queues.
#include <cstddef>
#include "platform.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#if SEDSNET_FEATURE_STD
#include <chrono>
#endif

#include "sedsnet.h"
#include "../binding_options.hpp"
#include "../relay.hpp"
#include "c_api/relay_handle.hpp"
#include "c_api/router.hpp"
#include "c_api/router_group_helpers.hpp"

using sedsnet::Result;
using sedsnet::TelemetryError;
using sedsnet::c_api::with_packet_view;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::CNowMs;
using sedsnet::c_api::router_group::dtype_from_u32;
using sedsnet::c_api::router_group::FfiClock;
using sedsnet::c_api::router_group::ok_or_status;
using sedsnet::c_api::router_group::route_selection_mode_from_i32;
using sedsnet::c_api::router_group::runtime_memory_from_ffi;
using sedsnet::c_api::router_group::SEDS_OK_CODE;
using sedsnet::c_api::router_group::side_callback_result;
using sedsnet::c_api::router_group::side_transport_profile_from_code;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::c_api::router_group::utf8_arg;
using sedsnet::c_api::router_group::view_to_packet;
using sedsnet::relay::Relay;
using sedsnet::relay::RelayConfig;
using sedsnet::relay::RelaySideId;
using sedsnet::relay::RelaySideOptions;
using sedsnet::router::Clock;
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

/// `src_side_id < 0` -> `None` (callers have rejected anything below -1).
std::optional<RelaySideId> src_side(int32_t src_side_id) {
    if (src_side_id < 0) {
        return std::nullopt;
    }
    return static_cast<RelaySideId>(src_side_id);
}

int32_t seds_relay_add_side_packed_impl(SedsRelay* r, const char* name, size_t name_len, SedsTransmitFn tx,
                                        void* tx_user, bool reliable_enabled, PackedSideMode mode) {
    if (r == nullptr) {
        return bad_arg();
    }

    std::string side_name = side_name_from(name, name_len);

    const Relay& relay = *r->inner;

    if (tx == nullptr) {
        return bad_arg();
    }
    SedsTransmitFn f = tx;
    auto tx_fn = [f, tx_user](std::span<const uint8_t> bytes) -> Result<void> {
        const int32_t code = static_cast<int32_t>(f(bytes.data(), bytes.size(), tx_user));
        return side_callback_result(code, "relay tx error");
    };

    RelaySideOptions opts;
    switch (mode.kind) {
        case PackedSideMode::Kind::Normal:
            opts.reliable_enabled = reliable_enabled;
            opts.link_local_enabled = false;
            break;
        case PackedSideMode::Kind::SmallPackets:
            opts.reliable_enabled = reliable_enabled;
            opts.link_local_enabled = false;
            opts.header_template_enabled = mode.max_frame_bytes != 0;
            opts.max_frame_bytes = mode.max_frame_bytes;
            break;
        case PackedSideMode::Kind::Profile:
            opts = sedsnet::binding_options::relay_side_options_for_profile(
                reliable_enabled, mode.profile, mode.max_frame_bytes, mode.compact_header_target_bytes,
                mode.max_side_transport_templates);
            opts.link_local_enabled = false;
            break;
    }
    const RelaySideId side_id = relay.add_side_packed_with_options(side_name, std::move(tx_fn), opts);
    // Rust `side_id as i32` (truncating).
    return static_cast<int32_t>(side_id);
}

}  // namespace

extern "C" SEDSNET_EXPORT SedsRelay* seds_relay_new(SedsNowMsFn now_ms_cb, void* user) {
    return seds_relay_new_with_memory(now_ms_cb, user, nullptr);
}

extern "C" SEDSNET_EXPORT SedsRelay* seds_relay_new_with_memory(SedsNowMsFn now_ms_cb, void* user,
                                                 const SedsRuntimeMemoryConfig* memory) {
    std::unique_ptr<Clock> clock;
    if (now_ms_cb != nullptr) {
        clock = std::make_unique<FfiClock>(now_ms_cb, user);
    } else {
#if SEDSNET_FEATURE_STD
        // `let start = Instant::now(); Box::new(move || start.elapsed().as_millis() as u64)`:
        // a millisecond closure clock (its `now_ns` is derived from `now_ms`).
        const auto start = std::chrono::steady_clock::now();
        clock = sedsnet::router::make_fn_clock([start]() -> uint64_t {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                    .count());
        });
#else
        clock = std::make_unique<FfiClock>(nullptr, user);
#endif
    }
    auto mem = runtime_memory_from_ffi(memory);
    if (mem.is_err()) {
        return nullptr;
    }

    auto cfg = RelayConfig().with_memory_config(std::move(mem).value());
    if (cfg.is_err()) {
        return nullptr;
    }
    auto relay = std::make_shared<Relay>(std::move(cfg).value(), std::move(clock));
    return new SedsRelay{std::move(relay)};
}

extern "C" SEDSNET_EXPORT void seds_relay_free(SedsRelay* r) {
    if (r == nullptr) {
        return;
    }
    {
        const Relay& relay = *r->inner;
        (void)relay.announce_leave();
        (void)relay.process_tx_queue();
    }
    delete r;
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_sender_id(SedsRelay* r, const char* sender, size_t sender_len) {
    if (r == nullptr || (sender_len > 0 && sender == nullptr)) {
        return as_result(bad_arg());
    }
    std::string_view sender_id;
    if (sender_len != 0) {
        auto s = utf8_arg(sender, sender_len);
        if (!s) {
            return as_result(bad_arg());
        }
        sender_id = *s;
    }
    r->inner->set_sender(sender_id);
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_announce_discovery(SedsRelay* r) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->announce_discovery()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_announce_leave(SedsRelay* r) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->announce_leave()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_poll_discovery(SedsRelay* r, bool* out_did_queue) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    auto res = r->inner->poll_discovery();
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    if (out_did_queue != nullptr) {
        *out_did_queue = res.value();
    }
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_periodic(SedsRelay* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->periodic(timeout_ms)));
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_add_side_packed(SedsRelay* r, const char* name, size_t name_len, SedsTransmitFn tx,
                                              void* tx_user, bool reliable_enabled) {
    return seds_relay_add_side_packed_impl(r, name, name_len, tx, tx_user, reliable_enabled, PackedSideMode{});
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_add_side_packed_small_packets(SedsRelay* r, const char* name, size_t name_len,
                                                            SedsTransmitFn tx, void* tx_user, bool reliable_enabled,
                                                            size_t max_frame_bytes) {
    PackedSideMode mode;
    mode.kind = PackedSideMode::Kind::SmallPackets;
    mode.max_frame_bytes = max_frame_bytes;
    return seds_relay_add_side_packed_impl(r, name, name_len, tx, tx_user, reliable_enabled, mode);
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_add_side_packed_profile(SedsRelay* r, const char* name, size_t name_len,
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
    mode.profile = p.value();
    mode.max_frame_bytes = max_frame_bytes;
    mode.compact_header_target_bytes = compact_header_target_bytes;
    mode.max_side_transport_templates = max_side_transport_templates;
    return seds_relay_add_side_packed_impl(r, name, name_len, tx, tx_user, reliable_enabled, mode);
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_add_side_packet(SedsRelay* r, const char* name, size_t name_len,
                                              SedsEndpointHandlerFn tx, void* tx_user, bool reliable_enabled) {
    if (r == nullptr) {
        return bad_arg();
    }

    std::string side_name = side_name_from(name, name_len);

    const Relay& relay = *r->inner;

    if (tx == nullptr) {
        return bad_arg();
    }
    SedsEndpointHandlerFn cb_fn = tx;

    auto tx_closure = [cb_fn, tx_user](const sedsnet::Packet& pkt) -> Result<void> {
        const int32_t code = with_packet_view(
            pkt, [&](const SedsPacketView& view) { return static_cast<int32_t>(cb_fn(&view, tx_user)); });
        return side_callback_result(code, "relay packet tx error");
    };

    RelaySideOptions opts;
    opts.reliable_enabled = reliable_enabled;
    opts.link_local_enabled = false;
    const RelaySideId side_id = relay.add_side_packet_with_options(side_name, std::move(tx_closure), opts);
    return static_cast<int32_t>(side_id);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_remove_side(SedsRelay* r, int32_t side_id) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->remove_side(static_cast<RelaySideId>(side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_side_ingress_enabled(SedsRelay* r, int32_t side_id, bool enabled) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->set_side_ingress_enabled(static_cast<RelaySideId>(side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_side_egress_enabled(SedsRelay* r, int32_t side_id, bool enabled) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->set_side_egress_enabled(static_cast<RelaySideId>(side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_side_link_estimate(SedsRelay* r, int32_t side_id, uint64_t rate_bps,
                                                        uint32_t latency_us) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->set_side_link_estimate(static_cast<RelaySideId>(side_id), rate_bps, latency_us)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_note_side_link_probe_sample(SedsRelay* r, int32_t side_id, size_t bytes,
                                                             uint64_t duration_ms) {
    if (r == nullptr || side_id < 0) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->note_side_link_probe_sample(static_cast<RelaySideId>(side_id), bytes, duration_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_route(SedsRelay* r, int32_t src_side_id, int32_t dst_side_id, bool enabled) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->set_route(src_side(src_side_id), static_cast<RelaySideId>(dst_side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_route(SedsRelay* r, int32_t src_side_id, int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->clear_route(src_side(src_side_id), static_cast<RelaySideId>(dst_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_typed_route(SedsRelay* r, int32_t src_side_id, uint32_t ty, int32_t dst_side_id,
                                                 bool enabled) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    auto t = dtype_from_u32(ty);
    if (t.is_err()) {
        return as_result(status_from_err(t.error()));
    }
    return as_result(ok_or_status(
        r->inner->set_typed_route(src_side(src_side_id), t.value(), static_cast<RelaySideId>(dst_side_id), enabled)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_typed_route(SedsRelay* r, int32_t src_side_id, uint32_t ty,
                                                   int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    auto t = dtype_from_u32(ty);
    if (t.is_err()) {
        return as_result(status_from_err(t.error()));
    }
    return as_result(ok_or_status(
        r->inner->clear_typed_route(src_side(src_side_id), t.value(), static_cast<RelaySideId>(dst_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_source_route_mode(SedsRelay* r, int32_t src_side_id,
                                                       SedsRouteSelectionMode mode) {
    if (r == nullptr || src_side_id < -1) {
        return as_result(bad_arg());
    }
    auto m = route_selection_mode_from_i32(static_cast<int32_t>(mode));
    if (m.is_err()) {
        return as_result(status_from_err(m.error()));
    }
    return as_result(ok_or_status(r->inner->set_source_route_mode(src_side(src_side_id), m.value())));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_source_route_mode(SedsRelay* r, int32_t src_side_id) {
    if (r == nullptr || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->clear_source_route_mode(src_side(src_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_route_weight(SedsRelay* r, int32_t src_side_id, int32_t dst_side_id,
                                                  uint32_t weight) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(
        r->inner->set_route_weight(src_side(src_side_id), static_cast<RelaySideId>(dst_side_id), weight)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_route_weight(SedsRelay* r, int32_t src_side_id, int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->clear_route_weight(src_side(src_side_id), static_cast<RelaySideId>(dst_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_set_route_priority(SedsRelay* r, int32_t src_side_id, int32_t dst_side_id,
                                                    uint32_t priority) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(
        r->inner->set_route_priority(src_side(src_side_id), static_cast<RelaySideId>(dst_side_id), priority)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_route_priority(SedsRelay* r, int32_t src_side_id, int32_t dst_side_id) {
    if (r == nullptr || dst_side_id < 0 || src_side_id < -1) {
        return as_result(bad_arg());
    }
    return as_result(
        ok_or_status(r->inner->clear_route_priority(src_side(src_side_id), static_cast<RelaySideId>(dst_side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_rx_packed_from_side(SedsRelay* r, uint32_t side_id, const uint8_t* bytes,
                                                     size_t len) {
    if (r == nullptr || (len > 0 && bytes == nullptr)) {
        return as_result(bad_arg());
    }
    const std::span<const uint8_t> slice = len == 0 ? std::span<const uint8_t>() : std::span<const uint8_t>(bytes, len);
    return as_result(ok_or_status(r->inner->rx_packed_from_side(static_cast<RelaySideId>(side_id), slice)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_rx_packet_from_side(SedsRelay* r, uint32_t side_id, const SedsPacketView* view) {
    if (r == nullptr || view == nullptr) {
        return as_result(bad_arg());
    }
    auto pkt = view_to_packet(*view);
    if (!pkt) {
        return as_result(status_from_err(TelemetryError::InvalidType()));
    }
    return as_result(ok_or_status(r->inner->rx_from_side(static_cast<RelaySideId>(side_id), std::move(*pkt))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_process_rx_queue(SedsRelay* r) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->process_rx_queue()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_process_tx_queue(SedsRelay* r) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->process_tx_queue()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_process_all_queues(SedsRelay* r) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->process_all_queues()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_queues(SedsRelay* r) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    r->inner->clear_queues();
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_process_rx_queue_with_timeout(SedsRelay* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->process_rx_queue_with_timeout(timeout_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_process_tx_queue_with_timeout(SedsRelay* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->process_tx_queue_with_timeout(timeout_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_process_all_queues_with_timeout(SedsRelay* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->process_all_queues_with_timeout(timeout_ms)));
}

/// Drain queued work; the application must poll periodic maintenance separately.
extern "C" SEDSNET_EXPORT SedsResult seds_relay_drain_queues_with_timeout(SedsRelay* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return as_result(bad_arg());
    }
    return as_result(ok_or_status(r->inner->drain_queues_with_timeout(timeout_ms)));
}
