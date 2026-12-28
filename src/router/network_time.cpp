// Port of src/router/network_time.rs: monotonic clocks, local network time
// setters and packet timestamps.
#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_TIMESYNC

using timesync::PartialNetworkTime;

uint64_t Router::monotonic_now_ns() const { return clock->now_ns(); }

uint64_t Router::monotonic_now_ms() const { return clock->now_ms(); }

void Router::refresh_timesync_state(uint64_t now_mono_ms) const {
    if (!timesync) return;

    const uint64_t now_mono_ns = monotonic_now_ns();
    const SharedStr sender = sender_arc();
    // "local time service enabled"
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    st.clock.prune_expired(now_mono_ms);
    const uint64_t timeout_ms = st.cfg ? st.cfg->source_timeout_ms : 0;
    for (auto it = st.remote_sources.begin(); it != st.remote_sources.end();) {
        if (sat_sub_u64(now_mono_ms, it->second->last_sample_mono_ms) <= timeout_ms) {
            ++it;
        } else {
            it = st.remote_sources.erase(it);
        }
    }
    timesync_local_quality_locked(st, now_mono_ns, sender.view());
    const bool has_usable_time = timesync_has_usable_time_locked(st, now_mono_ns);
    std::optional<timesync::TimeSyncLeader> leader = std::move(st.leader_scratch);
    st.leader_scratch.reset();
    if (st.tracker) {
        (void)st.tracker->refresh(now_mono_ms);
        st.tracker->leader_into(now_mono_ms, has_usable_time, leader);
    } else {
        leader.reset();
    }
    reconcile_pending_timesync_request_locked(st, leader, now_mono_ms);
    if (leader && leader->is_remote() && !st.v2.has_samples_from(leader->remote.sender)) {
        timesync_steer_projected_locked(st, leader->remote, now_mono_ms, now_mono_ns);
    }
    st.leader_scratch = std::move(leader);
}

void Router::timesync_steer_projected_locked(TimeSyncRuntime& st, const timesync::TimeSyncSource& remote,
                                             uint64_t now_mono_ms, uint64_t now_mono_ns) {
    // Remote samples are anchored at receipt, just like local sources.
    // Steering repeatedly toward the unprojected sample slows the clock.
    auto it = st.remote_sources.find(std::string_view(remote.sender));
    if (it == st.remote_sources.end()) return;
    const RemoteTimeSyncSource& src = *it->second;
    const uint64_t target_ms = sat_add_u64(src.sample_unix_ms, sat_sub_u64(now_mono_ms, src.last_sample_mono_ms));
    const uint16_t epoch = src.epoch;
    const bool anchored = remote.quality().anchored;
    timesync_steer_remote_locked(st, now_mono_ns, target_ms, anchored, epoch);
}

/// Inserts or updates a named network-time source with an optional
/// expiration TTL.
void Router::update_network_time_source(std::string_view source, uint64_t priority, PartialNetworkTime time,
                                        std::optional<uint64_t> ttl_ms) const {
    if (!timesync) return;

    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    if (st.clock.try_update_source(source, priority, time, now_ms, now_ns, ttl_ms).is_err()) return;
    std::optional<i128> unix_ns;
    if (auto t = time.to_network_time()) unix_ns = t->as_unix_ns();
    if (unix_ns && !i128_is_negative(*unix_ns) && !timesync_following_remote_locked(st, now_ms, now_ns)) {
        timesync_local_steer_locked(st, now_ns, ts_arith::i128_nonneg_to_i64_clamped(*unix_ns));
    }
}

/// Sets local time, preserving the previous reading if storage is refused.
/// Use `try_set_local_network_time` when the caller needs refusal status.
void Router::set_local_network_time(PartialNetworkTime time) const { (void)try_set_local_network_time(time); }

