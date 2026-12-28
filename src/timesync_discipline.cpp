// Port of upstream `src/timesync_discipline.rs` (sedsnet 11.0.0). See
// timesync_discipline.hpp.

#include "timesync_discipline.hpp"

#if SEDSNET_FEATURE_TIMESYNC

#include <bit>
#include <cassert>
#include <cstdint>
#include <limits>

namespace sedsnet::timesync_discipline {

namespace {

constexpr std::int64_t I64_MAX = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t I64_MIN = std::numeric_limits<std::int64_t>::min();
constexpr std::uint64_t U64_MAX = std::numeric_limits<std::uint64_t>::max();

// Rust release-mode `+ - *` on i64 (two's-complement wrap), without UB.
constexpr std::int64_t wadd(std::int64_t a, std::int64_t b) {
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(a) + static_cast<std::uint64_t>(b));
}
constexpr std::int64_t wsub(std::int64_t a, std::int64_t b) {
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(a) - static_cast<std::uint64_t>(b));
}
constexpr std::int64_t wmul(std::int64_t a, std::int64_t b) {
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(a) * static_cast<std::uint64_t>(b));
}

bool checked_mul(std::int64_t a, std::int64_t b, std::int64_t* out) { return !__builtin_mul_overflow(a, b, out); }

std::int64_t sat_add(std::int64_t a, std::int64_t b) {
    std::int64_t r;
    if (__builtin_add_overflow(a, b, &r)) {
        return b < 0 ? I64_MIN : I64_MAX;
    }
    return r;
}

std::int64_t sat_mul(std::int64_t a, std::int64_t b) {
    std::int64_t r;
    if (__builtin_mul_overflow(a, b, &r)) {
        return ((a < 0) != (b < 0)) ? I64_MIN : I64_MAX;
    }
    return r;
}

constexpr std::int64_t sat_abs(std::int64_t a) { return a == I64_MIN ? I64_MAX : (a < 0 ? -a : a); }

// Rust `i64::abs` in release mode (wraps for MIN).
constexpr std::int64_t wabs(std::int64_t a) { return a < 0 ? wsub(0, a) : a; }

constexpr std::uint64_t unsigned_abs(std::int64_t a) {
    return a < 0 ? (std::uint64_t{0} - static_cast<std::uint64_t>(a)) : static_cast<std::uint64_t>(a);
}

constexpr std::uint64_t usat_add(std::uint64_t a, std::uint64_t b) {
    const std::uint64_t r = a + b;
    return r < a ? U64_MAX : r;
}

constexpr std::uint64_t usat_sub(std::uint64_t a, std::uint64_t b) { return a > b ? a - b : 0; }

std::uint64_t usat_mul(std::uint64_t a, std::uint64_t b) {
    std::uint64_t r;
    if (__builtin_mul_overflow(a, b, &r)) {
        return U64_MAX;
    }
    return r;
}

constexpr std::uint8_t u8_sat_add1(std::uint8_t a) { return a == 0xFF ? a : static_cast<std::uint8_t>(a + 1); }

template <class T>
constexpr T clamp(T v, T lo, T hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

template <class T>
constexpr T min_of(T a, T b) {
    return b < a ? b : a;
}

template <class T>
constexpr T max_of(T a, T b) {
    return a < b ? b : a;
}

// Rust `u64::div_ceil` (no overflow at u64::MAX).
constexpr std::uint64_t div_ceil(std::uint64_t a, std::uint64_t b) {
    const std::uint64_t q = a / b;
    return (a % b != 0) ? q + 1 : q;
}

/// `num * 1e6 / den` for `den > 0` without overflow.
std::int64_t ratio_e6(std::int64_t num, std::int64_t den) {
    while (unsigned_abs(num) > static_cast<std::uint64_t>(I64_MAX / 1'000'000) && den > 1) {
        num >>= 1;
        den >>= 1;
    }
    return sat_mul(num, 1'000'000) / max_of<std::int64_t>(den, 1);
}

}  // namespace

