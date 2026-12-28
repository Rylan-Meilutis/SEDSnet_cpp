// Local copies of shared C API helpers used by the router group of the C ABI
// (src/c_api/{router,sides,queues,timesync,timesync_sources,managed,p2p}.cpp).
//
// Every item here is a faithful copy of an upstream helper that lives in
// src/c_api.rs, src/c_api/types.rs, src/c_api/util.rs, src/c_api/runtime.rs
// or src/c_api/identity.rs, which other ports own. They are collected in
// this one internal header (not repeated per file) so the integrator can
// delete it and switch the includes to the shared helpers in one step.
// Each item carries `// TODO(capi-merge): use shared helper <name>`.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "sedsnet.h"
#include "../error.hpp"
#include "../packet.hpp"
#include "../router.hpp"

namespace sedsnet::c_api::router_group {

/// `SedsResult::SedsOk` through `status_from_result_code`.
inline constexpr int32_t SEDS_OK_CODE = 0;

// TODO(capi-merge): use shared helper status_from_err (types.rs).
inline int32_t status_from_err(const TelemetryError& e) { return static_cast<int32_t>(e.to_error_code()); }

// TODO(capi-merge): use shared helper ok_or_status (types.rs).
inline int32_t ok_or_status(const Result<void>& r) { return r.is_ok() ? SEDS_OK_CODE : status_from_err(r.error()); }

/// `int32_t` status -> the header's `SedsResult` return type (same ABI as the
/// `i32` upstream returns; the value is passed through unchanged).
inline SedsResult as_result(int32_t code) { return static_cast<SedsResult>(code); }

// TODO(capi-merge): use shared helper side_callback_result (types.rs).
// A side callback returning SEDS_IO has not accepted the frame: keep
// ownership in the router queue instead of treating backpressure as a
// permanent handler failure.
inline Result<void> side_callback_result(int32_t code, const char* error) {
    if (code == SEDS_OK_CODE) {
        return Ok();
    }
    if (code == status_from_err(TelemetryError::Io("side tx busy"))) {
        return Err(TelemetryError::Io("side tx busy"));
    }
    return Err(TelemetryError::Io(error));
}

/// Rust `from_utf8(slice::from_raw_parts(ptr, len))`; the caller has checked
/// `ptr` is non-null or `len == 0`.
inline std::optional<std::string_view> utf8_arg(const char* ptr, size_t len) {
    if (len == 0) {
        return std::string_view();
    }
    std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(ptr), len);
    if (!packet::detail::utf8_valid(bytes)) {
        return std::nullopt;
    }
    return std::string_view(ptr, len);
}

// TODO(capi-merge): use shared helper str_arg (identity.rs).
/// `Ok("")` for `len == 0`; `Err(BadArg status)` for NULL or invalid UTF-8.
inline std::pair<std::optional<std::string_view>, int32_t> str_arg(const char* ptr_in, size_t len) {
    if (len == 0) {
        return {std::string_view(), SEDS_OK_CODE};
    }
    if (ptr_in == nullptr) {
        return {std::nullopt, status_from_err(TelemetryError::BadArg())};
    }
    auto s = utf8_arg(ptr_in, len);
    if (!s) {
        return {std::nullopt, status_from_err(TelemetryError::BadArg())};
    }
    return {s, SEDS_OK_CODE};
}

// TODO(capi-merge): use shared helper dtype_from_u32 (types.rs).
inline Result<DataType> dtype_from_u32(uint32_t x) {
    auto ty = DataType::try_from_u32(x);
    if (!ty) {
        return Err(TelemetryError::InvalidType());
    }
    return *ty;
}

// TODO(capi-merge): use shared helper route_selection_mode_from_i32 (types.rs).
inline Result<RouteSelectionMode> route_selection_mode_from_i32(int32_t x) {
    switch (x) {
        case 0:
            return RouteSelectionMode::Fanout;
        case 1:
            return RouteSelectionMode::Weighted;
        case 2:
            return RouteSelectionMode::Failover;
        default:
            return Err(TelemetryError::BadArg());
    }
}

// TODO(capi-merge): use shared helper side_transport_profile_from_code (types.rs).
inline Result<router::SideTransportProfile> side_transport_profile_from_code(uint32_t code) {
    switch (code) {
        case 0:
            return router::SideTransportProfile::Canonical;
        case 1:
            return router::SideTransportProfile::Template;
        case 2:
            return router::SideTransportProfile::Ipv6Like;
        case 3:
            return router::SideTransportProfile::Ipv4Like;
        default:
            return Err(TelemetryError::BadArg());
    }
}

// TODO(capi-merge): use shared helper runtime_memory_from_ffi (types.rs).
inline Result<config::RuntimeMemoryConfig> runtime_memory_from_ffi(const SedsRuntimeMemoryConfig* ptr) {
    if (ptr == nullptr) {
        return config::RuntimeMemoryConfig{};
    }
    const SedsRuntimeMemoryConfig cfg = *ptr;
    return config::RuntimeMemoryConfig::make(cfg.max_queue_budget, cfg.max_recent_rx_ids, cfg.starting_queue_size,
                                             cfg.queue_grow_step);
}

