// Port of src/c_api/managed.rs: reliable completion, discovery,
// managed/network variables and periodic service.
#include <algorithm>
#include "platform.hpp"
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <utility>

#include "sedsnet.h"
#include "../router.hpp"
#include "../wire_format.hpp"
#include "c_api/router.hpp"
#include "c_api/router_group_helpers.hpp"
#include "c_api/router_handle.hpp"

#if SEDSNET_FEATURE_TIMESYNC
#include "../timesync_discipline.hpp"
#endif

using sedsnet::DataType;
using sedsnet::Packet;
using sedsnet::Result;
using sedsnet::TelemetryError;
using sedsnet::c_api::with_packet_view;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::ok_or_status;
using sedsnet::c_api::router_group::SEDS_OK_CODE;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::router::RouterSideId;

namespace {

SedsResult bad_arg() { return as_result(status_from_err(TelemetryError::BadArg())); }

/// `i32::try_from(len).unwrap_or(i32::MAX)`.
int32_t len_i32(size_t len) { return len > static_cast<size_t>(INT32_MAX) ? INT32_MAX : static_cast<int32_t>(len); }

std::optional<uint64_t> stale_after(uint32_t stale_after_ms) {
    if (stale_after_ms == 0) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(stale_after_ms);
}

/// Shared tail of the two packed-copy functions.
int32_t copy_packed(const Packet& pkt, uint8_t* out, size_t out_len) {
    const auto bytes = sedsnet::wire_format::pack_packet(pkt);
    if (out_len < bytes.size()) {
        return status_from_err(TelemetryError::SizeMismatch(bytes.size(), out_len));
    }
    if (bytes.size() != 0) {
        std::memcpy(out, bytes.data(), bytes.size());
    }
    return len_i32(bytes.size());
}

/// `unpack_packet(data).and_then(|pkt| { pkt.validate()?; f(pkt) })`.
template <class F>
SedsResult unpack_validate_then(const uint8_t* bytes, size_t len, F&& f) {
    std::span<const uint8_t> data = len == 0 ? std::span<const uint8_t>() : std::span<const uint8_t>(bytes, len);
    auto pkt = sedsnet::wire_format::unpack_packet(data);
    if (pkt.is_err()) {
        return as_result(status_from_err(pkt.error()));
    }
    auto valid = pkt->validate();
    if (valid.is_err()) {
        return as_result(status_from_err(valid.error()));
    }
    return as_result(ok_or_status(f(std::move(pkt).value())));
}

}  // namespace

/// Completes one pending end-to-end reliable send by packet id. SEDS_OK when
/// it was pending and is now complete, a not-found status when nothing was
/// pending, and a permission-denied status for urgent types.
extern "C" SEDSNET_EXPORT SedsResult seds_router_complete_reliable(SedsRouter* r, uint64_t packet_id) {
    if (r == nullptr) {
        return bad_arg();
    }
    auto res = r->inner->complete_reliable(packet_id);
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    if (*res) {
        return as_result(SEDS_OK_CODE);
    }
    return as_result(status_from_err(TelemetryError::Io("reliable send not pending")));
}

/// True when `bytes` (a frame this router handed to `side_id`) is a relayed
/// reliable copy every destination owner has already acknowledged.
extern "C" SEDSNET_EXPORT bool seds_router_relayed_frame_satisfied(SedsRouter* r, uint32_t side_id, const uint8_t* bytes, size_t len) {
    if (r == nullptr || bytes == nullptr || len == 0) {
        return false;
    }
    return r->inner->relayed_frame_satisfied(static_cast<RouterSideId>(side_id), std::span<const uint8_t>(bytes, len));
}

