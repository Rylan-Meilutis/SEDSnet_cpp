// Port of the types of src/router/timesync_v2.rs (feature `timesync`): the
// v2 exchange state, the network time-base epoch and the heard-stamp
// fallback. Bodies are in router/timesync_v2.cpp (the `impl Router` methods
// of the submodules in router/timesync_v2/{epoch_status,exchange,follow,
// stamps}.cpp).
#pragma once

#if SEDSNET_FEATURE_TIMESYNC

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include "i128_ops.hpp"
#include "lock.hpp"
#include "router/common.hpp"
#include "router/queue_items.hpp"
#include "timesync.hpp"
#include "timesync/protocol.hpp"
#include "timesync/status.hpp"
#include "timesync_discipline.hpp"

namespace sedsnet::router {

/// Requests a follower keeps open for interleaved answers.
inline constexpr size_t EXCHANGES = 4;
/// Requesters a responder remembers transmit stamps for (one per CAN peer).
inline constexpr size_t SERVED = 6;
/// Time sync frames awaiting a transmit-complete report.
inline constexpr size_t TX_MARKS = 4;
#if SEDSNET_FEATURE_STD
/// Received time sync frames awaiting processing.
inline constexpr size_t RX_MARKS = 4;
#endif
/// Sides with a configured path asymmetry.
inline constexpr size_t ASYMMETRY_SIDES = 2;
/// Locked followers exchange this many times less often (air budget).
inline constexpr uint64_t LOCKED_REQUEST_DIVISOR = 4;
/// Bound at or below which a locked follower relaxes to the slow request rate.
inline constexpr uint64_t RELAXED_REQUEST_BOUND_NS = 5'000'000;
/// Fastest request interval while acquiring.
inline constexpr uint64_t FAST_REQUEST_MIN_MS = 250;
/// Before first lock a follower steps instead of slewing beyond this error.
inline constexpr uint64_t ACQUIRE_STEP_NS = 50'000'000;
/// Source error assumed for a responder that reports an unknown bound.
inline constexpr uint64_t UNKNOWN_SOURCE_ERROR_NS = 1'000'000'000;
/// Epoch transitions remembered for translating older stamps.
inline constexpr size_t EPOCH_LINKS = 4;
/// Announces sent at `EPOCH_ANNOUNCE_BURST_MS` after an epoch change.
inline constexpr uint8_t EPOCH_ANNOUNCE_BURST = 4;
/// Interval of the announce burst after an epoch change, ms.
inline constexpr uint64_t EPOCH_ANNOUNCE_BURST_MS = 150;

/// One remembered epoch transition (`EpochLink`): a stamp taken in `from`
/// reads `delta_ns` later in `to`'s time base.
struct EpochLink {
    uint16_t from = 0;
    uint16_t to = 0;
    int64_t delta_ns = 0;
};

/// `StepRecord`.
struct StepRecord {
    int64_t delta_ns = 0;
    timesync::TimeSyncStepReason reason{};
    uint16_t from_epoch = 0;
    uint16_t to_epoch = 0;
    uint64_t at_mono_ns = 0;
};

/// Network time-base epoch of this node (`EpochState`; see upstream for the
/// epoch rules).
struct EpochState {
    uint16_t epoch = 0;
    /// Newest epoch seen on any received packet.
    uint16_t newest_seen = 0;
    /// Monotonic ns at which this node first heard of an epoch newer than its
    /// own (cleared once it reaches it).
    std::optional<uint64_t> newer_since_ns;
    /// Newest epoch carried by requests this node served (its followers).
    uint16_t subtree = 0;
    /// This node served a request carrying its own current epoch.
    bool followed = false;
    std::array<EpochLink, EPOCH_LINKS> links{};
    uint8_t links_head = 0;
    std::optional<StepRecord> last_step;
    uint32_t steps = 0;
    /// The elected source is in an older epoch: the clock is held.
    bool holding = false;
    /// A local source may step a leading clock (`new` sets it).
    bool steps_allowed = true;
    /// Announces still to send at the short burst interval after an epoch
    /// change.
    uint8_t announce_burst = 0;
    /// Mirror of `epoch` read without the runtime lock when stamping packets.
    std::shared_ptr<std::atomic<uint16_t>> shared;