std::uint64_t div_u64_small(std::uint64_t x, std::uint32_t d) {
    assert(d > 0 && d < (1u << 21));
    const auto hi = static_cast<std::uint32_t>(x >> 32);
    const auto lo = static_cast<std::uint32_t>(x);
    const std::uint32_t digits[6] = {
        hi >> 23,
        (hi >> 12) & 0x7FF,
        (hi >> 1) & 0x7FF,
        ((hi & 1) << 10) | (lo >> 22),
        (lo >> 11) & 0x7FF,
        lo & 0x7FF,
    };
    std::uint64_t q = 0;
    std::uint32_t r = 0;
    for (std::uint32_t digit : digits) {
        const std::uint32_t cur = (r << 11) | digit;
        q = (q << 11) | static_cast<std::uint64_t>(cur / d);
        r = cur % d;
    }
    return q;
}

std::uint64_t div_u64_1e6(std::uint64_t x) { return div_u64_small(x >> 6, 15'625); }

std::uint64_t div_u64_1e9(std::uint64_t x) { return div_u64_small(x >> 9, 1'953'125); }

std::int64_t mul_div_pow10(std::int64_t a, std::int64_t b, std::int64_t c) {
    assert(c == 1'000'000 || c == 1'000'000'000);
    std::int64_t p;
    if (!checked_mul(a, b, &p)) {
        return mul_div(a, b, c);
    }
    const std::uint64_t m = unsigned_abs(p);
    const std::uint64_t q = c == 1'000'000 ? div_u64_1e6(m) : div_u64_1e9(m);
    // |p| <= 2^63 so q < 2^54 fits i64.
    return p < 0 ? -static_cast<std::int64_t>(q) : static_cast<std::int64_t>(q);
}

std::int64_t mul_div(std::int64_t a, std::int64_t b, std::int64_t c) {
    if (c == 0) {
        return 0;
    }
    std::int64_t p;
    if (checked_mul(a, b, &p)) {
        return p / c;
    }
    return sat_add(sat_mul(a / c, b), sat_mul(a % c, b) / c);
}

std::optional<DisciplineSample> exchange_sample(std::uint64_t t1_mono_ns,
                                                std::int64_t t2_net_ns,
                                                std::int64_t t3_net_ns,
                                                std::uint64_t t4_mono_ns,
                                                std::uint64_t source_error_ns,
                                                std::int64_t asymmetry_ns,
                                                std::int64_t local_rate_ppb) {
    if (t4_mono_ns < t1_mono_ns || t3_net_ns < t2_net_ns) {
        return std::nullopt;
    }
    const std::uint64_t round_trip_mono_u = t4_mono_ns - t1_mono_ns;
    if (round_trip_mono_u > MAX_ROUND_TRIP_NS) {
        return std::nullopt;
    }
    const auto round_trip_mono = static_cast<std::int64_t>(round_trip_mono_u);
    const std::int64_t round_trip =
        wadd(round_trip_mono, mul_div(round_trip_mono, local_rate_ppb, 1'000'000'000));
    const std::int64_t turnaround = wsub(t3_net_ns, t2_net_ns);
    const std::int64_t delay = wsub(round_trip, turnaround);
    if (delay < 0) {
        // The responder took longer than the whole round trip by our clock:
        // either its stamps are wrong or the rates differ grossly.
        return std::nullopt;
    }
    const auto half = static_cast<std::uint64_t>(delay / 2);
    if (half > TIMESYNC_MAX_HALF_DELAY_NS) {
        return std::nullopt;
    }
    const std::uint64_t mono_mid = t1_mono_ns + static_cast<std::uint64_t>(round_trip_mono / 2);
    // Midpoint of the responder's stamps, corrected for a known path asymmetry.
    const std::int64_t net_mid = wadd(wadd(t2_net_ns, turnaround / 2), asymmetry_ns);
    DisciplineSample s;
    s.mono_ns = mono_mid;
    s.phi_ns = wsub(net_mid, static_cast<std::int64_t>(mono_mid));
    s.half_delay_ns = static_cast<std::uint32_t>(half);
    s.source_error_ns =
        static_cast<std::uint32_t>(min_of<std::uint64_t>(source_error_ns, std::numeric_limits<std::uint32_t>::max()));
    s.min_half_delay_ns = 0;
    s.stamp_error_ns = 0;
    s.source_unsynced = false;
    return s;
}

std::uint8_t sync_state_code(SyncState state) {
    switch (state) {
        case SyncState::Unsynced:
            return 0;
        case SyncState::Acquiring:
            return 1;
        case SyncState::Locked:
            return 2;
        case SyncState::Holdover:
            return 3;
    }
    return 0;
}

bool sync_state_is_synced(SyncState state) { return state == SyncState::Locked || state == SyncState::Holdover; }

void ClockDiscipline::reset() { *this = ClockDiscipline{}; }

void ClockDiscipline::restart_keep_frequency() {
    const ClockDiscipline keep = *this;
    *this = ClockDiscipline{};
    rate_ppb_ = keep.rate_ppb_;
    freq_uncertainty_ppb_ = keep.freq_uncertainty_ppb_;
    stamp_deficit_ns_ = keep.stamp_deficit_ns_;
    stamp_deficit_mono_ns_ = keep.stamp_deficit_mono_ns_;
}

void ClockDiscipline::note_stamp_deficit(std::uint64_t deficit_ns, std::uint64_t mono_ns) {
    if (usat_sub(mono_ns, stamp_deficit_mono_ns_) > MAX_WINDOW_SPAN_NS) {
        stamp_deficit_ns_ = 0;
    }
    stamp_deficit_ns_ = max_of(stamp_deficit_ns_, deficit_ns);
    stamp_deficit_mono_ns_ = mono_ns;
    if (!is_empty()) {
        fit();
    }
}

std::uint64_t ClockDiscipline::stamp_error_ns() const {
    std::uint64_t configured = 0;
    for (std::size_t i = 0; i < len_; ++i) {
        configured = max_of<std::uint64_t>(configured, ring_[i].stamp_error_ns);
    }
    const std::uint64_t newest = newest_mono_ns().value_or(0);
    if (stamp_deficit_ns_ != 0 && usat_sub(newest, stamp_deficit_mono_ns_) <= MAX_WINDOW_SPAN_NS) {
        return max_of(configured, stamp_deficit_ns_ + TIMESYNC_MIN_DELAY_TOLERANCE_NS);
    }
    return configured;
}

std::optional<std::uint64_t> ClockDiscipline::newest_mono_ns() const {
    if (len_ == 0) {
        return std::nullopt;
    }
    std::uint64_t m = ring_[0].mono_ns;
    for (std::size_t i = 1; i < len_; ++i) {
        m = max_of(m, ring_[i].mono_ns);
    }
    return m;
}

std::uint32_t ClockDiscipline::min_half_delay() const {
    if (len_ == 0) {
        return 0;
    }
    std::uint32_t m = ring_[0].half_delay_ns;
    for (std::size_t i = 1; i < len_; ++i) {
        m = min_of(m, ring_[i].half_delay_ns);
    }
    return m;
}

std::uint64_t ClockDiscipline::sigma_us(const DisciplineSample& s, std::uint32_t min_half) {
    return path_sigma_us(s, min_half) + static_cast<std::uint64_t>(s.source_error_ns) / 1'000;
}

std::uint64_t ClockDiscipline::path_sigma_us(const DisciplineSample& s, std::uint32_t /*min_half*/) {
    // Evidence only: how far the round trip exceeded the path's physical
    // minimum. With the minimum unknown the whole half round trip counts.
    const std::uint32_t excess = s.half_delay_ns > s.min_half_delay_ns ? s.half_delay_ns - s.min_half_delay_ns : 0;
    return static_cast<std::uint64_t>(excess) / 1'000 + 20;
}

bool ClockDiscipline::offer(const DisciplineSample& sample) {
    if (const auto newest = newest_mono_ns(); newest && sample.mono_ns <= *newest) {
        return false;
    }
    // With the path's physical minimum known a worse sample never displaces
    // a better one; only an undescribed path needs forced acceptance.
    const bool may_force = sample.min_half_delay_ns == 0 && reject_run_ >= MAX_REJECT_RUN;
    if (len_ >= MIN_LOCK_SAMPLES && !may_force) {
        // Popcorn filter: well above the window's best costs sample rate,
        // not accuracy or a window slot.
        const std::uint32_t min_half = min_of(min_half_delay(), sample.half_delay_ns);
        std::uint64_t best = 0;
        for (std::size_t i = 0; i < len_; ++i) {
            const std::uint64_t sg = sigma_us(ring_[i], min_half);
            best = i == 0 ? sg : min_of(best, sg);
        }
        if (sigma_us(sample, min_half) > usat_add(usat_mul(best, 2), 2'000)) {
            reject_run_ = u8_sat_add1(reject_run_);
            return false;
        }
    }
    std::size_t slot;
    if (static_cast<std::size_t>(len_) < DISCIPLINE_SAMPLES) {
        slot = len_;
    } else {
        const std::uint32_t min_half = min_of(min_half_delay(), sample.half_delay_ns);
        // The best samples stay; only a sample older than the window span
        // goes regardless.
        auto score = [&](const DisciplineSample& s) -> std::uint64_t {
            const std::uint64_t age_ns = sample.mono_ns - s.mono_ns;
            if (age_ns > MAX_WINDOW_SPAN_NS) {
                return U64_MAX;
            }
            // 1 us per second of age: equally good samples rotate.
            return usat_add(sigma_us(s, min_half), age_ns / 1'000'000'000);
        };
        // Iterator::max_by_key keeps the last maximum on ties.
        std::size_t worst = 0;
        std::uint64_t worst_score = 0;
        for (std::size_t i = 0; i < len_; ++i) {
            const std::uint64_t sc = score(ring_[i]);
            if (i == 0 || sc >= worst_score) {
                worst = i;
                worst_score = sc;
            }
        }
        if (sigma_us(sample, min_half) >= worst_score && !may_force) {
            reject_run_ = u8_sat_add1(reject_run_);
            return false;
        }
        slot = worst;
    }
    reject_run_ = 0;
    ring_[slot] = sample;
    len_ = min_of<std::uint8_t>(static_cast<std::uint8_t>(len_ + 1), static_cast<std::uint8_t>(DISCIPLINE_SAMPLES));
    head_ = static_cast<std::uint8_t>((static_cast<std::uint8_t>(slot) + 1) % DISCIPLINE_SAMPLES);
    accepted_ = u8_sat_add1(accepted_);
    fit();
    return true;
}

void ClockDiscipline::fit() {
    const std::optional<std::uint64_t> newest_opt = newest_mono_ns();
    if (!newest_opt) {
        return;
    }
    const std::uint64_t newest = *newest_opt;
    std::int64_t newest_phi = 0;
    for (std::size_t i = 0; i < len_; ++i) {
        if (ring_[i].mono_ns == newest) {
            newest_phi = ring_[i].phi_ns;
            break;
        }
    }
    const std::uint32_t min_half = min_half_delay();
    const std::size_t n = len_;
    const auto stamp_us = static_cast<std::int64_t>(min_of<std::uint64_t>(stamp_error_ns() / 1'000, 1ull << 31));
    // Weights 2^30/sigma^2 with sigma in [20 us, 2^20 us], x in ms within
    // 2^20, y in us within 2^31; products pass through `mul_div`.
    std::int64_t w[DISCIPLINE_SAMPLES] = {};
    std::int64_t sig[DISCIPLINE_SAMPLES] = {};  // us
    std::int64_t x[DISCIPLINE_SAMPLES] = {};    // ms before newest (<= 0)
    std::int64_t y[DISCIPLINE_SAMPLES] = {};    // us relative to newest phi
    std::int64_t sw = 0;
    std::int64_t swx = 0;
    std::int64_t swy = 0;
    std::uint64_t oldest = newest;
    for (std::size_t i = 0; i < n; ++i) {
        const DisciplineSample& s = ring_[i];
        sig[i] = static_cast<std::int64_t>(min_of<std::uint64_t>(path_sigma_us(s, min_half), 1ull << 20));
        w[i] = max_of<std::int64_t>((std::int64_t{1} << 30) / (sig[i] * sig[i]), 1);
        x[i] = -static_cast<std::int64_t>(min_of<std::uint64_t>((newest - s.mono_ns) / 1'000'000, 1ull << 20));
        y[i] = clamp<std::int64_t>(wsub(s.phi_ns, newest_phi) / 1'000, -(std::int64_t{1} << 31),
                                   std::int64_t{1} << 31);
        sw = wadd(sw, w[i]);
        swx = wadd(swx, wmul(w[i], x[i]));
        swy = wadd(swy, wmul(w[i], y[i]));
        oldest = min_of(oldest, s.mono_ns);
    }
    if (newest - oldest >= MIN_FREQ_SPAN_NS && n >= 2) {
        const std::int64_t xm = swx / sw;
        const std::int64_t ym = swy / sw;
        std::int64_t sxx = 0;
        std::int64_t sxy = 0;
        std::int64_t sxe = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const std::int64_t dx = wsub(x[i], xm);
            sxx = sat_add(sxx, mul_div(wmul(w[i], dx), dx, 1'024));
            sxy = sat_add(sxy, mul_div(wmul(w[i], dx), wsub(y[i], ym), 1'024));
            sxe = sat_add(sxe, mul_div(wmul(w[i], wabs(dx)), wadd(sig[i], stamp_us), 1'024));
        }
        if (sxx > 0) {
            // slope in us per ms = 1e-3 -> ppb = slope * 1e6
            rate_ppb_ = clamp(ratio_e6(sxy, sxx), -TIMESYNC_MAX_RATE_PPB, TIMESYNC_MAX_RATE_PPB);
            // Worst case over |error_i| <= sigma_i, capped at the estimate's
            // own size plus 1%.
            freq_uncertainty_ppb_ = static_cast<std::uint64_t>(
                clamp<std::int64_t>(ratio_e6(sxe, sxx), 0, sat_add(sat_abs(rate_ppb_), 10'000'000)));
        }
    }
    // Phase at the newest sample on the fitted (or kept) frequency, and its
    // worst-case error.
    std::int64_t sa = 0;
    std::int64_t se = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const DisciplineSample& s = ring_[i];
        const std::int64_t dx_ns = wsub(static_cast<std::int64_t>(s.mono_ns), static_cast<std::int64_t>(newest));
        const std::int64_t resid_us =
            wsub(wsub(s.phi_ns, newest_phi), mul_div(dx_ns, rate_ppb_, 1'000'000'000)) / 1'000;
        sa = sat_add(sa, sat_mul(w[i], clamp<std::int64_t>(resid_us, -(std::int64_t{1} << 31), std::int64_t{1} << 31)));
        const std::int64_t carry_us = mul_div(static_cast<std::int64_t>(unsigned_abs(dx_ns) / 1'000),
                                              static_cast<std::int64_t>(freq_uncertainty_ppb_), 1'000'000'000);
        se = sat_add(se, sat_mul(w[i], wadd(wadd(sig[i], stamp_us), min_of<std::int64_t>(carry_us, std::int64_t{1} << 31))));
    }
    fit_mono_ns_ = newest;
    fit_phi_ns_ = wadd(newest_phi, sat_mul(sa / sw, 1'000));
    // The best samples must agree with the fit within the bound: when they do
    // not, the spread is the evidence.
    std::int64_t best = 0;
    for (std::size_t i = 0; i < n; ++i) {
        best = i == 0 ? sig[i] : min_of(best, sig[i]);
    }
    std::int64_t spread = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (sig[i] <= wadd(wmul(best, 2), 1'000)) {
            const DisciplineSample& s = ring_[i];
            const std::int64_t dx_ns =
                wsub(static_cast<std::int64_t>(s.mono_ns), static_cast<std::int64_t>(newest));
            const std::int64_t fitted = wadd(fit_phi_ns_, mul_div(dx_ns, rate_ppb_, 1'000'000'000));
            spread = max_of(spread, sat_abs(wsub(s.phi_ns, fitted)));
        }
    }
    // The source's own error, the worst it reported over the window.
    std::uint64_t source = 0;
    for (std::size_t i = 0; i < n; ++i) {
        source = max_of<std::uint64_t>(source, ring_[i].source_error_ns);
    }
    fit_error_ns_ = usat_add(static_cast<std::uint64_t>(max_of(sat_mul(se / sw, 1'000), sat_mul(spread, 3))), source);
}

std::optional<DisciplineTarget> ClockDiscipline::target(std::uint64_t now_mono_ns) const {
    if (is_empty()) {
        return std::nullopt;
    }
    const std::int64_t elapsed = wsub(static_cast<std::int64_t>(now_mono_ns), static_cast<std::int64_t>(fit_mono_ns_));
    const std::int64_t phi = wadd(fit_phi_ns_, mul_div(elapsed, rate_ppb_, 1'000'000'000));
    DisciplineTarget t;
    t.net_ns = wadd(static_cast<std::int64_t>(now_mono_ns), phi);
    t.mono_ns = now_mono_ns;
    t.rate_ppb = rate_ppb_;
    return t;
}

std::optional<std::uint64_t> ClockDiscipline::error_bound_ns(std::uint64_t now_mono_ns) const {
    if (is_empty()) {
        return std::nullopt;
    }
    const std::uint64_t age = usat_sub(now_mono_ns, fit_mono_ns_) / 1'000;  // us
    // Following an unsynced source, the fitted rate is the source's, whose
    // own error is unknown: up to the rate itself plus 1% (HSI).
    // Iterator::max_by_key keeps the last maximum on ties.
    std::size_t newest_idx = 0;
    for (std::size_t i = 1; i < len_; ++i) {
        if (ring_[i].mono_ns >= ring_[newest_idx].mono_ns) {
            newest_idx = i;
        }
    }
    const bool source_unsynced = ring_[newest_idx].source_unsynced;
    const std::uint64_t source_rate_ppb = source_unsynced ? usat_add(unsigned_abs(rate_ppb_), 10'000'000) : 0;
    const std::uint64_t wander =
        usat_mul(age, freq_uncertainty_ppb_ + TIMESYNC_DRIFT_ALLOWANCE_PPB + source_rate_ppb) / 1'000'000;
    return usat_add(fit_error_ns_, wander);
}

std::pair<SyncState, std::uint64_t> ClockDiscipline::quality(std::uint64_t now_mono_ns,
                                                             bool source_live,
                                                             std::uint64_t pending_ns) {
    const auto result = peek_quality(now_mono_ns, source_live, pending_ns);
    commit_quality_state(result.first);
    return result;
}

void ClockDiscipline::commit_quality_state(SyncState state) {
    if (state != SyncState::Unsynced) {
        was_locked_ = sync_state_is_synced(state);
    }
}

std::pair<SyncState, std::uint64_t> ClockDiscipline::peek_quality(std::uint64_t now_mono_ns,
                                                                  bool source_live,
                                                                  std::uint64_t pending_ns) const {
    const std::optional<std::uint64_t> raw = error_bound_ns(now_mono_ns);
    if (!raw) {
        return {SyncState::Unsynced, U64_MAX};
    }
    const std::uint64_t bound = usat_add(*raw, pending_ns);
    const std::uint64_t threshold = was_locked_ ? TIMESYNC_UNLOCK_THRESHOLD_NS : TIMESYNC_LOCK_THRESHOLD_NS;
    const bool locked = accepted_ >= MIN_LOCK_SAMPLES && bound <= threshold;
    SyncState state;
    if (locked) {
        state = source_live ? SyncState::Locked : SyncState::Holdover;
    } else {
        state = SyncState::Acquiring;
    }
    return {state, bound};
}

std::uint8_t encode_error_code(std::uint64_t bound_ns) {
    const std::uint64_t us = div_ceil(bound_ns, 1'000);
    if (us < 16) {
        return static_cast<std::uint8_t>(us);
    }
    auto e = static_cast<std::uint32_t>(63 - std::countl_zero(us));  // us in [2^e, 2^(e+1)), e >= 4
    const std::uint64_t step = std::uint64_t{1} << (e - 2);
    std::uint64_t q = div_ceil(us, step);  // 4..=8
    if (q == 8) {
        q = 4;
        e += 1;
    }
    const std::uint64_t code = 16 + static_cast<std::uint64_t>(e - 4) * 4 + (q - 4);
    return static_cast<std::uint8_t>(min_of<std::uint64_t>(code, 127));
}

std::uint64_t decode_error_code(std::uint8_t code_in) {
    const std::uint64_t code = min_of<std::uint8_t>(code_in, 127);
    if (code == 127) {
        return U64_MAX;
    }
    if (code < 16) {
        return code * 1'000;
    }
    const std::uint64_t e = (code - 16) / 4 + 4;
    const std::uint64_t q = (code - 16) % 4 + 4;
    return (q << (e - 2)) * 1'000;
}

}  // namespace sedsnet::timesync_discipline

#endif  // SEDSNET_FEATURE_TIMESYNC
