// Port of src/router/timesync_v2/epoch_status.rs: network-time epochs, stamp
// freshness, step policy and time sync status.
#include "router.hpp"

#if SEDSNET_FEATURE_TIMESYNC

namespace sedsnet::router {

using timesync::NetworkStampAge;
using timesync::TimeSyncLeader;
using timesync::TimeSyncStatus;
using timesync::TimeSyncStepReason;
using timesync_discipline::SyncState;

/// Notes the epoch of any received packet: a newer one means this node's
/// time base is behind the network's, so it asks its source at once.
///
/// A leading node (a restarted station, epoch 0) adopts a newer epoch whose
/// stamp agrees with its clock at once, so its own writes order after
/// everything the network already holds from the first packet it hears
/// rather than from the first request it serves.
void Router::timesync_note_rx_epoch(uint16_t epoch, uint64_t timestamp_ms) const {
    timesync_heard.note(epoch, timestamp_ms, monotonic_now_ms());
    if (epoch == 0 || epoch <= timesync_epoch->load(std::memory_order_acquire)) return;
    if (!timesync) return;
    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    if (st.epoch.see(epoch, now_ns)) st.next_request_mono_ms = 0;
    if (st.cfg.has_value() && !timesync_following_remote_locked(st, now_ms, now_ns)) {
        timesync_leader_note_request_epoch_locked(st, epoch, timestamp_ms, now_ns, false);
    }
}

/// Raises this node's network time-base epoch to at least `min_epoch` without
/// changing its clock, e.g. at boot from an epoch persisted with an ordering
/// mark. Returns the epoch after the call.
uint16_t Router::raise_network_time_epoch(uint16_t min_epoch) const {
    if (!timesync) return 0;
    const uint64_t now_ns = monotonic_now_ns();
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    min_epoch = std::min(min_epoch, packet::MAX_TIME_EPOCH);
    if (min_epoch > st.epoch.epoch) {
        timesync_epoch_changed_locked(st, min_epoch, 0, TimeSyncStepReason::Raised, now_ns);
    }
    return st.epoch.epoch;
}

/// Current network time-base epoch (0 before any step was seen).
uint16_t Router::network_time_epoch() const { return timesync_epoch->load(std::memory_order_acquire); }

/// Current network time with its epoch, read together.
std::optional<std::pair<uint64_t, uint16_t>> Router::network_time_ms_with_epoch() const {
    for (int i = 0; i < 2; ++i) {
        const uint16_t before = network_time_epoch();
        const auto ms = network_time_ms();
        if (!ms) return std::nullopt;
        if (network_time_epoch() == before) return std::make_pair(*ms, before);
    }
    const uint16_t epoch = network_time_epoch();
    const auto ms = network_time_ms();
    if (!ms) return std::nullopt;
    return std::make_pair(*ms, epoch);
}

/// Age of a `(time_epoch, timestamp)` stamp against this node's network time,
/// translated across the recent steps this node remembers.
NetworkStampAge Router::network_stamp_age_ms(uint16_t epoch, uint64_t timestamp_ms) const {
    if (!timesync) return NetworkStampAge::NoTime();
    // Our own time judges a UTC stamp only when it reads UTC itself (a
    // follower whose source has no absolute time holds uptime-based time).
    auto own = network_time_ms();
    if (own && !(*own >= timesync::TIMESYNC_UTC_FLOOR_MS || timestamp_ms < timesync::TIMESYNC_UTC_FLOOR_MS)) {
        own.reset();
    }
    if (!own) {
        // No usable network time of our own (never synced, or no source can
        // be reached): judge against the newest stamp heard.
        const auto heard = timesync_heard.read(monotonic_now_ms());
        if (!heard) return NetworkStampAge::NoTime();
        const auto [heard_epoch, heard_ms] = *heard;
        if (epoch == heard_epoch) {
            return NetworkStampAge::Age(
                ts_arith::i128_clamp_to_i64(i128_from_u64(heard_ms) - i128_from_u64(timestamp_ms)));
        }
        if (epoch > heard_epoch) return NetworkStampAge::NewerEpoch(0);
        return NetworkStampAge::OlderEpoch();
    }
    const uint64_t now_ms = *own;
    const uint64_t now_ns = monotonic_now_ns();
    auto st = timesync->lock();
    if (epoch > st->epoch.epoch) {
        const uint64_t since_ms = epoch > st->epoch.newest_seen ? 0 : st->epoch.newer_since_ms(now_ns);
        return NetworkStampAge::NewerEpoch(since_ms);
    }
    const auto delta_ns = st->epoch.translate(epoch);
    if (!delta_ns) return NetworkStampAge::OlderEpoch();
    const i128 stamp = i128_from_u64(timestamp_ms) + i128_from_i64(*delta_ns / 1'000'000);
    return NetworkStampAge::Age(ts_arith::i128_clamp_to_i64(i128_from_u64(now_ms) - stamp));
}

/// Whether a `(time_epoch, timestamp)` stamp is inside a validity window of
/// this node's network time.
bool Router::network_stamp_is_fresh(uint16_t epoch, uint64_t timestamp_ms, uint64_t max_age_ms,
                                    uint64_t max_ahead_ms) const {
    return network_stamp_age_ms(epoch, timestamp_ms).is_fresh(max_age_ms, max_ahead_ms);
}

/// Allows or inhibits steps of this node's clock by local time sources.
void Router::set_timesync_steps_allowed(bool allowed) const {
    if (timesync) timesync->lock()->epoch.steps_allowed = allowed;
}

/// Changes the step threshold and/or reference slew rate of the active
/// configuration in place, keeping all time sync state. `None` keeps a value.
/// Returns `false` when time sync is not configured.
bool Router::set_timesync_step_policy(std::optional<uint64_t> step_threshold_ms,
                                      std::optional<uint32_t> reference_slew_ppm) const {
    if (!timesync) return false;
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    if (!st.cfg) return false;
    if (step_threshold_ms) st.cfg->step_threshold_ms = *step_threshold_ms;
    if (reference_slew_ppm) st.cfg->reference_slew_ppm = *reference_slew_ppm;
    if (st.tracker) st.tracker->set_step_policy(step_threshold_ms, reference_slew_ppm);
    return true;
}

/// Quality of this node's network time, committing the lock hysteresis (the
/// node's own periodic evaluation and the responses it serves).
TimeSyncStatus Router::timesync_status_locked(TimeSyncRuntime& st, const TimeSyncLeader* leader,
                                              uint64_t now_mono_ns) {
    const auto [status, discipline_state] = timesync_status_peek_locked(st, leader, now_mono_ns);
    if (discipline_state) {
        // The peek evaluated the discipline with the same time, liveness and
        // pending correction a commit would use: commit its state instead of
        // evaluating the error bound a second time.
        st.v2.discipline.commit_quality_state(*discipline_state);
    }
    if (leader != nullptr && leader->is_remote()) st.v2.stratum = status.stratum;
    st.v2.locked = timesync_discipline::sync_state_is_synced(status.state);
    st.v2.ever_locked = st.v2.ever_locked || st.v2.locked;
    return status;
}

/// Quality of this node's network time without changing any state, and the
/// discipline's state when it was evaluated.
std::pair<TimeSyncStatus, std::optional<SyncState>> Router::timesync_status_peek_locked(const TimeSyncRuntime& st,
                                                                                       const TimeSyncLeader* leader,
                                                                                       uint64_t now_mono_ns) {
    const uint64_t pending = st.disciplined_clock.pending_ns(now_mono_ns);
    const int64_t offset_ns = st.disciplined_clock.pending_signed_ns(now_mono_ns);
    const int64_t rate_ppb = st.disciplined_clock.rate_ppb();
    const auto newest = st.v2.discipline.newest_mono_ns();
    const uint64_t last_sample_age_ms = newest ? sat_sub_u64(now_mono_ns, *newest) / 1'000'000 : UINT64_MAX;
    const bool local_reference = st.v2.local_reference;
    std::optional<SyncState> evaluated;
    SyncState state = SyncState::Unsynced;
    uint64_t error_bound_ns = UINT64_MAX;
    uint8_t stratum = 0;
    bool is_reference = false;
    if (leader != nullptr && leader->is_local()) {
        if (local_reference) {
            state = SyncState::Locked;
            error_bound_ns = pending;
            stratum = 0;
            is_reference = true;
        } else {
            const auto [s, bound] = st.v2.discipline.peek_quality(now_mono_ns, false, pending);
            evaluated = s;
            state = s;
            error_bound_ns = bound;
            stratum = st.v2.stratum;
            is_reference = true;
        }
    } else if (leader != nullptr) {
        const uint8_t q = leader->remote.quality().stratum;
        stratum = q == UINT8_MAX ? UINT8_MAX : static_cast<uint8_t>(q + 1);
        if (st.v2.has_samples_from(leader->remote.sender)) {
            const auto [s, bound] = st.v2.discipline.peek_quality(now_mono_ns, true, pending);
            evaluated = s;
            state = s;
            error_bound_ns = bound;
        } else if (st.disciplined_clock.is_initialized()) {
            state = SyncState::Acquiring;
            error_bound_ns = UINT64_MAX;
        } else {
            state = SyncState::Unsynced;
            error_bound_ns = UINT64_MAX;
        }
        is_reference = false;
    } else if (!st.v2.discipline.is_empty()) {
        const auto [s, bound] = st.v2.discipline.peek_quality(now_mono_ns, false, pending);
        evaluated = s;
        state = s;
        error_bound_ns = bound;
        stratum = st.v2.stratum;
        is_reference = false;
    } else {
        state = SyncState::Unsynced;
        error_bound_ns = UINT64_MAX;
        stratum = 0;
        is_reference = false;
    }
    TimeSyncStatus status;
    // A clock held for its source's newer epoch is not synced.
    status.state = (st.epoch.holding && timesync_discipline::sync_state_is_synced(state)) ? SyncState::Acquiring
                                                                                           : state;
    status.stratum = stratum;
    // A held clock is off its source by more than the discipline knows:
    // report the bound as unknown.
    status.error_bound_ns = st.epoch.holding ? UINT64_MAX : error_bound_ns;
    status.offset_ns = offset_ns;
    status.rate_ppb = rate_ppb;
    status.last_sample_age_ms = last_sample_age_ms;
    status.is_reference = is_reference;
    status.epoch = st.epoch.epoch;
    status.newest_seen_epoch = std::max(st.epoch.newest_seen, st.epoch.epoch);
    status.holding = st.epoch.holding;
    status.steps = st.epoch.steps;
    status.last_step = st.epoch.last_step_value(now_mono_ns);
    status.steps_allowed = st.epoch.steps_allowed;
    return std::make_pair(status, evaluated);
}

/// Time sync exchanges rejected because their round trip measured below the
/// side's physical minimum: some stamp was wrong.
uint64_t Router::timesync_sub_minimum_rejects() const {
    if (!timesync) return 0;
    return timesync->lock()->v2.sub_minimum_rejects_value();
}

/// Current time sync quality. `None` when time sync is not configured. A read
/// only: it changes no state.
std::optional<TimeSyncStatus> Router::timesync_status() const {
    if (!timesync) return std::nullopt;
    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    auto st = timesync->lock();
    if (!st->cfg) return std::nullopt;
    const bool has_usable_time = timesync_has_usable_time_locked(*st, now_ns);
    std::optional<TimeSyncLeader> leader;
    if (st->tracker) leader = st->tracker->leader(now_ms, has_usable_time);
    return timesync_status_peek_locked(*st, leader ? &*leader : nullptr, now_ns).first;
}

/// Coarse-sets this node's network time to `unix_ns` at once (a step, not a
/// slew) while it leads. Returns `false` (nothing changed) while following a
/// remote source or while steps are inhibited.
bool Router::step_local_network_time_ns(int64_t unix_ns) const {
    const auto t = timesync::NetworkTime::from_unix_ns(i128_from_i64(std::max<int64_t>(unix_ns, 0)));
    if (!t) return false;
    uint32_t steps_before = 0;
    {
        if (!timesync) return false;
        auto st = timesync->lock();
        if (!st->epoch.steps_allowed) return false;
        steps_before = st->epoch.steps;
    }
    if (try_set_local_network_time(timesync::PartialNetworkTime::from(*t)).is_err()) return false;
    if (!timesync) return false;
    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    if (timesync_following_remote_locked(st, now_ms, now_ns)) return false;
    // The local setter above already stepped beyond the step threshold; a
    // step to the same reading needs no second epoch.
    if (st.epoch.steps != steps_before) {
        if (st.epoch.last_step) st.epoch.last_step->reason = TimeSyncStepReason::Explicit;
    } else {
        timesync_local_step_locked(st, now_ns, unix_ns, TimeSyncStepReason::Explicit);
    }
    return true;
}

/// The router's monotonic clock, ns: the timebase of transport stamps passed
/// to `note_frame_sent` and the `_at` receive calls.
uint64_t Router::clock_now_ns() const { return monotonic_now_ns(); }

/// Current network time with nanosecond resolution, when available.
std::optional<i128> Router::network_time_ns() const {
    if (!timesync) return std::nullopt;
    refresh_timesync_state(monotonic_now_ms());
    const uint64_t now_ns = monotonic_now_ns();
    return timesync->lock()->disciplined_clock.read_unix_ns(now_ns);
}

/// Receives packed bytes from a side with the transport's receive instant
/// (router-monotonic ns), e.g. captured in the RX interrupt.
Result<void> Router::rx_packed_from_side_at(std::span<const uint8_t> bytes, RouterSideId side,
                                            uint64_t rx_mono_ns) const {
    timesync_set_rx_override(rx_mono_ns);
    Result<void> result = rx_packed_from_side(bytes, side);
    timesync_set_rx_override(0);
    return result;
}

/// Queues packed bytes from a side with the transport's receive instant.
Result<void> Router::rx_packed_queue_from_side_at(std::span<const uint8_t> bytes, RouterSideId side,
                                                  uint64_t rx_mono_ns) const {
    timesync_set_rx_override(rx_mono_ns);
    Result<void> result = rx_packed_queue_from_side(bytes, side);
    timesync_set_rx_override(0);
    return result;
}

void Router::timesync_set_rx_override(uint64_t rx_mono_ns) const {
    if (timesync) timesync->lock()->v2.rx_override = rx_mono_ns;
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_TIMESYNC
