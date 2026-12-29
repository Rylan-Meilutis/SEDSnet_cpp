// Port of src/c_api/timesync_sources.rs: time sync configuration and named
// network-time sources beyond the basic `seds_router_configure_timesync` /
// local-time setters (feature `timesync`).
#include <cstdint>
#include "platform.hpp"
#include <optional>

#include "sedsnet.h"
#include "../router.hpp"
#include "c_api/router_group_helpers.hpp"
#include "c_api/router_handle.hpp"

#if SEDSNET_FEATURE_TIMESYNC

using sedsnet::TelemetryError;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::SEDS_OK_CODE;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::c_api::router_group::str_arg;
using sedsnet::timesync::PartialNetworkTime;
using sedsnet::timesync::TimeSyncConfig;
using sedsnet::timesync::TimeSyncRole;

/// `seds_router_configure_timesync` with every `TimeSyncConfig` field.
extern "C" SEDSNET_EXPORT SedsResult seds_router_configure_timesync_ex(SedsRouter* r, bool enabled, uint32_t role, uint64_t priority,
                                                        uint64_t source_timeout_ms, uint64_t announce_interval_ms,
                                                        uint64_t request_interval_ms, bool consumer_promotion_enabled,
                                                        uint32_t max_slew_ppm, uint64_t step_threshold_ms,
                                                        uint32_t reference_slew_ppm) {
    if (r == nullptr) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    const auto& router = *r->inner;
    if (!enabled) {
        router.set_timesync_config(std::nullopt);
        return as_result(SEDS_OK_CODE);
    }
    TimeSyncRole ts_role;
    switch (role) {
        case 0:
            ts_role = TimeSyncRole::Consumer;
            break;
        case 1:
            ts_role = TimeSyncRole::Source;
            break;
        case 2:
            ts_role = TimeSyncRole::Auto;
            break;
        default:
            return as_result(status_from_err(TelemetryError::BadArg()));
    }
    TimeSyncConfig cfg;
    cfg.role = ts_role;
    cfg.priority = priority;
    cfg.source_timeout_ms = source_timeout_ms;
    cfg.announce_interval_ms = announce_interval_ms;
    cfg.request_interval_ms = request_interval_ms;
    cfg.consumer_promotion_enabled = consumer_promotion_enabled;
    cfg.max_slew_ppm = max_slew_ppm;
    cfg.step_threshold_ms = step_threshold_ms;
    cfg.reference_slew_ppm = reference_slew_ppm;
    router.set_timesync_config(cfg);
    return as_result(SEDS_OK_CODE);
}

/// Supply (or refresh) a named network-time source with its priority; fields
/// with `has_* == false` are left to other sources. `has_ttl == false` keeps
/// it until cleared with `seds_router_clear_network_time_source`.
extern "C" SEDSNET_EXPORT SedsResult seds_router_update_network_time_source(
    SedsRouter* r, const char* source, size_t source_len, uint64_t priority, bool has_year, int32_t year,
    bool has_month, uint8_t month, bool has_day, uint8_t day, bool has_hour, uint8_t hour, bool has_minute,
    uint8_t minute, bool has_second, uint8_t second, bool has_nanosecond, uint32_t nanosecond, bool has_ttl,
    uint64_t ttl_ms) {
    if (r == nullptr || source_len == 0) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    auto [name, status] = str_arg(source, source_len);
    if (!name) {
        return as_result(status);
    }
    PartialNetworkTime t;
    if (has_year) t.year = year;
    if (has_month) t.month = month;
    if (has_day) t.day = day;
    if (has_hour) t.hour = hour;
    if (has_minute) t.minute = minute;
    if (has_second) t.second = second;
    if (has_nanosecond) t.nanosecond = nanosecond;
    std::optional<uint64_t> ttl;
    if (has_ttl) {
        ttl = ttl_ms;
    }
    r->inner->update_network_time_source(*name, priority, t, ttl);
    return as_result(SEDS_OK_CODE);
}

/// Remove every locally supplied network-time fragment.
extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_local_network_time(SedsRouter* r) {
    if (r == nullptr) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    r->inner->clear_local_network_time();
    return as_result(SEDS_OK_CODE);
}

/// Remove a named network-time source.
extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_network_time_source(SedsRouter* r, const char* source, size_t source_len) {
    if (r == nullptr) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    auto [name, status] = str_arg(source, source_len);
    if (!name) {
        return as_result(status);
    }
    r->inner->clear_network_time_source(*name);
    return as_result(SEDS_OK_CODE);
}

#endif  // SEDSNET_FEATURE_TIMESYNC