#if SEDSNET_FEATURE_TIMESYNC
/// Decodes a 7-bit time sync error code to an upper bound in microseconds;
/// UINT32_MAX for 127 (unknown).
extern "C" SEDSNET_EXPORT uint32_t seds_timesync_error_code_us(uint8_t code) {
    const uint64_t ns = sedsnet::timesync_discipline::decode_error_code(code);
    if (ns == UINT64_MAX) {
        return UINT32_MAX;
    }
    return static_cast<uint32_t>(std::min<uint64_t>(ns / 1'000, static_cast<uint64_t>(UINT32_MAX - 1)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_poll_timesync(SedsRouter* r, bool* out_did_queue) {
    if (r == nullptr) {
        return bad_arg();
    }
    auto res = r->inner->poll_timesync();
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    if (out_did_queue != nullptr) {
        *out_did_queue = *res;
    }
    return as_result(SEDS_OK_CODE);
}
#endif

extern "C" SEDSNET_EXPORT SedsResult seds_router_announce_discovery(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->announce_discovery()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_announce_leave(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->announce_leave()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_poll_discovery(SedsRouter* r, bool* out_did_queue) {
    if (r == nullptr) {
        return bad_arg();
    }
    auto res = r->inner->poll_discovery();
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    if (out_did_queue != nullptr) {
        *out_did_queue = *res;
    }
    return as_result(SEDS_OK_CODE);
}

// `ty: DataType` crosses the ABI as its raw `u32` (no registry check).

extern "C" SEDSNET_EXPORT SedsResult seds_router_enable_managed_variable(SedsRouter* r, SedsDataType ty) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->enable_managed_variable(DataType(ty))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_enable_network_variable(SedsRouter* r, SedsDataType ty, bool can_read,
                                                          bool can_write) {
    if (r == nullptr) {
        return bad_arg();
    }
    sedsnet::router::NetworkVariablePermissions perms;
    perms.read = can_read;
    perms.write = can_write;
    return as_result(ok_or_status(r->inner->enable_network_variable(DataType(ty), perms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_on_network_variable_update(SedsRouter* r, SedsDataType ty, SedsEndpointHandlerFn cb,
                                                             void* user) {
    if (r == nullptr) {
        return bad_arg();
    }
    if (cb == nullptr) {
        return bad_arg();
    }
    SedsEndpointHandlerFn cb_fn = cb;
    return as_result(ok_or_status(
        r->inner->on_network_variable_update(DataType(ty), [cb_fn, user](const Packet& pkt) -> Result<void> {
            const int32_t code = with_packet_view(
                pkt, [&](const SedsPacketView& view) { return static_cast<int32_t>(cb_fn(&view, user)); });
            if (code == SEDS_OK_CODE) {
                return sedsnet::Ok();
            }
            return sedsnet::Err(TelemetryError::Io("network variable update handler error"));
        })));
}

extern "C" SEDSNET_EXPORT void seds_router_disable_managed_variable(SedsRouter* r, SedsDataType ty) {
    if (r == nullptr) {
        return;
    }
    r->inner->disable_managed_variable(DataType(ty));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_invalidate_network_variable_cache(SedsRouter* r, SedsDataType ty,
                                                                    bool* out_invalidated) {
    if (r == nullptr) {
        return bad_arg();
    }
    const bool invalidated = r->inner->invalidate_network_variable_cache(DataType(ty));
    if (out_invalidated != nullptr) {
        *out_invalidated = invalidated;
    }
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_network_variable_caches(SedsRouter* r, size_t* out_count) {
    if (r == nullptr) {
        return bad_arg();
    }
    const size_t count = r->inner->clear_network_variable_caches();
    if (out_count != nullptr) {
        *out_count = count;
    }
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_request_managed_variable(SedsRouter* r, SedsDataType ty) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->request_managed_variable(DataType(ty))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_network_variable_packed(SedsRouter* r, const uint8_t* bytes, size_t len) {
    if (r == nullptr || bytes == nullptr) {
        return bad_arg();
    }
    return unpack_validate_then(bytes, len, [r](Packet pkt) { return r->inner->set_network_variable(std::move(pkt)); });
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_seed_managed_variable_packed(SedsRouter* r, const uint8_t* bytes, size_t len) {
    if (r == nullptr || bytes == nullptr) {
        return bad_arg();
    }
    return unpack_validate_then(bytes, len, [r](Packet pkt) { return r->inner->seed_managed_variable(std::move(pkt)); });
}

extern "C" SEDSNET_EXPORT int32_t seds_router_cached_managed_variable_packed_len(SedsRouter* r, SedsDataType ty) {
    if (r == nullptr) {
        return status_from_err(TelemetryError::BadArg());
    }
    auto pkt = r->inner->cached_managed_variable(DataType(ty));
    if (!pkt) {
        return 0;
    }
    return len_i32(sedsnet::wire_format::pack_packet(*pkt).size());
}

extern "C" SEDSNET_EXPORT int32_t seds_router_get_network_variable_packed_len(SedsRouter* r, SedsDataType ty,
                                                               uint32_t stale_after_ms) {
    if (r == nullptr) {
        return status_from_err(TelemetryError::BadArg());
    }
    auto res = r->inner->get_network_variable(DataType(ty), stale_after(stale_after_ms));
    if (res.is_err()) {
        return status_from_err(res.error());
    }
    if (!res->has_value()) {
        return 0;
    }
    return len_i32(sedsnet::wire_format::pack_packet(**res).size());
}

extern "C" SEDSNET_EXPORT int32_t seds_router_cached_managed_variable_packed(SedsRouter* r, SedsDataType ty, uint8_t* out,
                                                              size_t out_len) {
    if (r == nullptr || out == nullptr) {
        return status_from_err(TelemetryError::BadArg());
    }
    auto pkt = r->inner->cached_managed_variable(DataType(ty));
    if (!pkt) {
        return 0;
    }
    return copy_packed(*pkt, out, out_len);
}

extern "C" SEDSNET_EXPORT int32_t seds_router_get_network_variable_packed(SedsRouter* r, SedsDataType ty, uint32_t stale_after_ms,
                                                           uint8_t* out, size_t out_len) {
    if (r == nullptr || out == nullptr) {
        return status_from_err(TelemetryError::BadArg());
    }
    auto res = r->inner->get_network_variable(DataType(ty), stale_after(stale_after_ms));
    if (res.is_err()) {
        return status_from_err(res.error());
    }
    if (!res->has_value()) {
        return 0;
    }
    return copy_packed(**res, out, out_len);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_periodic(SedsRouter* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->periodic(timeout_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_periodic_no_timesync(SedsRouter* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->periodic_no_timesync(timeout_ms)));
}
