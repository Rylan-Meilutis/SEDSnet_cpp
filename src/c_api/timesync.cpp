// Port of src/c_api/timesync.rs: network time, time synchronization
// configuration and local time sources (feature `timesync`).
#include <algorithm>
#include "platform.hpp"
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

#include "sedsnet.h"
#include "../i128_ops.hpp"
#include "../router.hpp"
#include "c_api/router_group_helpers.hpp"
#include "c_api/router_handle.hpp"

#if SEDSNET_FEATURE_TIMESYNC

using sedsnet::TelemetryError;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::ok_or_status;
using sedsnet::c_api::router_group::SEDS_OK_CODE;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::router::RouterSideId;
using sedsnet::timesync::PartialNetworkTime;
using sedsnet::timesync::TimeSyncConfig;
using sedsnet::timesync::TimeSyncRole;

namespace {

SedsResult bad_arg() { return as_result(status_from_err(TelemetryError::BadArg())); }

SedsResult set_local(SedsRouter* r, const PartialNetworkTime& time) {
    auto res = r->inner->try_set_local_network_time(time);
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    return as_result(SEDS_OK_CODE);
}

/// `(millisecond as u32).saturating_mul(1_000_000)` (cannot saturate for a
/// `u16`, kept for traceability).
uint32_t millis_to_nanos(uint16_t millisecond) {
    const uint64_t ns = static_cast<uint64_t>(millisecond) * 1'000'000ULL;
    return ns > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(ns);
}

std::span<const uint8_t> byte_span(const uint8_t* bytes, size_t len) {
    return len == 0 ? std::span<const uint8_t>() : std::span<const uint8_t>(bytes, len);
}

}  // namespace