/// Transactionally sets any combination of local date/time fragments. New
/// record/key allocation failure preserves all prior clock sources.
Result<void> Router::try_set_local_network_time(PartialNetworkTime time) const {
    if (!timesync) return Ok();
    const uint64_t observed_ns = monotonic_now_ns();
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    const uint64_t priority = st.cfg ? st.cfg->priority : 0;
    // A complete epoch sample can be advanced to the commit instant. Partial
    // fields keep the observation anchor below so their eventual assembled
    // reading also includes time spent waiting for this lock.
    if (auto base = time.to_network_time()) {
        if (auto advanced = timesync::advance_network_time(*base, sat_sub_u64(now_ns, observed_ns))) {
            time = PartialNetworkTime::from(*advanced);
        }
    }
    if (time.is_complete_date() && time.is_complete_time()) {
        const PartialNetworkTime adjusted = time;
        SEDS_TRY_ASSIGN(auto update, st.clock.prepare_source(timesync::LOCAL_TIMESYNC_FULL_SOURCE_ID, priority,
                                                             adjusted, now_ms, now_ns, std::nullopt));
        st.clock.commit_source(std::move(update));
        st.clock.remove_source(timesync::LOCAL_TIMESYNC_DATE_SOURCE_ID);
        st.clock.remove_source(timesync::LOCAL_TIMESYNC_TOD_SOURCE_ID);
        st.clock.remove_source(timesync::LOCAL_TIMESYNC_SUBSEC_SOURCE_ID);
        std::optional<i128> unix_ns;
        if (auto t = adjusted.to_network_time()) unix_ns = t->as_unix_ns();
        if (unix_ns && !i128_is_negative(*unix_ns) && !timesync_following_remote_locked(st, now_ms, now_ns)) {
            // A node that follows a better remote source (an RRLS while the GS
            // leads) keeps its host time as a candidate only; steering the
            // clock to it would fight the exchange discipline. A leading clock
            // steps beyond the step threshold (a new epoch) and otherwise
            // slews at the reference rate its followers track.
            timesync_local_steer_locked(st, now_ns, ts_arith::i128_nonneg_to_i64_clamped(*unix_ns));
        }
    } else {
        // Prepare every allocation first. In particular, do not erase an old
        // full-date source before a replacement fragment can be saved.
        std::optional<timesync::PreparedClockSource> date;
        if (time.year || time.month || time.day) {
            PartialNetworkTime part;
            part.year = time.year;
            part.month = time.month;
            part.day = time.day;
            SEDS_TRY_ASSIGN(date, st.clock.prepare_source(timesync::LOCAL_TIMESYNC_DATE_SOURCE_ID, priority, part,
                                                          now_ms, observed_ns, std::nullopt));
        }
        std::optional<timesync::PreparedClockSource> tod;
        if (time.hour || time.minute || time.second) {
            PartialNetworkTime part;
            part.hour = time.hour;
            part.minute = time.minute;
            part.second = time.second;
            part.nanosecond = time.nanosecond;
            SEDS_TRY_ASSIGN(tod, st.clock.prepare_source(timesync::LOCAL_TIMESYNC_TOD_SOURCE_ID, priority, part,
                                                         now_ms, observed_ns, std::nullopt));
        }
        std::optional<timesync::PreparedClockSource> subsec;
        if (time.nanosecond) {
            PartialNetworkTime part;
            part.nanosecond = time.nanosecond;
            SEDS_TRY_ASSIGN(subsec, st.clock.prepare_source(timesync::LOCAL_TIMESYNC_SUBSEC_SOURCE_ID, priority,
                                                            part, now_ms, observed_ns, std::nullopt));
        }
        st.clock.remove_source(timesync::LOCAL_TIMESYNC_FULL_SOURCE_ID);
        for (auto* update : {&date, &tod, &subsec}) {
            if (update->has_value()) st.clock.commit_source(std::move(**update));
        }
    }
    return Ok();
}

/// Removes all locally supplied network-time fragments from the assembled
/// clock.
void Router::clear_local_network_time() const {
    if (!timesync) return;

    auto guard = timesync->lock();
    guard->clock.remove_source(timesync::LOCAL_TIMESYNC_FULL_SOURCE_ID);
    guard->clock.remove_source(timesync::LOCAL_TIMESYNC_DATE_SOURCE_ID);
    guard->clock.remove_source(timesync::LOCAL_TIMESYNC_TOD_SOURCE_ID);
    guard->clock.remove_source(timesync::LOCAL_TIMESYNC_SUBSEC_SOURCE_ID);
}

/// Sets only the local calendar date portion of network time.
void Router::set_local_network_date(int32_t year, uint8_t month, uint8_t day) const {
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    set_local_network_time(t);
}

/// Sets the local time of day to hour and minute precision.
void Router::set_local_network_time_hm(uint8_t hour, uint8_t minute) const {
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    set_local_network_time(t);
}

/// Sets the local time of day to second precision.
void Router::set_local_network_time_hms(uint8_t hour, uint8_t minute, uint8_t second) const {
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    set_local_network_time(t);
}

/// Sets the local time of day with millisecond precision.
void Router::set_local_network_time_hms_millis(uint8_t hour, uint8_t minute, uint8_t second,
                                               uint16_t millisecond) const {
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    // `(millisecond as u32).saturating_mul(1_000_000)`: at most 65.5e9 > u32::MAX.
    const uint64_t ns = uint64_t{millisecond} * 1'000'000;
    t.nanosecond = static_cast<uint32_t>(std::min<uint64_t>(ns, UINT32_MAX));
    set_local_network_time(t);
}

/// Sets the local time of day with nanosecond precision.
void Router::set_local_network_time_hms_nanos(uint8_t hour, uint8_t minute, uint8_t second,
                                              uint32_t nanosecond) const {
    PartialNetworkTime t;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    t.nanosecond = nanosecond;
    set_local_network_time(t);
}

/// Sets a complete local date and time with second precision.
void Router::set_local_network_datetime(int32_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute,
                                        uint8_t second) const {
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    set_local_network_time(t);
}

/// Sets a complete local date and time with millisecond precision.
void Router::set_local_network_datetime_millis(int32_t year, uint8_t month, uint8_t day, uint8_t hour,
                                               uint8_t minute, uint8_t second, uint16_t millisecond) const {
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    const uint64_t ns = uint64_t{millisecond} * 1'000'000;
    t.nanosecond = static_cast<uint32_t>(std::min<uint64_t>(ns, UINT32_MAX));
    set_local_network_time(t);
}

