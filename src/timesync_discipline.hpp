// Port of upstream `src/timesync_discipline.rs` (sedsnet 11.0.0), gated on
// the `timesync` feature as upstream (`#[cfg(feature = "timesync")]` on the
// module in lib.rs).
//
// Clock discipline for two-way time sync exchanges.
//
// A follower measures `phi = network - monotonic` once per exchange, at the
// exchange midpoint. This module:
// - keeps the DISCIPLINE_SAMPLES samples that say most about the clock now
//   (NTP's clock filter): one whose path delay is well above the window's
//   best is rejected, and a full window replaces its worst (aged) sample, so
//   queueing or turn waits on a busy link cost sample rate, not accuracy;
// - fits phase and oscillator frequency by weighted least squares, weights
//   1/sigma^2 where sigma is each sample's worst-case path error;
// - reports an error bound built from those worst cases (never a statistic
//   of the fit), widened by the disagreement of the best samples, and a
//   locked/holdover state. See upstream for the full rationale.
//
// Pure 64-bit integer arithmetic over monotonic nanoseconds. Plain `+ - *`
// on signed values in upstream wrap in release builds; this port uses
// explicit two's-complement wrapping helpers there so behaviour matches
// without undefined behaviour.
#pragma once

#if SEDSNET_FEATURE_TIMESYNC

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace sedsnet::timesync_discipline {

/// Accepted samples kept per follower.
inline constexpr std::size_t DISCIPLINE_SAMPLES = 8;
/// Error bound at or below which a follower reports itself locked.
inline constexpr std::uint64_t TIMESYNC_LOCK_THRESHOLD_NS = 20'000'000;
/// Error bound above which a locked follower drops back to unlocked.
inline constexpr std::uint64_t TIMESYNC_UNLOCK_THRESHOLD_NS = 40'000'000;
/// Half round trip above which a sample says nothing useful and is dropped.
inline constexpr std::uint64_t TIMESYNC_MAX_HALF_DELAY_NS = 2'000'000'000;
/// Frequency wander assumed between samples, parts per billion.
inline constexpr std::uint64_t TIMESYNC_DRIFT_ALLOWANCE_PPB = 50'000;
/// Largest frequency correction accepted: 3% covers a 1% HSI with margin.
inline constexpr std::int64_t TIMESYNC_MAX_RATE_PPB = 30'000'000;
/// How far below the physical minimum a round trip may measure (beyond both
/// ends' stamping uncertainty) before it proves a stamp wrong.
inline constexpr std::uint64_t TIMESYNC_MIN_DELAY_TOLERANCE_NS = 1'000'000;

// Module-private constants upstream; visible here for the unit tests.
/// Minimum span of the window before the frequency is estimated.
inline constexpr std::uint64_t MIN_FREQ_SPAN_NS = 3'000'000'000;
/// Oldest sample the window keeps (oscillator temperature wander).
inline constexpr std::uint64_t MAX_WINDOW_SPAN_NS = 600'000'000'000;
/// Consecutive rejected samples after which the filter accepts a sample anyway.
inline constexpr std::uint8_t MAX_REJECT_RUN = 4;
/// Samples needed before a follower may report itself locked.
inline constexpr std::uint8_t MIN_LOCK_SAMPLES = 3;
/// Longest round trip considered (bounds the arithmetic).
inline constexpr std::uint64_t MAX_ROUND_TRIP_NS = 60'000'000'000;

/// `x / d` for `0 < d < 2^21`, exact, in 11-bit digits so every step is a
/// 32-bit division.
std::uint64_t div_u64_small(std::uint64_t x, std::uint32_t d);

/// `x / 1_000_000` (exact).
std::uint64_t div_u64_1e6(std::uint64_t x);

/// `x / 1_000_000_000` (exact).
std::uint64_t div_u64_1e9(std::uint64_t x);

/// `a * b / c` for `c` = 1e6 or 1e9 with exactly `mul_div`'s result.
/// (`pub(crate)` upstream.)
std::int64_t mul_div_pow10(std::int64_t a, std::int64_t b, std::int64_t c);

/// `a * b / c` in 64-bit arithmetic, splitting `a` by `c` when the product
/// would overflow, saturating. Returns 0 for `c == 0`.
std::int64_t mul_div(std::int64_t a, std::int64_t b, std::int64_t c);

/// One two-way exchange reduced to its midpoint.
struct DisciplineSample {
    /// Local monotonic time of the exchange midpoint, ns.
    std::uint64_t mono_ns = 0;
    /// Network time minus local monotonic time at the midpoint, ns.
    std::int64_t phi_ns = 0;
    /// Half the round-trip path delay (turnaround excluded), ns.
    std::uint32_t half_delay_ns = 0;
    /// The source's own error bound when it answered, ns.
    std::uint32_t source_error_ns = 0;
    /// Half the physical minimum round trip of this exchange (0 when
    /// unknown), ns.
    std::uint32_t min_half_delay_ns = 0;
    /// Most either end's stamp of this exchange may be off, ns.
    std::uint32_t stamp_error_ns = 0;
    /// The source was not synced when it answered.
    bool source_unsynced = false;

    bool operator==(const DisciplineSample&) const = default;
};

/// Builds a sample from the four exchange stamps.
///
/// `t1`/`t4` are the requester's monotonic transmit/receive instants (ns),
/// `t2`/`t3` the responder's network receive/transmit instants (Unix ns).
/// Returns nullopt for an impossible exchange or one whose half delay
/// exceeds TIMESYNC_MAX_HALF_DELAY_NS.
std::optional<DisciplineSample> exchange_sample(std::uint64_t t1_mono_ns,
                                                std::int64_t t2_net_ns,
                                                std::int64_t t3_net_ns,
                                                std::uint64_t t4_mono_ns,
                                                std::uint64_t source_error_ns,
                                                std::int64_t asymmetry_ns,
                                                std::int64_t local_rate_ppb);

/// Lock state published with the sync quality.
enum class SyncState : std::uint8_t {
    /// No usable exchange yet.
    Unsynced,
    /// Exchanges are arriving but the error bound is above the lock threshold.
    Acquiring,
    /// Error bound at or below the lock threshold with a live source.
    Locked,
    /// Locked earlier, source silent, free-running on the learned frequency.
    Holdover,
};

/// Numeric code for C and health words (upstream `SyncState::code`).
std::uint8_t sync_state_code(SyncState state);

/// Timestamps produced in this state may be marked as synced
/// (upstream `SyncState::is_synced`).
bool sync_state_is_synced(SyncState state);

/// Steering decision for the local network clock.
struct DisciplineTarget {
    /// Network time the clock should read at `mono_ns`, Unix ns.
    std::int64_t net_ns = 0;
    /// Monotonic instant of the target.
    std::uint64_t mono_ns = 0;
    /// Frequency correction to apply to the local oscillator, ppb.
    std::int64_t rate_ppb = 0;

    bool operator==(const DisciplineTarget&) const = default;
};

/// Follower-side filter, frequency estimate and quality tracking.
class ClockDiscipline {
public:
    ClockDiscipline() = default;

    /// Forgets all samples (new source, configuration change).
    void reset();

    /// Restarts sample collection after a source change but keeps the learned
    /// frequency and stamp evidence.
    void restart_keep_frequency();

    /// Records an exchange (not offered) whose round trip measured
    /// `deficit_ns` below the path's physical minimum at `mono_ns`.
    void note_stamp_deficit(std::uint64_t deficit_ns, std::uint64_t mono_ns);

    /// Number of samples currently held.
    std::size_t len() const { return len_; }

    /// `true` before the first accepted sample.
    bool is_empty() const { return len_ == 0; }

    /// Current frequency correction, ppb.
    std::int64_t rate_ppb() const { return rate_ppb_; }

    /// Monotonic instant of the newest accepted sample.
    std::optional<std::uint64_t> newest_mono_ns() const;

    /// Offers a sample. Returns `true` when it was accepted into the filter.
    bool offer(const DisciplineSample& sample);

    /// Network time the clock should read at `now_mono_ns`.
    std::optional<DisciplineTarget> target(std::uint64_t now_mono_ns) const;

    /// Error bound of the target at `now_mono_ns`, excluding any correction
    /// the clock still has to slew.
    std::optional<std::uint64_t> error_bound_ns(std::uint64_t now_mono_ns) const;

    /// State and error bound at `now_mono_ns`, committing the lock
    /// hysteresis.
    std::pair<SyncState, std::uint64_t> quality(std::uint64_t now_mono_ns,
                                                bool source_live,
                                                std::uint64_t pending_ns);

    /// Commits the lock hysteresis for a state `peek_quality` returned.
    /// (`pub(crate)` upstream.)
    void commit_quality_state(SyncState state);

    /// `quality` without updating the lock hysteresis.
    std::pair<SyncState, std::uint64_t> peek_quality(std::uint64_t now_mono_ns,
                                                     bool source_live,
                                                     std::uint64_t pending_ns) const;

    bool operator==(const ClockDiscipline&) const = default;

private:
    std::uint64_t stamp_error_ns() const;
    std::uint32_t min_half_delay() const;
    static std::uint64_t sigma_us(const DisciplineSample& s, std::uint32_t min_half);
    static std::uint64_t path_sigma_us(const DisciplineSample& s, std::uint32_t min_half);
    void fit();

    DisciplineSample ring_[DISCIPLINE_SAMPLES] = {};
    std::uint8_t len_ = 0;
    std::uint8_t head_ = 0;
    std::uint8_t reject_run_ = 0;
    std::uint8_t accepted_ = 0;
    bool was_locked_ = false;
    std::int64_t rate_ppb_ = 0;
    // Unknown oscillator: assume the 1% HSI worst case until measured.
    std::uint64_t freq_uncertainty_ppb_ = 10'000'000;
    std::uint64_t fit_mono_ns_ = 0;
    std::int64_t fit_phi_ns_ = 0;
    std::uint64_t fit_error_ns_ = UINT64_MAX;
    std::uint64_t stamp_deficit_ns_ = 0;
    std::uint64_t stamp_deficit_mono_ns_ = 0;
};

/// Encodes an error bound into 7 bits, rounding up.
std::uint8_t encode_error_code(std::uint64_t bound_ns);

/// Decodes `encode_error_code` to an upper bound in nanoseconds
/// (UINT64_MAX for 127).
std::uint64_t decode_error_code(std::uint8_t code);

}  // namespace sedsnet::timesync_discipline

#endif  // SEDSNET_FEATURE_TIMESYNC
