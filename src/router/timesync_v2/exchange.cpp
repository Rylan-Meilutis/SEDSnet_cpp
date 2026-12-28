// Port of src/router/timesync_v2/exchange.rs: request cookies, UTC reference
// reports and request/response exchange handling.
#include "router.hpp"

#if SEDSNET_FEATURE_TIMESYNC

namespace sedsnet::router {

using timesync::TIMESYNC_SEQ_COUNTER_MASK;
using timesync::TIMESYNC_UTC_REPORT;
using timesync_discipline::decode_error_code;
using timesync_discipline::DisciplineSample;
using timesync_discipline::encode_error_code;

/// Chooses the request's t1 cookie: the monotonic ms as before, or a UTC
/// report (flag bit in seq) while one is fresh (5 s).
std::pair<uint64_t, uint64_t> Router::timesync_request_cookie_locked(const TimeSyncRuntime& st, uint64_t seq,
                                                                    uint64_t now_ms, uint64_t now_ns) {
    if (st.v2.utc_report) {
        const auto [offset_ns, error_ns, at] = *st.v2.utc_report;
        if (sat_sub_u64(now_ns, at) <= 5'000'000'000ULL) {
            // The follower's own sync error adds to the reference's.
            const uint64_t own = st.v2.discipline.error_bound_ns(now_ns).value_or(UINT64_MAX);
            const uint64_t error = sat_add_u64(error_ns, own);
            const uint8_t code = error == UINT64_MAX ? 127 : encode_error_code(error);
            if (code != 127) {
                if (const auto word =
                        timesync::encode_utc_report_word(offset_ns / 1'000, code, static_cast<uint16_t>(seq & 0xFFFF))) {
                    return std::make_pair(seq | TIMESYNC_UTC_REPORT, *word);
                }
            }
        }
    }
    return std::make_pair(seq, now_ms);
}

#if !SEDSNET_FEATURE_STD
/// Stores a follower's UTC report carried by a request (no-op without std).
void Router::timesync_note_utc_report_locked(TimeSyncRuntime&, std::string_view, uint64_t, uint64_t, uint64_t) {}
#else
void Router::timesync_note_utc_report_locked(TimeSyncRuntime& st, std::string_view sender, uint64_t seq, uint64_t t1,
                                             uint64_t now_ns) {
    if ((seq & TIMESYNC_UTC_REPORT) == 0) return;
    const auto [offset_us, code] = timesync::decode_utc_report_word(t1);
    if (code == 127) return;
    const size_t head = st.v2.utc_reports_head;
    st.v2.utc_reports[head] = timesync::UtcReferenceReport{
        timesync::timesync_sender_tag(sender),
        ts_arith::sat_mul_i64(offset_us, 1'000),
        decode_error_code(code),
        now_ns,
    };
    st.v2.utc_reports_head = static_cast<uint8_t>((head + 1) % 4);
}
#endif

/// Sets this node's absolute-time reference measurement, sent to its source
/// in the next requests while fresh (5 s). `None` stops reporting.
void Router::set_utc_reference_offset(std::optional<std::pair<int64_t, uint64_t>> report) const {
    if (!timesync) return;
    const uint64_t now_ns = monotonic_now_ns();
    auto st = timesync->lock();
    if (report) {
        st->v2.utc_report = std::make_tuple(report->first, report->second, now_ns);
    } else {
        st->v2.utc_report.reset();
    }
}

#if SEDSNET_FEATURE_STD
/// Takes the UTC reports followers sent since the last call (oldest first).
std::vector<timesync::UtcReferenceReport> Router::take_utc_reference_reports() const {
    if (!timesync) return {};
    auto st = timesync->lock();
    const size_t head = st->v2.utc_reports_head;
    std::vector<timesync::UtcReferenceReport> out;
    for (size_t i = 0; i < 4; ++i) {
        auto& slot = st->v2.utc_reports[(head + i) % 4];
        if (slot) {
            out.push_back(*slot);
            slot.reset();
        }
    }
    return out;
}
#endif

/// Records an outgoing v2 request so its answers can be matched.
void Router::timesync_record_request_locked(TimeSyncRuntime& st, uint64_t seq, uint64_t cookie, uint64_t t1_ns) {
    Exchange ex;
    ex.used = true;
    ex.answered = false;
    ex.counter = static_cast<uint32_t>(seq & TIMESYNC_SEQ_COUNTER_MASK);
    ex.cookie = cookie;
    ex.t1_ns = t1_ns;
    st.v2.push_exchange(ex);
    TxMark mark;
    mark.state = MarkState::Queued;
    mark.response = false;
    mark.word0 = seq;
    mark.word1 = cookie;
    st.v2.push_tx_mark(mark);
}

/// Builds the response words for a request and records the response for
/// transmit stamping. `rx_ns` is the request's receive instant.
std::tuple<uint64_t, uint64_t, uint64_t, uint64_t> Router::timesync_build_response_locked(
    TimeSyncRuntime& st, std::string_view requester, uint64_t seq, uint64_t t1, uint64_t now_mono_ns,
    const timesync::TimeSyncStatus& status) {
    const uint32_t tag = timesync::timesync_sender_tag(requester);
    const auto taken = st.v2.take_rx(tag, false, seq, t1);
    const uint64_t rx_ns = taken ? taken->first : st.v2.rx_instant(now_mono_ns);
    const auto net_at = [](const TimeSyncRuntime& rt, uint64_t mono) -> std::optional<int64_t> {
        if (auto ns = rt.disciplined_clock.read_unix_ns_at(mono)) return ns;
        const auto reading = rt.clock.current_time(mono);
        if (!reading || !reading->unix_time_ms) return std::nullopt;
        return static_cast<int64_t>(
            std::min<uint64_t>(sat_mul_u64(*reading->unix_time_ms, 1'000'000), static_cast<uint64_t>(INT64_MAX)));
    };
    const int64_t t2_ns = std::max<int64_t>(net_at(st, rx_ns).value_or(static_cast<int64_t>(rx_ns)), 0);
    const uint64_t w2 = timesync::encode_v2_receive_word(
        static_cast<uint64_t>(t2_ns / 1'000), timesync_discipline::sync_state_is_synced(status.state),
        status.error_bound_ns == UINT64_MAX ? uint8_t{127} : encode_error_code(status.error_bound_ns));
    const Served* served = st.v2.served_for(tag);
    const uint64_t w3 = served ? timesync::encode_v2_transmit_word(served->counter, served->t3_net_us) : 0;
    const auto words = std::make_tuple(seq, t1, w2, w3);
    TxMark mark;
    mark.state = MarkState::Queued;
    mark.response = true;
    mark.word0 = seq;
    mark.word1 = t1;
    mark.requester_tag = tag;
    st.v2.push_tx_mark(mark);
    return words;
}

/// Handles a response from the elected source, whose packet carries
/// `src_epoch`. Returns `true` when the clock was steered.
bool Router::timesync_handle_response_locked(TimeSyncRuntime& st, std::string_view sender,
                                             std::tuple<uint64_t, uint64_t, uint64_t, uint64_t> words,
                                             std::optional<RouterSideId> side, uint64_t now_mono_ns, bool anchored,
                                             uint16_t src_epoch) {
    const auto [seq, t1, t2, t3] = words;
    if (!st.v2.source || *st.v2.source != sender) {
        // New source: the oscillator is the same, the samples are not.
        st.v2.discipline.restart_keep_frequency();
        st.v2.source = std::string(sender);
        st.v2.locked = false;
    }
    const uint32_t tag = timesync::timesync_sender_tag(sender);
    const auto taken = st.v2.take_rx(tag, true, seq, t1);
    const uint64_t t4_ns = taken ? taken->first : st.v2.rx_instant(now_mono_ns);
    const uint16_t response_len = taken ? taken->second : 0;
    if (src_epoch != st.epoch.epoch) {
        // Stamps of another time base never form a sample. A newer epoch is
        // adopted at the responder's receive stamp of this request: a lower
        // bound of its time now, so the exchanges that follow only ever move
        // the clock forward within the new epoch.
        const auto [t2_us, synced_unused, code_unused] = timesync::decode_v2_receive_word(t2);
        (void)synced_unused;
        (void)code_unused;
        const int64_t target = ts_arith::sat_mul_i64(static_cast<int64_t>(t2_us), 1'000);
        const int64_t elapsed =
            static_cast<int64_t>(std::min<uint64_t>(sat_sub_u64(now_mono_ns, t4_ns), static_cast<uint64_t>(INT64_MAX)));
        const int64_t floor_ns = static_cast<int64_t>(timesync::TIMESYNC_UTC_FLOOR_MS) * 1'000'000;
        if (src_epoch > st.epoch.epoch && (target >= floor_ns || !st.clock_anchored)) {
            const int64_t stepped = ts_arith::sat_add_i64(target, elapsed);
            const Follow followed =
                timesync_follow_locked(st, now_mono_ns, stepped, std::nullopt, src_epoch, std::nullopt, true);
            if (followed != Follow::Held) {
                st.clock_anchored = anchored && stepped >= floor_ns;
                return true;
            }
        } else {
            st.epoch.holding = src_epoch < st.epoch.epoch;
        }
        return false;
    }
    // The source is in this node's epoch: nothing to hold for.
    st.epoch.holding = false;
    // The t1 cookie is the request's monotonic ms (unless it carried a UTC
    // report): the round trip is known even when the response came too late
    // to match an exchange slot.
    if ((seq & TIMESYNC_UTC_REPORT) == 0) {
        const uint64_t round_trip_ms = sat_sub_u64(t4_ns / 1'000'000, t1);
        if (round_trip_ms <= 60'000) st.v2.last_round_trip_ms = static_cast<uint32_t>(round_trip_ms);
    }
    const uint32_t counter = static_cast<uint32_t>(seq & TIMESYNC_SEQ_COUNTER_MASK);
    size_t idx = EXCHANGES;
    for (size_t i = 0; i < EXCHANGES; ++i) {
        const Exchange& e = st.v2.exchanges[i];
        if (e.used && !e.answered && e.counter == counter && e.cookie == t1) {
            idx = i;
            break;
        }
    }
    if (idx == EXCHANGES) return false;
    const int64_t rate = st.disciplined_clock.rate_ppb();

    // `Option<Result<DisciplineSample, u64>>`: none, a sample, or the stamp
    // deficit that proves a stamp wrong.
    enum class Outcome { None, Sample, Deficit };
    Outcome outcome = Outcome::None;
    DisciplineSample sample;
    uint64_t deficit = 0;
    {
        const auto [t2_us, source_synced, code] = timesync::decode_v2_receive_word(t2);
        // A known bound passes through whole (a source more than 1 s off says
        // so); only an unknown one (code 127) stands in as 1 s.
        const uint64_t source_error_ns = code == 127 ? UNKNOWN_SOURCE_ERROR_NS : decode_error_code(code);
        {
            Exchange& ex = st.v2.exchanges[idx];
            ex.answered = true;
            ex.t4_ns = t4_ns;

            ex.t2_net_us = t2_us;
            ex.source_error_ns = source_error_ns;
            ex.response_len = response_len;
        }
        if (const auto transmit = timesync::decode_v2_transmit_word(t3)) {
            const auto [prev, t3_us] = *transmit;
            size_t prev_idx = EXCHANGES;
            for (size_t i = 0; i < EXCHANGES; ++i) {
                const Exchange& e = st.v2.exchanges[i];
                if (e.used && e.answered && static_cast<uint8_t>(e.counter & 0xFF) == prev && e.t1_ns != 0) {
                    prev_idx = i;
                    break;
                }
            }
            if (prev_idx != EXCHANGES) {
                const Exchange ex = st.v2.exchanges[prev_idx];
                st.v2.exchanges[prev_idx].used = false;
                const int64_t asymmetry = st.v2.asymmetry_ns(side, ex);
                const uint64_t min_round_trip = st.v2.min_round_trip_ns(side, ex);
                const auto path = st.v2.path_entry(side);
                const uint32_t stamp_ns = path ? path->second : 0;
                const int64_t t2_ns = ts_arith::sat_mul_i64(static_cast<int64_t>(ex.t2_net_us), 1'000);
                const int64_t t3_ns = ts_arith::sat_mul_i64(static_cast<int64_t>(t3_us), 1'000);
                if (t3_ns >= t2_ns) {
                    // Path delay (round trip less turnaround) on our stamps.
                    // Below a described physical minimum, even negative (a
                    // reply before its request), it proves one of our stamps
                    // wrong: keep the deficit as evidence and leave the
                    // exchange out; never clamp it into a direct crossing. (On
                    // an undescribed side a negative delay is dropped as
                    // before: the responder's slewing clock can cause it.)
                    const int64_t round_trip =
                        ts_arith::wrap_sub_i64(static_cast<int64_t>(ex.t4_ns), static_cast<int64_t>(ex.t1_ns));
                    const int64_t delay = ts_arith::wrap_sub_i64(
                        ts_arith::wrap_add_i64(round_trip,
                                               timesync_discipline::mul_div(round_trip, rate, 1'000'000'000)),
                        ts_arith::wrap_sub_i64(t3_ns, t2_ns));
                    const int64_t slack = 2 * int64_t{stamp_ns} +
                                          static_cast<int64_t>(timesync_discipline::TIMESYNC_MIN_DELAY_TOLERANCE_NS);
                    const int64_t floor = static_cast<int64_t>(
                        std::min<uint64_t>(min_round_trip, static_cast<uint64_t>(INT64_MAX)));
                    if (floor != 0 && delay < ts_arith::wrap_sub_i64(floor, slack)) {
                        outcome = Outcome::Deficit;
                        deficit = static_cast<uint64_t>(ts_arith::wrap_sub_i64(floor, delay));
                    } else if (auto built = timesync_discipline::exchange_sample(ex.t1_ns, t2_ns, t3_ns, ex.t4_ns,
                                                                                 ex.source_error_ns, asymmetry, rate)) {
                        sample = *built;
                        sample.min_half_delay_ns =
                            static_cast<uint32_t>(std::min<uint64_t>(min_round_trip / 2, sample.half_delay_ns));
                        sample.stamp_error_ns = stamp_ns;
                        sample.source_unsynced = !source_synced;
                        outcome = Outcome::Sample;
                    }
                }
                // else: the responder's own stamps are inconsistent.
            }
        }
    }
    switch (outcome) {
        case Outcome::None:
            return false;
        case Outcome::Deficit:
            st.v2.sub_minimum_rejects =
                st.v2.sub_minimum_rejects == UINT32_MAX ? UINT32_MAX : st.v2.sub_minimum_rejects + 1;
            st.v2.discipline.note_stamp_deficit(deficit, now_mono_ns);
            return false;
        case Outcome::Sample:
            break;
    }
    if (const auto target = st.v2.discipline.target(sample.mono_ns)) {
        const int64_t predicted = ts_arith::wrap_add_i64(static_cast<int64_t>(sample.mono_ns), sample.phi_ns);
        if (ts_arith::unsigned_abs(ts_arith::wrap_sub_i64(target->net_ns, predicted)) > 1'000'000'000) {
            // The source's own clock stepped (uptime replaced by UTC, a new
            // epoch): old samples describe a different timescale.
            st.v2.discipline.restart_keep_frequency();
        }
    }
    if (!st.v2.discipline.offer(sample)) return false;
    timesync_discipline_steer_locked(st, now_mono_ns, anchored, src_epoch);
    return true;
}

void Router::timesync_discipline_steer_locked(TimeSyncRuntime& st, uint64_t now_mono_ns, bool anchored_in,
                                              uint16_t src_epoch) {
    const auto target = st.v2.discipline.target(now_mono_ns);
    if (!target) return;
    const int64_t floor_ns = static_cast<int64_t>(timesync::TIMESYNC_UTC_FLOOR_MS) * 1'000'000;
    const bool anchored = anchored_in && target->net_ns >= floor_ns;
    const auto current = st.disciplined_clock.read_unix_ns_at(now_mono_ns);
    if (!anchored && current && *current >= floor_ns) {
        // Unanchored time never drags a clock that already reads UTC.
        return;
    }
    bool allow_step = false;
    if (!current) {
        allow_step = true;
    } else if (anchored && !st.clock_anchored) {
        // UTC replaces unanchored time at once.
        allow_step = true;
    } else {
        const uint64_t e = ts_arith::unsigned_abs(ts_arith::wrap_sub_i64(target->net_ns, *current));
        // Before first lock timestamps are marked unsynced: converge now.
        // Once locked, slew only.
        allow_step = (!st.v2.ever_locked && e > ACQUIRE_STEP_NS)
                     // The source re-anchored (a station coarse-set its UTC):
                     // the first sample of the new timescale steps.
                     || (st.v2.discipline.len() <= 1 && e > 1'000'000'000);
    }
    // A forward error beyond the step threshold steps; one as far ahead,
    // beyond what the exchange itself may be off, names a newer epoch.
    const auto bound = st.v2.discipline.error_bound_ns(now_mono_ns);
    const Follow followed =
        timesync_follow_locked(st, now_mono_ns, target->net_ns, target->rate_ppb, src_epoch, bound, allow_step);
    if (followed != Follow::Held) st.clock_anchored = anchored;
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_TIMESYNC
