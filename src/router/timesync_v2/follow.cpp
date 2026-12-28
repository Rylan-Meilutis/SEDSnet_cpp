// Port of src/router/timesync_v2/follow.rs: step thresholds, epoch changes,
// local stepping/steering and source following.
#include "router.hpp"

#if SEDSNET_FEATURE_TIMESYNC

namespace sedsnet::router {

using timesync::TimeSyncStepReason;

/// Step threshold of the active configuration, ns.
uint64_t Router::timesync_step_threshold_ns(const TimeSyncRuntime& st) {
    return st.cfg ? st.cfg->step_threshold_ns() : timesync::TIMESYNC_DEFAULT_STEP_THRESHOLD_MS * 1'000'000;
}

/// Records an epoch change (or a step within the epoch when `to` is the
/// current epoch) and invalidates every exchange stamp of the old base. The
/// next announce and request go out at once.
void Router::timesync_epoch_changed_locked(TimeSyncRuntime& st, uint16_t to, int64_t delta_ns,
                                           TimeSyncStepReason reason, uint64_t now_ns) {
    st.epoch.record(to, delta_ns, reason, now_ns);
    st.v2.clear_exchanges();
    st.pending_request.reset();
    st.next_announce_mono_ms = 0;
    st.next_request_mono_ms = 0;
}

/// Steps this (leading) node's own clock to `target_ns` and starts a new
/// epoch, so followers re-anchor at once and every node can order stamps
/// across the step.
void Router::timesync_local_step_locked(TimeSyncRuntime& st, uint64_t now_ns, int64_t target_ns,
                                        TimeSyncStepReason reason) {
    const auto current = st.disciplined_clock.read_unix_ns_at(now_ns);
    const int64_t delta = current ? ts_arith::sat_sub_i64(target_ns, *current) : 0;
    const int64_t rate = st.disciplined_clock.rate_ppb();
    st.disciplined_clock.discipline_ns(now_ns, target_ns, rate, true);
    const uint16_t next = st.epoch.next_epoch();
    timesync_epoch_changed_locked(st, next, delta, reason, now_ns);
    st.v2.restart_acquisition();
}

/// Applies a local time source reading to this node's own clock while it
/// does not follow a remote: a step and a new epoch beyond the step threshold
/// (steps allowed), otherwise a slew at the reference rate.
void Router::timesync_local_steer_locked(TimeSyncRuntime& st, uint64_t now_ns, int64_t target_ns) {
    const uint64_t threshold = timesync_step_threshold_ns(st);
    const auto current = st.disciplined_clock.read_unix_ns_at(now_ns);
    if (current && st.epoch.steps_allowed &&
        ts_arith::unsigned_abs(ts_arith::sat_sub_i64(target_ns, *current)) > threshold) {
        timesync_local_step_locked(st, now_ns, target_ns, TimeSyncStepReason::LocalSource);
    } else {
        const uint32_t ppm = st.cfg ? st.cfg->reference_slew_ppm : timesync::TIMESYNC_DEFAULT_REFERENCE_SLEW_PPM;
        st.disciplined_clock.steer_unix_ns_at_rate(now_ns, target_ns, ppm);
    }
}

/// Applies a target from the elected source, whose packets carry
/// `src_epoch` (see upstream for the full contract: newer epoch adopted,
/// older held, same epoch stepped forward / diverged / disciplined).
Follow Router::timesync_follow_locked(TimeSyncRuntime& st, uint64_t now_ns, int64_t target_ns,
                                      std::optional<int64_t> rate_ppb, uint16_t src_epoch,
                                      std::optional<uint64_t> target_bound_ns, bool allow_step) {
    const uint16_t own = st.epoch.epoch;
    if (src_epoch < own) {
        st.epoch.holding = true;
        return Follow::Held;
    }
    st.epoch.holding = false;
    const uint64_t threshold = timesync_step_threshold_ns(st);
    const auto current = st.disciplined_clock.read_unix_ns_at(now_ns);
    std::optional<int64_t> error;
    if (current) error = ts_arith::sat_sub_i64(target_ns, *current);
    const int64_t rate = rate_ppb ? *rate_ppb : st.disciplined_clock.rate_ppb();
    if (src_epoch > own) {
        const bool step = !error || ts_arith::unsigned_abs(*error) > ACQUIRE_STEP_NS;
        if (step) {
            st.disciplined_clock.discipline_ns(now_ns, target_ns, rate, true);
        } else if (rate_ppb) {
            st.disciplined_clock.discipline_ns(now_ns, target_ns, rate, false);
        } else {
            st.disciplined_clock.steer_unix_ns(now_ns, target_ns);
        }
        const int64_t delta = step ? error.value_or(0) : 0;
        timesync_epoch_changed_locked(st, src_epoch, delta, TimeSyncStepReason::SourceEpoch, now_ns);
        st.v2.restart_acquisition();
        return step ? Follow::Stepped : Follow::Steered;
    }
    // Before it first locks in this epoch a node's stamps are marked
    // unsynced, and it may still step either way (as when acquiring).
    const bool locked_before = st.v2.ever_locked;
    if (error && ts_arith::unsigned_abs(*error) > threshold &&
        (*error > 0 || (!locked_before && target_bound_ns.has_value()))) {
        // The samples describe the source, which did not change: only this
        // node's clock (and the stamps it served) moved.
        st.disciplined_clock.discipline_ns(now_ns, target_ns, rate, true);
        timesync_epoch_changed_locked(st, own, *error, TimeSyncStepReason::Resync, now_ns);
        return Follow::Stepped;
    }
    if (error && *error < 0 && locked_before && target_bound_ns &&
        ts_arith::unsigned_abs(*error) > sat_add_u64(threshold, *target_bound_ns)) {
        // Stepping back inside this epoch would let this node's later stamps
        // sort before its earlier ones. Name a newer epoch instead; the source
        // adopts it from the next request.
        const uint16_t next = st.epoch.next_epoch();
        timesync_epoch_changed_locked(st, next, 0, TimeSyncStepReason::Diverged, now_ns);
        st.epoch.holding = true;
        return Follow::Held;
    }
    if (rate_ppb) {
        st.disciplined_clock.discipline_ns(now_ns, target_ns, *rate_ppb, allow_step);
    } else if (allow_step) {
        const int64_t own_rate = st.disciplined_clock.rate_ppb();
        st.disciplined_clock.discipline_ns(now_ns, target_ns, own_rate, true);
    } else {
        st.disciplined_clock.steer_unix_ns(now_ns, target_ns);
    }
    return Follow::Steered;
}

/// A leading node serving a request that carries a newer epoch adopts it: the
/// follower's time base is the network's. When the follower's stamp disagrees
/// with this clock by more than the step threshold the bases differ, and a
/// still newer epoch names this node's base (see upstream for `fresh_stamp`
/// and the join rule while steps are inhibited).
void Router::timesync_leader_note_request_epoch_locked(TimeSyncRuntime& st, uint16_t req_epoch, uint64_t req_stamp_ms,
                                                       uint64_t now_ns, bool fresh_stamp) {
    st.epoch.see(req_epoch, now_ns);
    if (req_epoch <= st.epoch.epoch) {
        if (fresh_stamp && req_epoch == st.epoch.epoch) st.epoch.followed = true;
        return;
    }
    const uint64_t threshold_ms = timesync_step_threshold_ns(st) / 1'000'000;
    const auto current = st.disciplined_clock.read_unix_ms(now_ns);
    const bool agrees = current && ts_arith::abs_diff_u64(*current, req_stamp_ms) <= threshold_ms;
    if (agrees) {
        timesync_epoch_changed_locked(st, req_epoch, 0, TimeSyncStepReason::Renamed, now_ns);
        return;
    }
    if (!fresh_stamp) {
        // A data packet's stamp may have waited in queues: never act on a
        // disagreement it shows. The next request settles it.
        return;
    }
    // Only a leader no follower shares a base with yet joins: one that is
    // followed is the reference, and a follower in a newer epoch on another
    // base (one that named a divergence) steps back onto it.
    if (!st.epoch.steps_allowed && !st.epoch.followed && req_stamp_ms >= timesync::TIMESYNC_UTC_FLOOR_MS) {
        const int64_t target_ns = ts_arith::ms_to_ns_clamped(req_stamp_ms);
        // `(i128::from(c) * 1_000_000) as i64`: truncation to the low 64 bits.
        const int64_t delta =
            current ? ts_arith::sat_sub_i64(target_ns, static_cast<int64_t>(*current * 1'000'000ULL)) : 0;
        const int64_t rate = st.disciplined_clock.rate_ppb();
        st.disciplined_clock.discipline_ns(now_ns, target_ns, rate, true);
        st.clock_anchored = true;
        timesync_epoch_changed_locked(st, req_epoch, delta, TimeSyncStepReason::Joined, now_ns);
        st.v2.restart_acquisition();
        return;
    }
    // A different base: a still newer epoch names this node's, and the
    // followers step onto it.
    const uint16_t bumped = req_epoch == UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(req_epoch + 1);
    timesync_epoch_changed_locked(st, std::min(bumped, packet::MAX_TIME_EPOCH), 0, TimeSyncStepReason::Renamed,
                                  now_ns);
}

/// A relay serving a request that carries a newer epoch passes it upstream in
/// its own requests.
void Router::timesync_note_subtree_epoch_locked(TimeSyncRuntime& st, uint16_t req_epoch, uint64_t now_ns) {
    st.epoch.subtree = std::max(st.epoch.subtree, req_epoch);
    st.epoch.see(req_epoch, now_ns);
    if (req_epoch > st.epoch.epoch) st.next_request_mono_ms = 0;
}

/// Epoch this node's requests carry.
uint16_t Router::timesync_request_epoch_locked(const TimeSyncRuntime& st) { return st.epoch.request_epoch(); }

/// Interval to the next announce: short while an epoch change is still being
/// announced in a burst.
uint64_t Router::timesync_next_announce_interval_locked(TimeSyncRuntime& st, uint64_t interval_ms) {
    if (st.epoch.announce_burst > 0) {
        st.epoch.announce_burst -= 1;
        return std::min(interval_ms, EPOCH_ANNOUNCE_BURST_MS);
    }
    return interval_ms;
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_TIMESYNC
