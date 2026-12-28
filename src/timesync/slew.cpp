// Port of src/timesync/slew.rs.
#if SEDSNET_FEATURE_TIMESYNC

#include <algorithm>
#include <limits>

#include "timesync.hpp"
#include "timesync_discipline.hpp"

namespace sedsnet::timesync {

namespace {

int64_t sat_add(int64_t a, int64_t b) {
    int64_t out;
    if (__builtin_add_overflow(a, b, &out)) return b > 0 ? INT64_MAX : INT64_MIN;
    return out;
}
int64_t sat_sub(int64_t a, int64_t b) {
    int64_t out;
    if (__builtin_sub_overflow(a, b, &out)) return b < 0 ? INT64_MAX : INT64_MIN;
    return out;
}
int64_t wrap_sub(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
}

/// `clamp_unix_ns(i128::from(ms) * 1_000_000)`: clamped to [0, i64::MAX].
int64_t clamp_unix_ns_from_ms(uint64_t ms) {
    if (ms > static_cast<uint64_t>(INT64_MAX) / 1'000'000) return INT64_MAX;
    return static_cast<int64_t>(ms * 1'000'000);
}

/// `now.saturating_sub(anchor).min(i64::MAX as u64) as i64`.
int64_t elapsed_since(uint64_t now, uint64_t anchor) {
    uint64_t e = now > anchor ? now - anchor : 0;
    return static_cast<int64_t>(std::min<uint64_t>(e, static_cast<uint64_t>(INT64_MAX)));
}

}  // namespace

SlewedNetworkClock SlewedNetworkClock::make(uint32_t max_slew_ppm) {
    SlewedNetworkClock out;
    max_slew_ppm = std::min<uint32_t>(max_slew_ppm, 999'999);
    out.max_slew_ppm_ = max_slew_ppm;
    out.slew_ppm_ = max_slew_ppm;
    return out;
}

int64_t SlewedNetworkClock::applied_slew(int64_t elapsed_ns) const {
    const int64_t pending = pending_adjust_ns_;
    if (pending == 0) return 0;
    // Once the slew has run its course (the common case between
    // exchanges) the whole correction applies: floor(e*ppm/1e6) >= |p|
    // exactly when e*ppm >= |p|*1e6, so two multiplies replace the
    // software 64-bit division.
    int64_t budget = 0;
    int64_t needed = 0;
    const bool budget_ok = !__builtin_mul_overflow(elapsed_ns, static_cast<int64_t>(slew_ppm_), &budget);
    const bool needed_ok = pending != INT64_MIN &&
                           !__builtin_mul_overflow(pending < 0 ? -pending : pending, int64_t{1'000'000}, &needed);
    if (budget_ok && needed_ok && elapsed_ns >= 0 && budget >= needed) return pending;
    const int64_t max_adjust =
        timesync_discipline::mul_div_pow10(elapsed_ns, static_cast<int64_t>(slew_ppm_), 1'000'000);
    // `pending.clamp(-max_adjust, max_adjust)`.
    if (pending < -max_adjust) return -max_adjust;
    if (pending > max_adjust) return max_adjust;
    return pending;
}

std::optional<int64_t> SlewedNetworkClock::read_ns(uint64_t now_mono_ns) const {
    if (!initialized_) return std::nullopt;
    const int64_t elapsed = elapsed_since(now_mono_ns, anchor_mono_ns_);
    const int64_t rate =
        rate_ppb_ == 0 ? 0 : timesync_discipline::mul_div_pow10(elapsed, rate_ppb_, 1'000'000'000);
    return sat_add(sat_add(sat_add(anchor_unix_ns_, elapsed), rate), applied_slew(elapsed));
}

std::optional<i128> SlewedNetworkClock::read_unix_ns(uint64_t now_mono_ns) const {
    auto ns = read_ns(now_mono_ns);
    if (!ns) return std::nullopt;
    return i128_from_i64(*ns);
}

std::optional<uint64_t> SlewedNetworkClock::read_unix_ms(uint64_t now_mono_ns) const {
    auto unix_ns = read_ns(now_mono_ns);
    if (!unix_ns || *unix_ns < 0) return std::nullopt;
    return timesync_discipline::div_u64_1e6(static_cast<uint64_t>(*unix_ns));
}

bool SlewedNetworkClock::has_unix_time(uint64_t now_mono_ns) const {
    auto unix_ns = read_ns(now_mono_ns);
    return unix_ns && *unix_ns >= 0;
}

std::optional<int64_t> SlewedNetworkClock::read_unix_ns_at(uint64_t mono_ns) const {
    if (mono_ns >= anchor_mono_ns_) return read_ns(mono_ns);
    const int64_t before =
        static_cast<int64_t>(std::min<uint64_t>(anchor_mono_ns_ - mono_ns, static_cast<uint64_t>(INT64_MAX)));
    auto anchor = read_ns(anchor_mono_ns_);
    if (!anchor) return std::nullopt;
    return wrap_sub(wrap_sub(*anchor, before), timesync_discipline::mul_div(before, rate_ppb_, 1'000'000'000));
}

int64_t SlewedNetworkClock::pending_signed_ns(uint64_t now_mono_ns) const {
    if (!initialized_) return 0;
    const int64_t elapsed = elapsed_since(now_mono_ns, anchor_mono_ns_);
    return wrap_sub(pending_adjust_ns_, applied_slew(elapsed));
}

uint64_t SlewedNetworkClock::pending_ns(uint64_t now_mono_ns) const {
    const int64_t p = pending_signed_ns(now_mono_ns);
    return p < 0 ? static_cast<uint64_t>(0) - static_cast<uint64_t>(p) : static_cast<uint64_t>(p);
}

void SlewedNetworkClock::discipline_ns(uint64_t now_mono_ns, int64_t target_unix_ns, int64_t rate_ppb,
                                       bool allow_step) {
    auto current = read_ns(now_mono_ns);
    rate_ppb_ = rate_ppb;
    anchor_mono_ns_ = now_mono_ns;
    slew_ppm_ = max_slew_ppm_;
    if (current && !allow_step) {
        anchor_unix_ns_ = *current;
        pending_adjust_ns_ = sat_sub(target_unix_ns, *current);
    } else {
        anchor_unix_ns_ = target_unix_ns;
        pending_adjust_ns_ = 0;
    }
    initialized_ = true;
}

void SlewedNetworkClock::steer_unix_ns(uint64_t now_mono_ns, int64_t target_unix_ns) {
    steer_unix_ns_at_rate(now_mono_ns, target_unix_ns, max_slew_ppm_);
}

void SlewedNetworkClock::steer_unix_ns_at_rate(uint64_t now_mono_ns, int64_t target_unix_ns, uint32_t slew_ppm) {
    auto current = read_ns(now_mono_ns);
    anchor_mono_ns_ = now_mono_ns;
    const uint32_t hi = std::max<uint32_t>(max_slew_ppm_, 1);
    slew_ppm_ = std::min<uint32_t>(std::max<uint32_t>(slew_ppm, 1), hi);
    if (current) {
        anchor_unix_ns_ = *current;
        // The target is an absolute observation at `now`, not an
        // incremental correction: it replaces the residual error.
        pending_adjust_ns_ = sat_sub(target_unix_ns, *current);
    } else {
        anchor_unix_ns_ = target_unix_ns;
        pending_adjust_ns_ = 0;
        initialized_ = true;
    }
}

void SlewedNetworkClock::step_unix_ms(uint64_t now_mono_ns, uint64_t target_unix_ms) {
    anchor_mono_ns_ = now_mono_ns;
    anchor_unix_ns_ = clamp_unix_ns_from_ms(target_unix_ms);
    pending_adjust_ns_ = 0;
    initialized_ = true;
}

void SlewedNetworkClock::steer_unix_ms(uint64_t now_mono_ns, uint64_t target_unix_ms) {
    steer_unix_ns(now_mono_ns, clamp_unix_ns_from_ms(target_unix_ms));
}

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
