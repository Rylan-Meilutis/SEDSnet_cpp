// Port of src/timesync.rs (sedsnet 11.0.0): time synchronization
// primitives, packet helpers and network-clock utilities. Gated on the
// `timesync` feature like upstream (`#[cfg(feature = "timesync")] pub mod
// timesync` in lib.rs).
//
// This module:
// - Defines the public time sync configuration and role-selection types.
// - Encodes and decodes time sync announce/request/response packets.
// - Tracks remote time sources and elects the current synchronization leader.
// - Maintains partial or complete network time assembled from one or more sources.
// - Provides a slewed clock that converges toward sampled network time without hard jumps.
//
// The submodules (clock, network_time, protocol, slew, status, tracker) have
// their own headers under timesync/; this header includes them all, as
// upstream re-exports them with `pub use self::<module>::*`.
#pragma once

#if SEDSNET_FEATURE_TIMESYNC

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace sedsnet::timesync {

/// Number of `u64` words carried by a time sync announce payload.
inline constexpr size_t TIMESYNC_ANNOUNCE_WORDS = 2;
/// Number of `u64` words carried by a time sync request payload.
inline constexpr size_t TIMESYNC_REQUEST_WORDS = 2;
/// Number of `u64` words carried by a time sync response payload.
inline constexpr size_t TIMESYNC_RESPONSE_WORDS = 4;
/// Synthetic source identifier used for a remotely learned full-network-time source.
inline constexpr std::string_view INTERNAL_TIMESYNC_SOURCE_ID = "__timesync_remote__";
/// Synthetic source identifier used for a locally supplied complete date+time source.
inline constexpr std::string_view LOCAL_TIMESYNC_FULL_SOURCE_ID = "__timesync_local_full__";
/// Synthetic source identifier used for a locally supplied date-only source.
inline constexpr std::string_view LOCAL_TIMESYNC_DATE_SOURCE_ID = "__timesync_local_date__";
/// Synthetic source identifier used for a locally supplied time-of-day source.
inline constexpr std::string_view LOCAL_TIMESYNC_TOD_SOURCE_ID = "__timesync_local_tod__";
/// Synthetic source identifier used for a locally supplied sub-second source.
inline constexpr std::string_view LOCAL_TIMESYNC_SUBSEC_SOURCE_ID = "__timesync_local_subsec__";
/// Earliest Unix millisecond (2020-01-01T00:00:00Z) accepted as real UTC.
/// Earlier readings are uptime or otherwise unanchored time.
inline constexpr uint64_t TIMESYNC_UTC_FLOOR_MS = 1'577'836'800'000ULL;
/// Largest stratum that may be followed. A node re-serves at its source's stratum plus one.
inline constexpr uint8_t TIMESYNC_MAX_STRATUM = 15;
/// Stratum assumed for a legacy (unqualified) announce carrying plausible UTC.
inline constexpr uint8_t TIMESYNC_LEGACY_STRATUM = 8;
/// Forward error, in milliseconds, above which a verified exchange steps an anchored
/// clock; unanchored clocks step onto UTC whenever their error exceeds it.
/// (`pub(crate)` upstream.)
inline constexpr uint64_t TIMESYNC_STEP_THRESHOLD_MS = 5'000;
/// Default [`TimeSyncConfig::step_threshold_ms`].
inline constexpr uint64_t TIMESYNC_DEFAULT_STEP_THRESHOLD_MS = 1'000;
/// Default [`TimeSyncConfig::reference_slew_ppm`]: a leading clock slews at
/// most 20 ppm, inside the frequency wander followers' disciplines allow for
/// (50 ppm), so they track it without losing lock or bound honesty.
inline constexpr uint32_t TIMESYNC_DEFAULT_REFERENCE_SLEW_PPM = 20;

namespace detail {
inline constexpr uint64_t QUALITY_MARKER = 1ULL << 63;
inline constexpr uint64_t QUALITY_UNANCHORED = 1ULL << 62;
inline constexpr uint32_t QUALITY_PRIORITY_SHIFT = 36;
inline constexpr uint64_t QUALITY_PRIORITY_MAX = (1ULL << 26) - 1;
inline constexpr uint32_t QUALITY_STRATUM_SHIFT = 32;
}  // namespace detail

/// Declares how a node participates in time synchronization.
enum class TimeSyncRole : uint8_t {
    /// Never originates time unless promoted by consumer fallback rules.
    Consumer,
    /// Always advertises itself as a time source.
    Source,
    /// Advertises itself only when it has usable time and no better source is active.
    Auto,
};

/// Configures time sync behavior for a router or tracker. Default member
/// values are upstream's `impl Default for TimeSyncConfig`.
struct TimeSyncConfig {
    /// Local participation mode used for leader election and serving behavior.
    TimeSyncRole role = TimeSyncRole::Consumer;
    /// Lower values are preferred during source selection.
    uint64_t priority = 100;
    /// Maximum age before an announced source is considered inactive.
    uint64_t source_timeout_ms = 5'000;
    /// Interval between local announce packets while acting as leader.
    uint64_t announce_interval_ms = 1'000;
    /// Interval between request packets while following a remote source.
    uint64_t request_interval_ms = 1'000;
    /// Allows a consumer with usable local time to promote itself when no remote source exists.
    bool consumer_promotion_enabled = true;
    /// Largest rate, in parts per million, at which a follower slews out the
    /// phase error of its exchange discipline (small, measured corrections).
    uint32_t max_slew_ppm = 50'000;
    /// Error, in milliseconds, above which network time is stepped instead of
    /// slewed (see upstream for the full contract). Default 1000 ms.
    uint64_t step_threshold_ms = TIMESYNC_DEFAULT_STEP_THRESHOLD_MS;
    /// Largest rate, in parts per million, at which a leading node slews its
    /// own clock toward a local time source. Default 20 ppm (72 ms per hour).
    uint32_t reference_slew_ppm = TIMESYNC_DEFAULT_REFERENCE_SLEW_PPM;

    /// [`TimeSyncConfig::step_threshold_ms`] in nanoseconds (at least 1 ms).
    /// (`pub(crate)` upstream.)
    uint64_t step_threshold_ns() const {
        uint64_t ms = std::max<uint64_t>(step_threshold_ms, 1);
        return ms > UINT64_MAX / 1'000'000 ? UINT64_MAX : ms * 1'000'000;
    }

    bool operator==(const TimeSyncConfig&) const = default;
};

/// Time quality carried in the announce priority word.
///
/// Qualified announces set bit 63, set bit 62 for unanchored (non-UTC) time,
/// and carry a 26-bit priority in bits 36..62, the stratum in bits 32..36 and
/// the sender tag of the announcer's own source in bits 0..32 (0 for a
/// reference). Numeric order therefore still ranks anchored before unanchored,
/// then priority, then stratum, for decoders that only compare the word.
/// Legacy announces carry a plain priority and are anchored only when their
/// time is at or after [`TIMESYNC_UTC_FLOOR_MS`], at [`TIMESYNC_LEGACY_STRATUM`].
struct TimeSyncQuality {
    /// Time is traceable to a real UTC reference.
    bool anchored = false;
    /// Hops from the reference. A reference announces stratum 0.
    uint8_t stratum = 0;
    /// Configured priority of the reference. Lower is better.
    uint64_t priority = 0;
    /// [`timesync_sender_tag`] of the source the announcer follows, or 0.
    uint32_t upstream = 0;

    /// `rank`: (!anchored, priority, stratum), compared lexicographically.
    std::tuple<bool, uint64_t, uint8_t> rank() const { return {!anchored, priority, stratum}; }

    bool operator==(const TimeSyncQuality&) const = default;
};

/// Encodes a qualified announce priority word.
uint64_t encode_timesync_priority(TimeSyncQuality quality);

/// Decodes the time quality of an announce priority word and its time.
/// Times before [`TIMESYNC_UTC_FLOOR_MS`] are never anchored.
TimeSyncQuality decode_timesync_quality(uint64_t priority, uint64_t time_ms);

/// Stable nonzero tag identifying a sender in qualified announces and targeted requests.
uint32_t timesync_sender_tag(std::string_view sender);

/// Snapshot of a remote time source learned from announce traffic.
struct TimeSyncSource {
    /// Rust `size_of::<TimeSyncSource>()` (48 on 64-bit, 40 on 32-bit ARM;
    /// measured with rustc 1.99.1 on aarch64-apple-darwin and
    /// thumbv7em-none-eabihf), charged by `peer_record`.
    static constexpr size_t RUST_SIZE = sizeof(void*) == 8 ? 48 : 40;
    /// Sender identifier for the remote source.
    std::string sender;
    /// Advertised announce priority word. Lower is better. Qualified announces
    /// also carry time quality; see [`TimeSyncSource::quality`].
    uint64_t priority = 0;
    /// Monotonic receive time, in milliseconds, of the last announce.
    uint64_t last_announce_ms = 0;
    /// Network time value carried by the last announce, in Unix milliseconds.
    uint64_t last_time_ms = 0;

    /// Decodes the time quality carried by the last announce.
    TimeSyncQuality quality() const { return decode_timesync_quality(priority, last_time_ms); }

    bool operator==(const TimeSyncSource&) const = default;
};

/// Describes the currently elected time sync leader (upstream enum
/// `TimeSyncLeader { Local { priority }, Remote(TimeSyncSource) }`).
struct TimeSyncLeader {
    enum class Kind : uint8_t { Local, Remote };

    Kind kind = Kind::Local;
    /// `Local { priority }`: the effective priority (unused for `Remote`).
    uint64_t priority = 0;
    /// `Remote(source)` (empty for `Local`).
    TimeSyncSource remote;

    static TimeSyncLeader Local(uint64_t priority) {
        TimeSyncLeader out;
        out.kind = Kind::Local;
        out.priority = priority;
        return out;
    }
    static TimeSyncLeader Remote(TimeSyncSource source) {
        TimeSyncLeader out;
        out.kind = Kind::Remote;
        out.remote = std::move(source);
        return out;
    }
    bool is_local() const { return kind == Kind::Local; }
    bool is_remote() const { return kind == Kind::Remote; }

    friend bool operator==(const TimeSyncLeader& a, const TimeSyncLeader& b) {
        if (a.kind != b.kind) return false;
        return a.kind == Kind::Local ? a.priority == b.priority : a.remote == b.remote;
    }
};

/// Reports whether tracker state changed after processing or pruning sources.
enum class TimeSyncUpdate : uint8_t {
    /// The active source selection stayed the same.
    NoChange,
    /// The active source selection changed.
    SourceChanged,
};

/// Decoded fields from a time sync request packet.
struct TimeSyncRequestFields {
    /// Request sequence number chosen by the requester.
    uint64_t seq = 0;
    /// Requester transmit timestamp in monotonic milliseconds.
    uint64_t t1_ms = 0;
    bool operator==(const TimeSyncRequestFields&) const = default;
};

/// Decoded fields from a time sync response packet.
struct TimeSyncResponseFields {
    /// Sequence number copied from the corresponding request.
    uint64_t seq = 0;
    /// Original requester transmit timestamp in monotonic milliseconds.
    uint64_t t1_ms = 0;
    /// Responder receive timestamp in network milliseconds.
    uint64_t t2_ms = 0;
    /// Responder transmit timestamp in network milliseconds.
    uint64_t t3_ms = 0;
    bool operator==(const TimeSyncResponseFields&) const = default;
};

/// Decoded fields from a time sync announce packet.
struct TimeSyncAnnounceFields {
    /// Advertised source priority. Lower is better.
    uint64_t priority = 0;
    /// Advertised network time in Unix milliseconds.
    uint64_t time_ms = 0;
    bool operator==(const TimeSyncAnnounceFields&) const = default;
};

/// Result of a four-timestamp offset/delay computation.
struct TimeSyncSample {
    /// Estimated clock offset in milliseconds from requester to responder.
    int64_t offset_ms = 0;
    /// Estimated round-trip path delay in milliseconds.
    uint64_t delay_ms = 0;
    bool operator==(const TimeSyncSample&) const = default;
};

}  // namespace sedsnet::timesync

#include "timesync/network_time.hpp"
#include "timesync/clock.hpp"
#include "timesync/protocol.hpp"
#include "timesync/slew.hpp"
#include "timesync/status.hpp"
#include "timesync/tracker.hpp"

#endif  // SEDSNET_FEATURE_TIMESYNC