    // ---- router/timesync_v2.rs ----
    /// `EpochState::new`.
    explicit EpochState(std::shared_ptr<std::atomic<uint16_t>> shared);
    uint16_t request_epoch() const;
    bool see(uint16_t epoch, uint64_t now_ns);
    uint64_t newer_since_ms(uint64_t now_ns) const;
    void record(uint16_t to, int64_t delta_ns, timesync::TimeSyncStepReason reason, uint64_t now_ns);
    uint16_t next_epoch() const;
    std::optional<int64_t> translate(uint16_t epoch) const;
    std::optional<timesync::TimeSyncLastStep> last_step_value(uint64_t now_ns) const;  // method `last_step()` (name taken by the field)
};

/// The newest plausible-UTC `(epoch, timestamp)` heard on any received packet
/// and the local monotonic instant it was heard (`HeardStamp`), under its own
/// small lock.
struct HeardStamp {
    lock::RouterMutex<std::optional<std::tuple<uint16_t, uint64_t, uint64_t>>> inner;

    // ---- router/timesync_v2.rs ----
    std::optional<std::pair<uint16_t, uint64_t>> read(uint64_t now_mono_ms) const;
    void note(uint16_t epoch, uint64_t ms, uint64_t now_mono_ms) const;
};

/// Nonces of time sync packets: a counter cycling through 128..=16383
/// (`TIMESYNC_NONCE`).
inline std::atomic<uint16_t> TIMESYNC_NONCE{0};

/// `next_timesync_nonce`.
uint16_t next_timesync_nonce();

#if SEDSNET_TEST_HOOKS
/// Test only (`#[cfg(test)] seed_timesync_nonce`): restart the time sync
/// nonce sequence at `seed`.
inline void seed_timesync_nonce(uint16_t seed) { TIMESYNC_NONCE.store(seed, std::memory_order_relaxed); }
#endif

/// What a follower did with a target from its source (`Follow`).
enum class Follow {
    /// Disciplined or slewed as usual.
    Steered,
    /// Stepped (new epoch, or re-anchored forward).
    Stepped,
    /// Clock left alone (source in an older epoch, or diverged ahead).
    Held,
};

/// `Exchange`.
struct Exchange {
    bool used = false;
    bool answered = false;
    uint32_t counter = 0;
    uint64_t cookie = 0;
    uint64_t t1_ns = 0;
    uint64_t t4_ns = 0;
    uint64_t t2_net_us = 0;
    uint64_t source_error_ns = 0;
    uint16_t request_len = 0;
    uint16_t response_len = 0;
};

/// `Served`.
struct Served {
    bool used = false;
    uint8_t counter = 0;
    uint32_t tag = 0;
    uint64_t t3_net_us = 0;
};

/// `MarkState`.
enum class MarkState : uint8_t {
    Empty,
    Queued,
    Handed,
};

/// `TxMark`.
struct TxMark {
    MarkState state = MarkState::Empty;
    bool response = false;
    RouterSideId side = 0;
    uint64_t word0 = 0;
    uint64_t word1 = 0;
    uint32_t requester_tag = 0;
    uint32_t len = 0;
    uint32_t hash = 0;
};

#if SEDSNET_FEATURE_STD
/// `RxMark`.
struct RxMark {
    bool used = false;
    bool response = false;
    uint32_t tag = 0;
    uint64_t word0 = 0;
    uint64_t word1 = 0;
    uint64_t rx_ns = 0;
    uint16_t len = 0;
};
#endif

/// v2 exchange state held inside the router's time sync runtime
/// (`TimeSyncV2`, `#[derive(Clone, Default)]`).
struct TimeSyncV2 {
    timesync_discipline::ClockDiscipline discipline;
    std::optional<std::string> source;
    std::array<Exchange, EXCHANGES> exchanges{};
    uint8_t exchange_head = 0;
    std::array<Served, SERVED> served{};
    uint8_t served_head = 0;
    std::array<TxMark, TX_MARKS> tx_marks{};
    uint8_t tx_head = 0;
#if SEDSNET_FEATURE_STD
    std::array<RxMark, RX_MARKS> rx_marks{};
    uint8_t rx_head = 0;
#endif
    /// (side, delay per frame byte after the stamps in ns, fixed asymmetry ns).
    std::array<std::tuple<RouterSideId, uint32_t, int32_t>, ASYMMETRY_SIDES> asymmetry{};
    /// (side, physical minimum one-way delay ns, stamping uncertainty ns).
    std::array<std::tuple<RouterSideId, uint32_t, uint32_t>, ASYMMETRY_SIDES> min_delay{};
    uint8_t min_delay_len = 0;
    /// Exchanges rejected because their round trip measured below the
    /// path's physical minimum (a stamp was wrong).
    uint32_t sub_minimum_rejects = 0;
    uint8_t asymmetry_len = 0;
    bool ever_locked = false;
    bool locked = false;
    uint8_t stratum = 0;
    /// Round trip of the newest answered request, ms.
    uint32_t last_round_trip_ms = 0;
    uint64_t rx_override = 0;
    /// A local reference (host clock, GPS) feeds this node's time.
    bool local_reference = false;
    /// Local UTC reference report to send: (offset ns, error ns, set at mono ns).
    std::optional<std::tuple<int64_t, uint64_t, uint64_t>> utc_report;
#if SEDSNET_FEATURE_STD
    /// Reports received from followers (newest last, at most 4).
    std::array<std::optional<timesync::UtcReferenceReport>, 4> utc_reports{};
    uint8_t utc_reports_head = 0;
#endif

