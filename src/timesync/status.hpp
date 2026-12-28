// Port of src/timesync/status.rs: time sync status, step reasons, stamp ages
// and health byte decoding. Included by timesync.hpp.
#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <utility>

#include "timesync_discipline.hpp"

namespace sedsnet::timesync {

/// Why a node's network time was stepped or its epoch changed (`#[repr(u8)]`).
enum class TimeSyncStepReason : uint8_t {
    /// A local time source (operator, host or GPS time) disagreed with the
    /// leading node's clock by more than the step threshold.
    LocalSource = 1,
    /// `Router::step_local_network_time_ns`.
    Explicit = 2,
    /// Unanchored (uptime) time was replaced by UTC.
    UtcAnchor = 3,
    /// The elected source moved to a newer epoch; this node followed it.
    SourceEpoch = 4,
    /// Following in the same epoch, the error exceeded the step threshold:
    /// re-anchored forward (or either way before the node first locked in the
    /// epoch, while its stamps are still marked unsynced).
    Resync = 5,
    /// Following in the same epoch, the clock was ahead of its source by more
    /// than the step threshold: a newer epoch was announced to the source
    /// (no time change yet; the source adopts it and this node steps back).
    Diverged = 6,
    /// The epoch number advanced without a time change: a follower carried a
    /// newer epoch, which this leading node adopted.
    Renamed = 7,
    /// A leading node whose steps are inhibited heard a follower in a newer
    /// epoch on another time base: it joined the network's time base instead
    /// of making the network step to its own.
    Joined = 8,
    /// `Router::raise_network_time_epoch` advanced the epoch (a persisted
    /// epoch restored at boot); no time change.
    Raised = 9,
};

/// `TimeSyncStepReason::code`: numeric code for C and Python.
inline uint8_t step_reason_code(TimeSyncStepReason reason) { return static_cast<uint8_t>(reason); }
/// `TimeSyncStepReason::name`: short lowercase name.
const char* step_reason_name(TimeSyncStepReason reason);

/// The most recent step or epoch change of a node's network time.
struct TimeSyncLastStep {
    /// New reading minus old reading at the step, ns (0 for a rename).
    int64_t delta_ns = 0;
    /// Why it happened.
    TimeSyncStepReason reason = TimeSyncStepReason::LocalSource;
    /// Epoch before.
    uint16_t from_epoch = 0;
    /// Epoch after (equal to `from_epoch` for a forward re-anchor that kept it).
    uint16_t to_epoch = 0;
    /// Age of the event, ms.
    uint64_t age_ms = 0;

    bool operator==(const TimeSyncLastStep&) const = default;
};

/// Per-node time sync quality.
struct TimeSyncStatus {
    /// Lock state.
    timesync_discipline::SyncState state = timesync_discipline::SyncState::Unsynced;
    /// Hops from the reference: 0 for the reference itself.
    uint8_t stratum = 0;
    /// Estimated error bound of network time, ns (`u64::MAX` when unknown).
    uint64_t error_bound_ns = 0;
    /// Correction still being slewed out, ns (positive: clock is behind).
    int64_t offset_ns = 0;
    /// Learned oscillator frequency correction, ppb.
    int64_t rate_ppb = 0;
    /// Age of the newest accepted exchange sample, ms (`u64::MAX` when none).
    uint64_t last_sample_age_ms = 0;
    /// The node is the reference others follow.
    bool is_reference = false;
    /// Network time-base epoch of this node's clock (see `Packet::time_epoch`).
    /// Advances on every step.
    uint16_t epoch = 0;
    /// Newest epoch seen on any received packet. Above `epoch`, this node's
    /// time base is behind the network's and it is re-anchoring.
    uint16_t newest_seen_epoch = 0;
    /// The elected source is in an older epoch than this node: this node keeps
    /// its clock until the source adopts a newer epoch.
    bool holding = false;
    /// Steps (and epoch changes) since start.
    uint32_t steps = 0;
    /// The most recent step or epoch change, if any.
    std::optional<TimeSyncLastStep> last_step;
    /// A local time source may step this node's clock (see
    /// `Router::set_timesync_steps_allowed`).
    bool steps_allowed = false;

    /// One-byte health summary for spare BOARD_HEALTH bits.
    ///
    /// Bit 7: synced (locked or holdover). Bits 0..7: 0 = not reported (a
    /// board without this firmware leaves the bits zero), 1..=126 = error
    /// bound code + 1 (see `timesync_discipline::encode_error_code`, codes
    /// above 125 saturate), 127 = bound unknown.
    uint8_t health_byte() const;

    bool operator==(const TimeSyncStatus&) const = default;
};

/// How a `(time_epoch, timestamp)` stamp relates to this node's network time
/// (upstream enum `NetworkStampAge`).
struct NetworkStampAge {
    enum class Kind : uint8_t {
        /// Current network time minus the stamp, translated into the current
        /// time base, ms (negative: the stamp is in the future).
        Age,
        /// The stamp is from a newer epoch than this node's clock; `since_ms`
        /// is how long ago this node first heard of an epoch newer than its own.
        NewerEpoch,
        /// The stamp is from an older epoch this node cannot translate.
        OlderEpoch,
        /// This node has no network time.
        NoTime,
    };

    Kind kind = Kind::NoTime;
    /// `Age(age)`.
    int64_t age_ms = 0;
    /// `NewerEpoch { since_ms }`.
    uint64_t since_ms = 0;

    static NetworkStampAge Age(int64_t age) {
        NetworkStampAge out;
        out.kind = Kind::Age;
        out.age_ms = age;
        return out;
    }
    static NetworkStampAge NewerEpoch(uint64_t since_ms) {
        NetworkStampAge out;
        out.kind = Kind::NewerEpoch;
        out.since_ms = since_ms;
        return out;
    }
    static NetworkStampAge OlderEpoch() {
        NetworkStampAge out;
        out.kind = Kind::OlderEpoch;
        return out;
    }
    static NetworkStampAge NoTime() { return NetworkStampAge{}; }

    /// Freshness verdict for a validity window: the stamp is at most
    /// `max_age_ms` old and at most `max_ahead_ms` in the future. A stamp
    /// from a newer epoch than this node's clock passes while this node has
    /// known of that epoch for at most `max_age_ms`; an untranslatable older
    /// epoch, and no network time, never pass.
    bool is_fresh(uint64_t max_age_ms, uint64_t max_ahead_ms) const;

    friend bool operator==(const NetworkStampAge& a, const NetworkStampAge& b) {
        if (a.kind != b.kind) return false;
        if (a.kind == Kind::Age) return a.age_ms == b.age_ms;
        if (a.kind == Kind::NewerEpoch) return a.since_ms == b.since_ms;
        return true;
    }
};

/// Orders two `(time_epoch, timestamp_ms)` stamps of one network: epoch
/// first, then timestamp.
inline std::strong_ordering compare_network_stamps(std::pair<uint16_t, uint64_t> a,
                                                   std::pair<uint16_t, uint64_t> b) {
    return a <=> b;
}

/// Decodes [`TimeSyncStatus::health_byte`]: `None` when not reported, else
/// (synced, error bound ns or `u64::MAX` when unknown).
std::optional<std::pair<bool, uint64_t>> decode_health_byte(uint8_t byte);

}  // namespace sedsnet::timesync