/// Sets a complete local date and time with nanosecond precision.
void Router::set_local_network_datetime_nanos(int32_t year, uint8_t month, uint8_t day, uint8_t hour,
                                              uint8_t minute, uint8_t second, uint32_t nanosecond) const {
    PartialNetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    t.nanosecond = nanosecond;
    set_local_network_time(t);
}

/// Removes a previously registered named network-time source.
void Router::clear_network_time_source(std::string_view source) const {
    if (!timesync) return;

    timesync->lock()->clock.remove_source(source);
}

/// Replaces the active time sync configuration and resets runtime state
/// derived from it.
void Router::set_timesync_config(std::optional<timesync::TimeSyncConfig> new_cfg) const {
    if (!timesync) return;

    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    std::vector<std::string> stale_remote_sources;
    stale_remote_sources.reserve(st.remote_sources.size());
    for (const auto& [name, _] : st.remote_sources) stale_remote_sources.push_back(name);
    st.cfg = new_cfg;
    if (new_cfg) {
        st.tracker = timesync::TimeSyncTracker::make(*new_cfg);
    } else {
        st.tracker.reset();
    }
    st.disciplined_clock = timesync::SlewedNetworkClock::make(new_cfg ? new_cfg->max_slew_ppm
                                                                      : timesync::TimeSyncConfig{}.max_slew_ppm);
    st.remote_sources.clear();
    st.next_seq = 1;
    st.next_announce_mono_ms = 0;
    st.next_request_mono_ms = 0;
    st.pending_request.reset();
    st.clock_anchored = false;
    st.v2.reset();
    st.clock.remove_source(timesync::INTERNAL_TIMESYNC_SOURCE_ID);
    for (const auto& source : stale_remote_sources) st.clock.remove_source(source);
    st.clock.remove_source(timesync::LOCAL_TIMESYNC_FULL_SOURCE_ID);
    st.clock.remove_source(timesync::LOCAL_TIMESYNC_DATE_SOURCE_ID);
    st.clock.remove_source(timesync::LOCAL_TIMESYNC_TOD_SOURCE_ID);
    st.clock.remove_source(timesync::LOCAL_TIMESYNC_SUBSEC_SOURCE_ID);
}

/// Returns the best currently known network-time reading, if any.
std::optional<timesync::NetworkTimeReading> Router::network_time() const {
    if (!timesync) return std::nullopt;

    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    refresh_timesync_state(now_ms);
    auto st = timesync->lock();
    if (const auto unix_ms = st->disciplined_clock.read_unix_ms(now_ns)) {
        return timesync::NetworkTimeReading{PartialNetworkTime::from_unix_ms(*unix_ms), *unix_ms};
    }
    return st->clock.current_time(now_ns);
}

/// Returns the current network time as Unix milliseconds when available.
std::optional<uint64_t> Router::network_time_ms() const {
    // `network_time` without the calendar fields every packet timestamp
    // would build and throw away; the same reading.
    if (!timesync) return std::nullopt;
    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    refresh_timesync_state(now_ms);
    auto st = timesync->lock();
    if (const auto unix_ms = st->disciplined_clock.read_unix_ms(now_ns)) return *unix_ms;
    const auto reading = st->clock.current_time(now_ns);
    if (!reading) return std::nullopt;
    return reading->unix_time_ms;
}

uint64_t Router::packet_timestamp_ms() const {
    if (const auto ms = network_time_ms()) return *ms;
    return monotonic_now_ms();
}

/// Packet timestamp and the epoch it was taken in.
std::pair<uint64_t, uint16_t> Router::packet_stamp() const {
    if (const auto stamp = network_time_ms_with_epoch()) return *stamp;
    return std::make_pair(monotonic_now_ms(), network_time_epoch());
}

#else  // !SEDSNET_FEATURE_TIMESYNC

uint64_t Router::packet_timestamp_ms() const { return clock->now_ms(); }

std::pair<uint64_t, uint16_t> Router::packet_stamp() const { return std::make_pair(clock->now_ms(), uint16_t{0}); }

#endif  // SEDSNET_FEATURE_TIMESYNC

/// Epoch for an application-supplied timestamp: the current one.
uint16_t Router::packet_epoch() const {
#if SEDSNET_FEATURE_TIMESYNC
    return network_time_epoch();
#else
    return 0;
#endif
}

#if SEDSNET_FEATURE_TIMESYNC

Result<void> Router::queue_internal_timesync_request(uint64_t seq, uint64_t t1_mono_ms, bool called_from_queue,
                                                     uint16_t epoch) const {
    const uint64_t words[2] = {seq, t1_mono_ms};
    SEDS_TRY_ASSIGN(Packet pkt,
                    timesync_packet(DataType::TIME_SYNC_REQUEST, words, timesync_request_stamp(epoch), epoch));
    RouterTxItem item = RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))};
    if (called_from_queue) return tx_queue_item(std::move(item));
    return tx_item(std::move(item));
}

#endif  // SEDSNET_FEATURE_TIMESYNC

}  // namespace sedsnet::router