extern "C" SEDSNET_EXPORT SedsResult seds_router_get_network_time_ms(SedsRouter* r, uint64_t* out_ms) {
    if (r == nullptr || out_ms == nullptr) {
        return bad_arg();
    }
    auto ms = r->inner->network_time_ms();
    if (!ms) {
        return as_result(status_from_err(TelemetryError::Io("network time unavailable")));
    }
    *out_ms = *ms;
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_get_network_time(SedsRouter* r, SedsNetworkTime* out) {
    if (r == nullptr || out == nullptr) {
        return bad_arg();
    }
    auto reading = r->inner->network_time();
    if (!reading) {
        return as_result(status_from_err(TelemetryError::Io("network time unavailable")));
    }
    sedsnet::c_api::router_group::write_network_time(out, *reading);
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_configure_timesync(SedsRouter* r, bool enabled, uint32_t role, uint64_t priority,
                                                     uint64_t source_timeout_ms, uint64_t announce_interval_ms,
                                                     uint64_t request_interval_ms) {
    if (r == nullptr) {
        return bad_arg();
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
            return bad_arg();
    }

    TimeSyncConfig cfg;  // ..TimeSyncConfig::default()
    cfg.role = ts_role;
    cfg.priority = priority;
    cfg.source_timeout_ms = source_timeout_ms;
    cfg.announce_interval_ms = announce_interval_ms;
    cfg.request_interval_ms = request_interval_ms;
    cfg.consumer_promotion_enabled = true;
    router.set_timesync_config(cfg);
    return as_result(SEDS_OK_CODE);
}

/// Current network time in Unix microseconds (time sync builds).
extern "C" SEDSNET_EXPORT SedsResult seds_router_get_network_time_us(SedsRouter* r, uint64_t* out_us) {
    if (r == nullptr || out_us == nullptr) {
        return bad_arg();
    }
    auto ns = r->inner->network_time_ns();
    if (ns && !sedsnet::i128_is_negative(*ns)) {
        // `(ns / 1_000) as u64`.
        *out_us = sedsnet::i128_as_u64(sedsnet::i128_div_small(*ns, 1'000));
        return as_result(SEDS_OK_CODE);
    }
    return as_result(status_from_err(TelemetryError::Io("network time unavailable")));
}

/// Reads this node's time sync quality.
extern "C" SEDSNET_EXPORT SedsResult seds_router_get_timesync_status(SedsRouter* r, SedsTimeSyncStatus* out) {
    if (r == nullptr || out == nullptr) {
        return bad_arg();
    }
    auto st_opt = r->inner->timesync_status();
    if (!st_opt) {
        return as_result(status_from_err(TelemetryError::Io("time sync not configured")));
    }
    const auto& st = *st_opt;
    auto clamp_u32 = [](uint64_t v) { return static_cast<uint32_t>(std::min<uint64_t>(v, UINT32_MAX)); };
    auto clamp_i32 = [](int64_t v) { return static_cast<int32_t>(std::clamp<int64_t>(v, INT32_MIN, INT32_MAX)); };
    SedsTimeSyncStatus s{};
    s.state = sedsnet::timesync_discipline::sync_state_code(st.state);
    s.stratum = st.stratum;
    s.is_reference = st.is_reference ? 1 : 0;
    s.health_byte = st.health_byte();
    s.error_bound_us = st.error_bound_ns == UINT64_MAX ? UINT32_MAX : clamp_u32(st.error_bound_ns / 1'000);
    s.offset_us = clamp_i32(st.offset_ns / 1'000);
    s.rate_ppb = clamp_i32(st.rate_ppb);
    s.last_sample_age_ms = clamp_u32(st.last_sample_age_ms);
    s.epoch = st.epoch;
    s.newest_seen_epoch = st.newest_seen_epoch;
    s.holding = st.holding ? 1 : 0;
    s.steps_allowed = st.steps_allowed ? 1 : 0;
    s.last_step_reason = st.last_step ? sedsnet::timesync::step_reason_code(st.last_step->reason) : 0;
    s._reserved = 0;
    s.steps = st.steps;
    s.last_step_age_ms = st.last_step ? clamp_u32(st.last_step->age_ms) : UINT32_MAX;
    s.last_step_delta_ms = st.last_step ? st.last_step->delta_ns / 1'000'000 : 0;
    s.last_step_from_epoch = st.last_step ? st.last_step->from_epoch : 0;
    s.last_step_to_epoch = st.last_step ? st.last_step->to_epoch : 0;
    *out = s;
    return as_result(SEDS_OK_CODE);
}

/// Sets the step policy without resetting time sync state. 0 keeps the
/// current value of either.
extern "C" SEDSNET_EXPORT SedsResult seds_router_set_timesync_step_policy(SedsRouter* r, uint64_t step_threshold_ms,
                                                           uint32_t reference_slew_ppm) {
    if (r == nullptr) {
        return bad_arg();
    }
    std::optional<uint64_t> threshold;
    if (step_threshold_ms != 0) {
        threshold = step_threshold_ms;
    }
    std::optional<uint32_t> slew;
    if (reference_slew_ppm != 0) {
        slew = reference_slew_ppm;
    }
    if (r->inner->set_timesync_step_policy(threshold, slew)) {
        return as_result(SEDS_OK_CODE);
    }
    return as_result(status_from_err(TelemetryError::Io("time sync not configured")));
}

/// Allows or inhibits steps of this node's clock by local sources.
extern "C" SEDSNET_EXPORT SedsResult seds_router_set_timesync_steps_allowed(SedsRouter* r, bool allowed) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->set_timesync_steps_allowed(allowed);
    return as_result(SEDS_OK_CODE);
}

/// Current network time (Unix ms) and its time-base epoch, read together.
extern "C" SEDSNET_EXPORT SedsResult seds_router_get_network_time_ms_with_epoch(SedsRouter* r, uint64_t* out_ms, uint16_t* out_epoch) {
    if (r == nullptr || out_ms == nullptr || out_epoch == nullptr) {
        return bad_arg();
    }
    auto v = r->inner->network_time_ms_with_epoch();
    if (!v) {
        return as_result(status_from_err(TelemetryError::Io("network time unavailable")));
    }
    *out_ms = v->first;
    *out_epoch = v->second;
    return as_result(SEDS_OK_CODE);
}

/// Age of a `(time_epoch, timestamp_ms)` stamp against this node's network
/// time. `out_kind`: 0 age valid, 1 newer epoch, 2 older epoch (stale), 3 no
/// network time.
extern "C" SEDSNET_EXPORT SedsResult seds_router_network_stamp_age_ms(SedsRouter* r, uint16_t time_epoch, uint64_t timestamp_ms,
                                                       uint8_t* out_kind, int64_t* out_age_ms) {
    using Kind = sedsnet::timesync::NetworkStampAge::Kind;
    if (r == nullptr || out_kind == nullptr || out_age_ms == nullptr) {
        return bad_arg();
    }
    const auto age = r->inner->network_stamp_age_ms(time_epoch, timestamp_ms);
    uint8_t kind = 3;
    int64_t value = 0;
    switch (age.kind) {
        case Kind::Age:
            kind = 0;
            value = age.age_ms;
            break;
        case Kind::NewerEpoch:
            kind = 1;
            value = static_cast<int64_t>(std::min<uint64_t>(age.since_ms, static_cast<uint64_t>(INT64_MAX)));
            break;
        case Kind::OlderEpoch:
            kind = 2;
            value = 0;
            break;
        case Kind::NoTime:
            kind = 3;
            value = 0;
            break;
    }
    *out_kind = kind;
    *out_age_ms = value;
    return as_result(SEDS_OK_CODE);
}

/// Command-validity window check: `*out_fresh` is 1 when the stamp is at
/// most `max_age_ms` old and at most `max_ahead_ms` in the future.
extern "C" SEDSNET_EXPORT SedsResult seds_router_network_stamp_fresh(SedsRouter* r, uint16_t time_epoch, uint64_t timestamp_ms,
                                                      uint64_t max_age_ms, uint64_t max_ahead_ms, bool* out_fresh) {
    if (r == nullptr || out_fresh == nullptr) {
        return bad_arg();
    }
    *out_fresh = r->inner->network_stamp_is_fresh(time_epoch, timestamp_ms, max_age_ms, max_ahead_ms);
    return as_result(SEDS_OK_CODE);
}

/// Raises this node's network time-base epoch to at least `min_epoch`
/// without changing its clock. `out_epoch` (may be NULL) receives the epoch
/// after the call.
extern "C" SEDSNET_EXPORT SedsResult seds_router_raise_time_epoch(SedsRouter* r, uint16_t min_epoch, uint16_t* out_epoch) {
    if (r == nullptr) {
        return bad_arg();
    }
    const uint16_t epoch = r->inner->raise_network_time_epoch(min_epoch);
    if (out_epoch != nullptr) {
        *out_epoch = epoch;
    }
    return as_result(SEDS_OK_CODE);
}

/// Reports that the transport finished sending `bytes` at `sent_us` on the
/// router's clock (microseconds).
extern "C" SEDSNET_EXPORT SedsResult seds_router_note_frame_sent(SedsRouter* r, uint32_t side_id, const uint8_t* bytes, size_t len,
                                                  uint64_t sent_us) {
    if (r == nullptr || (len > 0 && bytes == nullptr)) {
        return bad_arg();
    }
    r->inner->note_frame_sent(static_cast<RouterSideId>(side_id), byte_span(bytes, len),
                              sedsnet::router::sat_mul_u64(sent_us, 1'000));
    return as_result(SEDS_OK_CODE);
}

/// `seds_router_receive_packed_from_side` with the receive instant captured
/// by the transport (router clock, microseconds).
extern "C" SEDSNET_EXPORT SedsResult seds_router_receive_packed_from_side_at(SedsRouter* r, uint32_t side_id, const uint8_t* bytes,
                                                              size_t len, uint64_t rx_us) {
    if (r == nullptr || (len > 0 && bytes == nullptr)) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->rx_packed_from_side_at(
        byte_span(bytes, len), static_cast<RouterSideId>(side_id), sedsnet::router::sat_mul_u64(rx_us, 1'000))));
}

/// Describes a side's path for time sync.
extern "C" SEDSNET_EXPORT SedsResult seds_router_set_side_timesync_path(SedsRouter* r, uint32_t side_id, uint32_t byte_ns,
                                                         int32_t fixed_asymmetry_ns) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->set_side_timesync_path(static_cast<RouterSideId>(side_id), byte_ns, fixed_asymmetry_ns);
    return as_result(SEDS_OK_CODE);
}

/// Describes a side's physical minimum one-way delay between the stamps.
extern "C" SEDSNET_EXPORT SedsResult seds_router_set_side_timesync_min_delay(SedsRouter* r, uint32_t side_id,
                                                              uint32_t min_one_way_ns) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->set_side_timesync_min_delay(static_cast<RouterSideId>(side_id), min_one_way_ns);
    return as_result(SEDS_OK_CODE);
}

/// Describes how far each end's time sync stamp on a side may be off, ns.
extern "C" SEDSNET_EXPORT SedsResult seds_router_set_side_timesync_stamp_uncertainty(SedsRouter* r, uint32_t side_id,
                                                                      uint32_t stamp_ns) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->set_side_timesync_stamp_uncertainty(static_cast<RouterSideId>(side_id), stamp_ns);
    return as_result(SEDS_OK_CODE);
}

/// Reports this node's absolute-time reference to its time source.
/// `valid == false` stops reporting.
extern "C" SEDSNET_EXPORT SedsResult seds_router_set_utc_reference_offset(SedsRouter* r, bool valid, int64_t offset_us,
                                                           uint32_t error_us) {
    if (r == nullptr) {
        return bad_arg();
    }
    std::optional<std::pair<int64_t, uint64_t>> report;
    if (valid) {
        // `offset_us.saturating_mul(1_000)`.
        int64_t offset_ns;
        if (offset_us > INT64_MAX / 1'000) {
            offset_ns = INT64_MAX;
        } else if (offset_us < INT64_MIN / 1'000) {
            offset_ns = INT64_MIN;
        } else {
            offset_ns = offset_us * 1'000;
        }
        report = std::make_pair(offset_ns, sedsnet::router::sat_mul_u64(static_cast<uint64_t>(error_us), 1'000));
    }
    r->inner->set_utc_reference_offset(report);
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_time(SedsRouter* r, bool has_year, int32_t year, bool has_month,
                                                         uint8_t month, bool has_day, uint8_t day, bool has_hour,
                                                         uint8_t hour, bool has_minute, uint8_t minute,
                                                         bool has_second, uint8_t second, bool has_nanosecond,
                                                         uint32_t nanosecond) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    if (has_year) t.year = year;
    if (has_month) t.month = month;
    if (has_day) t.day = day;
    if (has_hour) t.hour = hour;
    if (has_minute) t.minute = minute;
    if (has_second) t.second = second;
    if (has_nanosecond) t.nanosecond = nanosecond;
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_date(SedsRouter* r, int32_t year, uint8_t month, uint8_t day) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_time_hm(SedsRouter* r, uint8_t hour, uint8_t minute) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_time_hms(SedsRouter* r, uint8_t hour, uint8_t minute,
                                                             uint8_t second) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_time_hms_millis(SedsRouter* r, uint8_t hour, uint8_t minute,
                                                                    uint8_t second, uint16_t millisecond) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    t.nanosecond = millis_to_nanos(millisecond);
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_time_hms_nanos(SedsRouter* r, uint8_t hour, uint8_t minute,
                                                                   uint8_t second, uint32_t nanosecond) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    t.nanosecond = nanosecond;
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_datetime(SedsRouter* r, int32_t year, uint8_t month, uint8_t day,
                                                             uint8_t hour, uint8_t minute, uint8_t second) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_datetime_millis(SedsRouter* r, int32_t year, uint8_t month,
                                                                    uint8_t day, uint8_t hour, uint8_t minute,
                                                                    uint8_t second, uint16_t millisecond) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    t.nanosecond = millis_to_nanos(millisecond);
    return set_local(r, t);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_local_network_datetime_nanos(SedsRouter* r, int32_t year, uint8_t month,
                                                                   uint8_t day, uint8_t hour, uint8_t minute,
                                                                   uint8_t second, uint32_t nanosecond) {
    if (r == nullptr) {
        return bad_arg();
    }
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    t.nanosecond = nanosecond;
    return set_local(r, t);
}

#endif  // SEDSNET_FEATURE_TIMESYNC
