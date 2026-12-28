// Port of src/timesync/slew.rs: slewed network clock that converges on
// sampled time without hard jumps. Included by timesync.hpp.
#pragma once

#include <cstdint>
#include <optional>

#include "i128_ops.hpp"

namespace sedsnet::timesync {

/// Monotonic-anchor clock that slews toward target Unix time instead of stepping immediately.
///
/// Internally 64-bit (Unix ns fits until 2262); one shared multiply-divide
/// helper does the scaling, which keeps 128-bit code off small targets.
class SlewedNetworkClock {
public:
    /// `Default`: 50 000 ppm cap, uninitialized.
    SlewedNetworkClock() = default;

    /// Creates a new slewed clock with the given slew-rate cap in parts per million.
    static SlewedNetworkClock make(uint32_t max_slew_ppm);

    /// Returns `true` once the clock has received an initial anchor time.
    bool is_initialized() const { return initialized_; }

    /// Reads the current estimated Unix time in nanoseconds from a monotonic timestamp.
    std::optional<i128> read_unix_ns(uint64_t now_mono_ns) const;
    /// Reads the current estimated Unix time in milliseconds from a monotonic timestamp.
    std::optional<uint64_t> read_unix_ms(uint64_t now_mono_ns) const;
    /// `read_unix_ms(now_mono_ns).is_some()` without the millisecond division.
    /// (`pub(crate)` upstream.)
    bool has_unix_time(uint64_t now_mono_ns) const;
    /// Reads the clock at a monotonic instant that may precede the current
    /// anchor (a stamp taken before the last steering update), Unix ns.
    std::optional<int64_t> read_unix_ns_at(uint64_t mono_ns) const;
    /// Correction still to be slewed out at `now_mono_ns`, ns (signed:
    /// positive when the clock reads behind its target).
    int64_t pending_signed_ns(uint64_t now_mono_ns) const;
    /// Correction still to be slewed out at `now_mono_ns`, ns (absolute).
    uint64_t pending_ns(uint64_t now_mono_ns) const;
    /// Learned frequency correction, ppb.
    int64_t rate_ppb() const { return rate_ppb_; }

    /// Disciplines the clock toward a two-way-exchange target: sets the
    /// learned frequency and slews the remaining phase error. `allow_step`
    /// re-anchors directly (only before the follower first locks).
    /// (`pub(crate)` upstream.)
    void discipline_ns(uint64_t now_mono_ns, int64_t target_unix_ns, int64_t rate_ppb, bool allow_step);
    /// Steers toward an absolute reading with nanosecond resolution.
    void steer_unix_ns(uint64_t now_mono_ns, int64_t target_unix_ns);
    /// Steers toward an absolute reading, slewing the difference at no more
    /// than `slew_ppm` (capped by the clock's own maximum).
    void steer_unix_ns_at_rate(uint64_t now_mono_ns, int64_t target_unix_ns, uint32_t slew_ppm);
    /// Re-anchors the clock at a target reading in either direction. Callers use
    /// this only when replacing unanchored time with time traceable to UTC.
    /// (`pub(crate)` upstream.)
    void step_unix_ms(uint64_t now_mono_ns, uint64_t target_unix_ms);
    /// Steers the clock toward a target Unix millisecond reading at the configured slew rate.
    void steer_unix_ms(uint64_t now_mono_ns, uint64_t target_unix_ms);

    /// `pub(super)` fields, read by the time sync tests.
    int64_t anchor_unix_ns() const { return anchor_unix_ns_; }
    int64_t pending_adjust_ns() const { return pending_adjust_ns_; }

    bool operator==(const SlewedNetworkClock&) const = default;

private:
    /// Slew applied after `elapsed_ns` since the anchor, ns.
    int64_t applied_slew(int64_t elapsed_ns) const;
    std::optional<int64_t> read_ns(uint64_t now_mono_ns) const;

    uint64_t anchor_mono_ns_ = 0;
    int64_t anchor_unix_ns_ = 0;
    int64_t pending_adjust_ns_ = 0;
    uint32_t max_slew_ppm_ = 50'000;
    /// Rate of the pending correction (`max_slew_ppm` unless a slower
    /// reference slew was requested), ppm.
    uint32_t slew_ppm_ = 50'000;
    bool initialized_ = false;
    /// Learned frequency correction of the local oscillator, ppb.
    int64_t rate_ppb_ = 0;
};

}  // namespace sedsnet::timesync