// TODO(capi-merge): use shared helper view_to_packet (util.rs).
/// Convert a C `SedsPacketView` into an owned `Packet`; `nullopt` when the
/// type, endpoints or sender are invalid or inconsistent.
inline std::optional<Packet> view_to_packet(const SedsPacketView& view) {
    auto ty = DataType::try_from_u32(view.ty);
    if (!ty) {
        return std::nullopt;
    }
    // Upstream builds the slices with `slice::from_raw_parts`, which requires
    // a non-null pointer; a NULL array with a nonzero length is rejected here
    // instead of being dereferenced.
    if (view.endpoints == nullptr && view.num_endpoints != 0) {
        return std::nullopt;
    }
    std::vector<DataEndpoint> eps;
    eps.reserve(view.num_endpoints);
    for (size_t i = 0; i < view.num_endpoints; ++i) {
        auto ep = DataEndpoint::try_from_u32(view.endpoints[i]);
        if (!ep) {
            return std::nullopt;
        }
        eps.push_back(*ep);
    }
    std::string_view sender;
    if (view.sender != nullptr && view.sender_len != 0) {
        auto s = utf8_arg(view.sender, view.sender_len);
        if (!s) {
            return std::nullopt;
        }
        sender = *s;
    }
    if (view.payload == nullptr && view.payload_len != 0) {
        return std::nullopt;
    }
    std::span<const uint8_t> bytes =
        view.payload_len == 0 ? std::span<const uint8_t>() : std::span<const uint8_t>(view.payload, view.payload_len);
    if (view.data_size != view.payload_len) {
        return std::nullopt;
    }
    SharedBytes payload = SharedBytes::copy_from(bytes);
    auto pkt = Packet::make(*ty, std::span<const DataEndpoint>(eps.data(), eps.size()), sender, view.timestamp,
                            std::move(payload));
    if (pkt.is_err()) {
        return std::nullopt;
    }
    // A nonzero epoch on a view passed in is stated; 0 leaves it to the router.
    if (view.time_epoch != 0) {
        return std::move(pkt).value().with_time_epoch(view.time_epoch);
    }
    return std::move(pkt).value();
}

#if SEDSNET_FEATURE_TIMESYNC
// TODO(capi-merge): use shared helper write_network_time (types.rs).
inline void write_network_time(SedsNetworkTime* out, const timesync::NetworkTimeReading& reading) {
    out->has_unix_time_ms = reading.unix_time_ms.has_value();
    out->unix_time_ms = reading.unix_time_ms.value_or(0);
    out->has_year = reading.time.year.has_value();
    out->year = reading.time.year.value_or(0);
    out->has_month = reading.time.month.has_value();
    out->month = reading.time.month.value_or(0);
    out->has_day = reading.time.day.has_value();
    out->day = reading.time.day.value_or(0);
    out->has_hour = reading.time.hour.has_value();
    out->hour = reading.time.hour.value_or(0);
    out->has_minute = reading.time.minute.has_value();
    out->minute = reading.time.minute.value_or(0);
    out->has_second = reading.time.second.has_value();
    out->second = reading.time.second.value_or(0);
    out->has_nanosecond = reading.time.nanosecond.has_value();
    out->nanosecond = reading.time.nanosecond.value_or(0);
}
#endif

}  // namespace sedsnet::c_api::router_group

namespace sedsnet::c_api {
// TODO(capi-merge): use shared helper clock_us (runtime.rs). Upstream keeps
// the `seds_set_clock_us` callback in runtime.rs (`static CLOCK_US`) and
// reads it with `clock_us()`; the runtime port must define this function
// (None when no microsecond clock is installed) so `FfiClock` sees the
// same callback.
std::optional<uint64_t> clock_us();
}  // namespace sedsnet::c_api

namespace sedsnet::c_api::router_group {

/// `CNowMs`.
using CNowMs = SedsNowMsFn;

// TODO(capi-merge): use shared helper FfiClock (runtime.rs).
/// FFI-facing clock adapter that calls back into C when present.
class FfiClock final : public router::Clock {
public:
    FfiClock(CNowMs cb, void* user) : cb_(cb), user_(user) {}

    uint64_t now_ms() const override {
        if (auto us = clock_us()) {
            return *us / 1'000;
        }
        if (cb_ != nullptr) {
            return cb_(user_);
        }
        return 0;
    }

    uint64_t now_ns() const override {
        if (auto us = clock_us()) {
            return router::sat_mul_u64(*us, 1'000);
        }
        return router::sat_mul_u64(now_ms(), 1'000'000);
    }

private:
    CNowMs cb_;
    void* user_;
};

}  // namespace sedsnet::c_api::router_group