    // ---- router/timesync_v2.rs ----
    void reset();
    uint32_t sub_minimum_rejects_value() const;  // method `sub_minimum_rejects()` (name taken by the field)
    std::optional<std::pair<uint32_t, uint32_t>> path_entry(std::optional<RouterSideId> side) const;
    std::tuple<RouterSideId, uint32_t, uint32_t>* path_entry_mut(RouterSideId side);
    bool has_samples_from(std::string_view sender) const;
    uint64_t rx_instant(uint64_t now_mono_ns) const;
    bool discipline_is_empty() const;
    bool is_locked() const;
    std::optional<uint64_t> bound_ns(uint64_t now_mono_ns) const;
    uint64_t last_round_trip_ms_value() const;  // method `last_round_trip_ms()` (name taken by the field)
    uint64_t min_round_trip_ns(std::optional<RouterSideId> side, const Exchange& ex) const;
    int64_t asymmetry_ns(std::optional<RouterSideId> side, const Exchange& ex) const;
    void push_tx_mark(TxMark mark);
    std::optional<std::pair<uint64_t, uint16_t>> take_rx(uint32_t tag, bool response, uint64_t word0, uint64_t word1);
    const Served* served_for(uint32_t tag) const;
    void note_served(uint32_t tag, uint8_t counter, uint64_t t3_net_us);
    void clear_exchanges();
    void restart_acquisition();
    void push_exchange(Exchange exchange);
};

// ---- router/timesync_v2.rs (free functions) ----
uint32_t frame_hash(std::span<const uint8_t> bytes);
std::optional<std::tuple<DataType, uint32_t, uint64_t, uint64_t>> exchange_words(const RouterItem& data);

/// Rust integer helpers the time sync files share (C++ only; no upstream
/// item): `i64::saturating_*`, `wrapping_*`, `unsigned_abs`, `u64::abs_diff`.
namespace ts_arith {
inline int64_t sat_add_i64(int64_t a, int64_t b) {
    int64_t out = 0;
    if (__builtin_add_overflow(a, b, &out)) return b > 0 ? INT64_MAX : INT64_MIN;
    return out;
}
inline int64_t sat_sub_i64(int64_t a, int64_t b) {
    int64_t out = 0;
    if (__builtin_sub_overflow(a, b, &out)) return b < 0 ? INT64_MAX : INT64_MIN;
    return out;
}
inline int64_t sat_mul_i64(int64_t a, int64_t b) {
    int64_t out = 0;
    if (__builtin_mul_overflow(a, b, &out)) return ((a < 0) != (b < 0)) ? INT64_MIN : INT64_MAX;
    return out;
}
inline int64_t wrap_add_i64(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
}
inline int64_t wrap_sub_i64(int64_t a, int64_t b) {
    return static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
}
inline uint64_t unsigned_abs(int64_t v) {
    return v < 0 ? static_cast<uint64_t>(0) - static_cast<uint64_t>(v) : static_cast<uint64_t>(v);
}
inline uint64_t abs_diff_u64(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }
/// `(i128::from(ms) * 1_000_000).min(i128::from(i64::MAX)) as i64`.
inline int64_t ms_to_ns_clamped(uint64_t ms) {
    return ms > static_cast<uint64_t>(INT64_MAX) / 1'000'000 ? INT64_MAX : static_cast<int64_t>(ms * 1'000'000);
}
/// `v.min(i128::from(i64::MAX)) as i64` for a non-negative `v`.
inline int64_t i128_nonneg_to_i64_clamped(const i128& v) {
    auto fits = i128_to_i64(v);
    return fits ? *fits : INT64_MAX;
}
/// `v.clamp(i128::from(i64::MIN), i128::from(i64::MAX)) as i64`.
inline int64_t i128_clamp_to_i64(const i128& v) {
    if (v < i128_from_i64(INT64_MIN)) return INT64_MIN;
    if (v > i128_from_i64(INT64_MAX)) return INT64_MAX;
    return i128_as_i64(v);
}
}  // namespace ts_arith

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_TIMESYNC
