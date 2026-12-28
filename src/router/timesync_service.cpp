// Port of src/router/timesync_service.rs: time sync runtime state, steering
// helpers and the time sync service loop.
#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_TIMESYNC

using timesync::TimeSyncLeader;

namespace {

/// `leader.as_ref()`.
const TimeSyncLeader* leader_ptr(const std::optional<TimeSyncLeader>& leader) {
    return leader ? &*leader : nullptr;
}

/// `st.remote_sources.retain(|_, src| now.saturating_sub(src.last_sample_mono_ms) <= timeout_ms)`.
void retain_live_remote_sources(TimeSyncRuntime& st, uint64_t now_ms) {
    const uint64_t timeout_ms = st.cfg ? st.cfg->source_timeout_ms : 0;
    for (auto it = st.remote_sources.begin(); it != st.remote_sources.end();) {
        if (sat_sub_u64(now_ms, it->second->last_sample_mono_ms) <= timeout_ms) {
            ++it;
        } else {
            it = st.remote_sources.erase(it);
        }
    }
}

}  // namespace

TimeSyncRuntime::TimeSyncRuntime(std::optional<timesync::TimeSyncConfig> config,
                                 std::shared_ptr<std::atomic<uint16_t>> shared_epoch)
    : cfg(config),
      tracker(config ? std::optional<timesync::TimeSyncTracker>(timesync::TimeSyncTracker::make(*config))
                     : std::nullopt),
      clock(),
      disciplined_clock(timesync::SlewedNetworkClock::make(config ? config->max_slew_ppm
                                                                  : timesync::TimeSyncConfig{}.max_slew_ppm)),
      remote_sources(),
      next_seq(1),
      next_announce_mono_ms(0),
      next_request_mono_ms(0),
      pending_request(std::nullopt),
      clock_anchored(false),
      v2(),
      epoch(std::move(shared_epoch)),
      leader_scratch(std::nullopt) {}

bool Router::timesync_following_remote_locked(const TimeSyncRuntime& st, uint64_t now_ms, uint64_t now_ns) {
    const bool usable = timesync_has_usable_time_locked(st, now_ns);
    return st.tracker.has_value() && st.tracker->leader_is_remote(now_ms, usable);
}

void Router::reconcile_pending_timesync_request_locked(TimeSyncRuntime& st,
                                                       const std::optional<TimeSyncLeader>& leader, uint64_t now_ms) {
    std::optional<std::string_view> active_remote;
    if (leader && leader->is_remote()) active_remote = std::string_view(leader->remote.sender);
    bool should_clear = false;
    if (st.pending_request) {
        const PendingTimeSyncRequest& pending = *st.pending_request;
        const bool other_source = !active_remote || *active_remote != std::string_view(pending.source);
        uint64_t limit = 0;
        if (st.cfg) {
            // A lost exchange must not block the next one for the whole
            // source timeout: wait two round trips.
            const uint64_t hi = std::max<uint64_t>(st.cfg->source_timeout_ms, 1'000);
            const uint64_t wait = sat_add_u64(sat_mul_u64(st.v2.last_round_trip_ms_value(), 2), 500);
            limit = std::clamp<uint64_t>(wait, 1'000, hi);
        }
        should_clear = other_source || now_ms < pending.t1_mono_ms || sat_sub_u64(now_ms, pending.t1_mono_ms) > limit;
    }
    if (should_clear) {
        // The next request still keeps its interval (never more requests
        // outstanding than the round trip allows).
        st.pending_request.reset();
    }
}

/// Steps an unanchored disciplined clock onto a local UTC reference and
/// publishes the local candidate quality to the tracker.
bool Router::timesync_local_quality_locked(TimeSyncRuntime& st, uint64_t now_mono_ns, std::string_view sender) {
    std::optional<uint64_t> reference;
    {
        const auto& remote = st.remote_sources;
        reference = st.clock.current_unix_ms_filtered(now_mono_ns, [&](std::string_view name) {
            return name != timesync::INTERNAL_TIMESYNC_SOURCE_ID && remote.find(name) == remote.end();
        });
        if (reference && *reference < timesync::TIMESYNC_UTC_FLOOR_MS) reference.reset();
    }
    st.v2.local_reference = reference.has_value();
    if (reference && !st.clock_anchored) {
        const uint64_t unix_ms = *reference;
        const auto current = st.disciplined_clock.read_unix_ms(now_mono_ns);
        if (!current) {
            st.disciplined_clock.step_unix_ms(now_mono_ns, unix_ms);
        } else if (ts_arith::abs_diff_u64(*current, unix_ms) > timesync::TIMESYNC_STEP_THRESHOLD_MS) {
            // Unanchored time replaced by UTC: a new time base.
            const int64_t target_ns = ts_arith::ms_to_ns_clamped(unix_ms);
            timesync_local_step_locked(st, now_mono_ns, target_ns, timesync::TimeSyncStepReason::UtcAnchor);
        }
        st.clock_anchored = true;
    }
    // A node disciplined from an anchored source keeps carrying UTC when that
    // source goes away: it may lead (holdover/bridge) as anchored. Only while
    // no anchored remote is available (otherwise UTC learned from that remote
    // would outrank it) and while the holdover bound is still within the lock
    // threshold.
    bool anchored_remote = false;
    if (st.tracker) {
        const timesync::TimeSyncSource* src = st.tracker->best_active_source(now_mono_ns / 1'000'000);
        anchored_remote = src != nullptr && src->quality().anchored;
    }
    const bool held_utc = st.clock_anchored && st.v2.is_locked() && !st.v2.discipline_is_empty() && !anchored_remote;
    bool anchored = false;
    if (reference.has_value() || held_utc) {
        const auto unix_ms = st.disciplined_clock.read_unix_ms(now_mono_ns);
        anchored = unix_ms.has_value() && *unix_ms >= timesync::TIMESYNC_UTC_FLOOR_MS;
    }
    if (st.tracker) {
        st.tracker->set_local_time_anchored(anchored);
        st.tracker->set_local_sender(sender);
    }
    return anchored;
}

/// Steers toward the elected remote's announced time (`src_epoch` is the
/// epoch its announce carried). UTC replaces unanchored time with a step;
/// unanchored time never drags a clock that already reads plausible UTC.
/// Announced time lags the truth by its queueing, so it may step a clock
/// forward or into a newer epoch, but never names a divergence.
void Router::timesync_steer_remote_locked(TimeSyncRuntime& st, uint64_t now_mono_ns, uint64_t target_ms,
                                          bool anchored_in, uint16_t src_epoch) {
    const bool anchored = anchored_in && target_ms >= timesync::TIMESYNC_UTC_FLOOR_MS;
    const auto current = st.disciplined_clock.read_unix_ms(now_mono_ns);
    const int64_t target_ns = ts_arith::ms_to_ns_clamped(target_ms);
    if (!st.disciplined_clock.is_initialized()) {
        if (src_epoch < st.epoch.epoch) {
            st.epoch.holding = true;
            return;
        }
        st.disciplined_clock.steer_unix_ms(now_mono_ns, target_ms);
        st.clock_anchored = anchored;
        if (src_epoch > st.epoch.epoch) {
            timesync_epoch_changed_locked(st, src_epoch, 0, timesync::TimeSyncStepReason::SourceEpoch, now_mono_ns);
        }
    } else if (anchored || target_ms >= timesync::TIMESYNC_UTC_FLOOR_MS || !current ||
               *current < timesync::TIMESYNC_UTC_FLOOR_MS) {
        // UTC replacing unanchored time steps (5 s, or the configured step
        // threshold when smaller).
        const bool allow_step =
            anchored && !st.clock_anchored &&
            (!current || ts_arith::abs_diff_u64(*current, target_ms) > timesync::TIMESYNC_STEP_THRESHOLD_MS);
        const Follow followed =
            timesync_follow_locked(st, now_mono_ns, target_ns, std::nullopt, src_epoch, std::nullopt, allow_step);
        if (followed != Follow::Held) st.clock_anchored = anchored;
    }
}

/// Returns the announce priority word and upstream side while this node may
/// re-serve its elected remote downstream at the next stratum.
std::optional<std::pair<uint64_t, RouterSideId>> Router::timesync_reserve_locked(const TimeSyncRuntime& st,
                                                                                const TimeSyncLeader* leader,
                                                                                uint64_t now_mono_ns,
                                                                                bool multi_side) {
    if (leader == nullptr || !leader->is_remote()) return std::nullopt;
    const timesync::TimeSyncSource& remote = leader->remote;
    auto it = st.remote_sources.find(std::string_view(remote.sender));
    if (it == st.remote_sources.end() || !it->second->side.has_value()) return std::nullopt;
    const RouterSideId side = *it->second->side;
    const auto current = st.disciplined_clock.read_unix_ms(now_mono_ns);
    if (!current) return std::nullopt;
    const timesync::TimeSyncQuality quality = remote.quality();
    if (!(multi_side && quality.stratum < timesync::TIMESYNC_MAX_STRATUM)) return std::nullopt;
    const uint64_t word = timesync::encode_timesync_priority(timesync::TimeSyncQuality{
        quality.anchored && st.clock_anchored && *current >= timesync::TIMESYNC_UTC_FLOOR_MS,
        static_cast<uint8_t>(quality.stratum + 1),
        quality.priority,
        timesync::timesync_sender_tag(remote.sender),
    });
    return std::make_pair(word, side);
}

bool Router::timesync_has_multiple_sides() const {
    auto st = state.lock();
    size_t present = 0;
    for (const auto& side : st->sides.get()) {
        if (side.has_value() && ++present > 1) return true;
    }
    return false;
}

#endif  // SEDSNET_FEATURE_TIMESYNC

/// Helper function for relay_send.
Result<void> Router::enqueue_to_sides(RouterItem data, std::optional<RouterSideId> exclude, bool ignore_local) const {
    SEDS_TRY_ASSIGN(auto cleared, clear_intermediate_hop_targets(std::move(data), true));
    if (!cleared) return Ok();
    RouterItem item = std::move(*cleared);
    SEDS_TRY_ASSIGN(auto planned, remote_side_plan_locked(item, exclude));
    auto& [plan, st] = planned;
    SEDS_TRY_ASSIGN(const DataType ty, item_data_type(item));
    uint8_t priority = 0;
    if (st->is_managed_variable(ty.as_u32())) {
        priority = transport_priority(DataType::MANAGED_VARIABLE_VALUE);
    } else {
        SEDS_TRY_ASSIGN(priority, router_item_priority(item));
    }

    for (const RouterSideId idx : plan.as_slice()) {
        TxQueued queued;
        queued.disposable = TX_FRESH;
        queued.item = RouterTxItem::ToSide{exclude, idx, item};
        queued.ignore_local = ignore_local;
        queued.priority = priority;
        queued.delivery_state = QueuedDelivery::Untracked;
        queued.accepted_type = 0;
        queued.deferred_since_ms = 0;
        queued.retry_after_ms = 0;
        SEDS_TRY(st->push_transmit(std::move(queued)));
    }

    return Ok();
}

#if SEDSNET_FEATURE_TIMESYNC

/// Timestamp of a time sync request carrying `epoch`. A relay that passes a
/// follower's newer epoch upstream stamps 0: its own clock is not in that
/// epoch's time base, so its stamp must not let the leader conclude that the
/// bases agree (the leader then names a newer epoch of its own).
uint64_t Router::timesync_request_stamp(uint16_t epoch) const {
    if (epoch > network_time_epoch()) return 0;
    return packet_timestamp_ms();
}

/// Network time and its epoch for an announce (monotonic time and epoch 0
/// before network time exists).
std::pair<uint64_t, uint16_t> Router::timesync_announce_stamp() const {
    if (auto stamp = network_time_ms_with_epoch()) return *stamp;
    return std::make_pair(monotonic_now_ms(), network_time_epoch());
}

/// A time sync packet stamped with `epoch`: the epoch its payload times were
/// taken in (requests carry the newest epoch this node knows of).
Result<Packet> Router::timesync_packet(DataType ty, std::span<const uint64_t> words, uint64_t timestamp,
                                       uint16_t epoch) const {
    const SharedStr sender = sender_arc();
    // Time sync packets take their nonce from their own counter, 128..=16383
    // in turn (two ULEB128 bytes; a hashed packet nonce takes up to three),
    // so a time sync response stays as small as a frame allows with the
    // epoch, and no two of the last 16256 time sync packets of this node
    // share a nonce (receipt IDs stay distinct). Time sync packets are never
    // sealed end to end (internal control traffic; the frame encoder refuses
    // it), so this nonce never feeds an AEAD nonce.
    const DataEndpoint endpoints[1] = {DataEndpoint::TIME_SYNC};
    SEDS_TRY_ASSIGN(Packet pkt, Packet::make(ty, endpoints, sender.view(), timestamp, encode_slice_le(words)));
    const uint16_t nonce = next_timesync_nonce();
    return std::move(pkt).with_nonce(nonce).with_time_epoch(epoch);
}

Result<void> Router::queue_internal_timesync_response(uint64_t seq, uint64_t t1_mono_ms, uint64_t t2_network_ms,
                                                      uint64_t t3_network_ms, std::optional<RouterSideId> dst,
                                                      bool called_from_queue, uint16_t epoch) const {
    const uint64_t words[4] = {seq, t1_mono_ms, t2_network_ms, t3_network_ms};
    SEDS_TRY_ASSIGN(Packet pkt,
                    timesync_packet(DataType::TIME_SYNC_RESPONSE, words, packet_timestamp_ms(), epoch));
    if (dst) {
        return emit_internal_tx(RouterTxItem::ToSide{std::nullopt, *dst, RouterItem::from_packet(std::move(pkt))},
                                true, called_from_queue);
    }
    return emit_internal_tx(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))}, true,
                            called_from_queue);
}

Result<void> Router::queue_internal_timesync_to_sides(DataType ty, std::span<const uint64_t> words,
                                                      std::span<const RouterSideId> sides, uint64_t timestamp,
                                                      uint16_t epoch) const {
    SEDS_TRY_ASSIGN(Packet pkt, timesync_packet(ty, words, timestamp, epoch));
    for (const RouterSideId dst : sides) {
        SEDS_TRY(emit_internal_tx(RouterTxItem::ToSide{std::nullopt, dst, RouterItem::from_packet(pkt)}, true, true));
    }
    return Ok();
}

/// Runs one time sync maintenance cycle and queues any required announce or
/// request packets.
///
/// The elected leader announces on every side. A node following a remote
/// re-serves it at the next stratum only on its other sides, and requests
/// time from that remote on the side its announces arrive from.
Result<bool> Router::poll_timesync() const {
    if (!timesync) return false;

    const uint64_t now_ms = monotonic_now_ms();
    const uint64_t now_ns = monotonic_now_ns();
    const SharedStr sender = sender_arc();
    const bool multi_side = timesync_has_multiple_sides();
    bool queued_any = false;
    std::optional<uint64_t> announce_priority;
    std::optional<std::pair<uint64_t, RouterSideId>> reserve;
    // (seq, t1 cookie, side, epoch)
    std::optional<std::tuple<uint64_t, uint64_t, std::optional<RouterSideId>, uint16_t>> request;

    {
        auto guard = timesync->lock();
        TimeSyncRuntime& st = *guard;
        st.clock.prune_expired(now_ms);
        retain_live_remote_sources(st, now_ms);
        if (!st.cfg) return false;
        const timesync::TimeSyncConfig cfg = *st.cfg;

        const bool local_anchored = timesync_local_quality_locked(st, now_ns, sender.view());
        const bool has_usable_time = timesync_has_usable_time_locked(st, now_ns);
        std::optional<TimeSyncLeader> leader = std::move(st.leader_scratch);
        st.leader_scratch.reset();
        std::optional<uint64_t> announce_prio;
        if (st.tracker) {
            announce_prio = st.tracker->poll_election(now_ms, has_usable_time, leader);
        } else {
            leader.reset();
        }
        reconcile_pending_timesync_request_locked(st, leader, now_ms);

        if (leader && leader->is_remote() && !st.v2.has_samples_from(leader->remote.sender)) {
            timesync_steer_projected_locked(st, leader->remote, now_ms, now_ns);
        }
        (void)timesync_status_locked(st, leader_ptr(leader), now_ns);

        if (now_ms >= st.next_announce_mono_ms) {
            if (announce_prio) {
                announce_priority = timesync::encode_timesync_priority(timesync::TimeSyncQuality{
                    local_anchored,
                    0,
                    *announce_prio,
                    0,
                });
                const uint64_t interval = timesync_next_announce_interval_locked(st, cfg.announce_interval_ms);
                st.next_announce_mono_ms = sat_add_u64(now_ms, interval);
            } else if (auto found = timesync_reserve_locked(st, leader_ptr(leader), now_ns, multi_side)) {
                reserve = found;
                const uint64_t interval = timesync_next_announce_interval_locked(st, cfg.announce_interval_ms);
                st.next_announce_mono_ms = sat_add_u64(now_ms, interval);
            }
        }

        if (leader && leader->is_remote() && now_ms >= st.next_request_mono_ms && !st.pending_request) {
            const timesync::TimeSyncSource& remote = leader->remote;
            uint64_t seq = st.next_seq & timesync::TIMESYNC_SEQ_COUNTER_MASK;
            st.next_seq = std::max<uint64_t>((seq + 1) & timesync::TIMESYNC_SEQ_COUNTER_MASK, 1);
            // A request on a known side names its target so other servers on
            // a shared segment stay silent. Legacy servers echo the word.
            std::optional<RouterSideId> side;
            if (auto it = st.remote_sources.find(std::string_view(remote.sender)); it != st.remote_sources.end()) {
                side = it->second->side;
            }
            if (side) seq = (uint64_t{timesync::timesync_sender_tag(remote.sender)} << 32) | seq;
            // A follower whose bound is tight exchanges less often: the
            // learned frequency carries the clock between samples and the
            // radio is busy. One still acquiring, or whose bound grew (lost
            // or queued exchanges, a step), asks twice as often.
            uint64_t interval = 0;
            const auto bound = st.v2.bound_ns(now_ns);
            if (st.v2.is_locked() && bound && *bound <= RELAXED_REQUEST_BOUND_NS) {
                interval = sat_mul_u64(cfg.request_interval_ms, LOCKED_REQUEST_DIVISOR);
            } else if (st.v2.is_locked()) {
                interval = cfg.request_interval_ms;
            } else {
                interval = std::max<uint64_t>(cfg.request_interval_ms / 2, FAST_REQUEST_MIN_MS);
            }
            // Never more requests outstanding than the round trip allows.
            interval = std::max(interval, st.v2.last_round_trip_ms_value());
            st.next_request_mono_ms = sat_add_u64(now_ms, interval);
            // A fresh absolute-time report rides in the t1 cookie word.
            const auto [req_seq, cookie] = timesync_request_cookie_locked(st, seq, now_ms, now_ns);
            timesync_record_request_locked(st, req_seq, cookie, now_ns);
            st.pending_request = PendingTimeSyncRequest{req_seq, cookie, remote.sender};
            request = std::make_tuple(req_seq, cookie, side, timesync_request_epoch_locked(st));
        }
        st.leader_scratch = std::move(leader);
    }

    if (announce_priority) {
        const auto [time_ms, epoch] = timesync_announce_stamp();
        const uint64_t words[2] = {*announce_priority, time_ms};
        SEDS_TRY_ASSIGN(Packet pkt, timesync_packet(DataType::TIME_SYNC_ANNOUNCE, words, time_ms, epoch));
        SEDS_TRY(tx_queue_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))}));
        queued_any = true;
    }
    if (reserve) {
        const auto [priority, upstream] = *reserve;
        std::vector<RouterSideId> sides;
        {
            auto st = state.lock();
            for (const RouterSideId side :
                 eligible_side_ids_locked(*st, std::nullopt, DataType::TIME_SYNC_ANNOUNCE, false)) {
                if (side != upstream) sides.push_back(side);
            }
        }
        if (!sides.empty()) {
            const auto [time_ms, epoch] = timesync_announce_stamp();
            const uint64_t words[2] = {priority, time_ms};
            SEDS_TRY(queue_internal_timesync_to_sides(DataType::TIME_SYNC_ANNOUNCE, words, sides, time_ms, epoch));
            queued_any = true;
        }
    }
    if (request) {
        const auto& [seq, t1_mono_ms, side, epoch] = *request;
        if (side) {
            const uint64_t words[2] = {seq, t1_mono_ms};
            const RouterSideId dst[1] = {*side};
            SEDS_TRY(queue_internal_timesync_to_sides(DataType::TIME_SYNC_REQUEST, words, dst,
                                                      timesync_request_stamp(epoch), epoch));
        } else {
            SEDS_TRY(queue_internal_timesync_request(seq, t1_mono_ms, true, epoch));
        }
        queued_any = true;
    }

    return queued_any;
}

Result<bool> Router::handle_internal_timesync_packet(const Packet& pkt, std::optional<RouterSideId> src,
                                                     bool called_from_queue) const {
    const auto cfg_opt = cfg.timesync_config();
    if (!cfg_opt) {
        SEDS_TRY_ASSIGN(const bool route, should_route_remote(RouterItem::from_packet(pkt), src));
        if (route) SEDS_TRY(relay_send(RouterItem::from_packet(pkt), src, called_from_queue));
        return true;
    }
    const timesync::TimeSyncConfig ts_cfg = *cfg_opt;

    const uint64_t now_mono_ms = monotonic_now_ms();
    const uint64_t now_mono_ns = monotonic_now_ns();
    const SharedStr sender = sender_arc();
    const bool multi_side = timesync_has_multiple_sides();
    const NodeAddress local_address = state.lock()->local_address.address;
    // (seq, t1, t2, t3, dst, epoch)
    std::optional<std::tuple<uint64_t, uint64_t, uint64_t, uint64_t, std::optional<RouterSideId>, uint16_t>> response;
    bool poll_after = false;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    // An answered exchange times its side's round trip.
    std::optional<std::pair<RouterSideId, uint64_t>> path_round_trip;
#endif

    {
        // "local time service enabled"
        auto guard = timesync->lock();
        TimeSyncRuntime& st = *guard;
        st.clock.prune_expired(now_mono_ms);
        retain_live_remote_sources(st, now_mono_ms);
        timesync_local_quality_locked(st, now_mono_ns, sender.view());
        const bool has_usable_time = timesync_has_usable_time_locked(st, now_mono_ns);
        if (!st.tracker) return true;

        const DataType ty = pkt.data_type();
        if (ty == DataType::TIME_SYNC_ANNOUNCE) {
            SEDS_TRY_ASSIGN(const timesync::TimeSyncAnnounceFields ann, timesync::decode_timesync_announce(pkt));
            const timesync::TimeSyncQuality quality = timesync::decode_timesync_quality(ann.priority, ann.time_ms);
            // Stage all three new records/keys before changing leader, sample
            // cache or current time. A refused allocation drops only this
            // update, preserving every prior source.
            SEDS_TRY_ASSIGN(auto tracker_update, st.tracker->prepare_source(pkt.sender(), ann, now_mono_ms));
            SEDS_TRY_ASSIGN(auto remote_update,
                            peer_record::prepare(st.remote_sources, pkt.sender(),
                                                 RemoteTimeSyncSource{now_mono_ms, ann.time_ms, src, pkt.time_epoch()}));
            SEDS_TRY_ASSIGN(auto clock_update,
                            st.clock.prepare_source(pkt.sender(), quality.priority,
                                                    timesync::PartialNetworkTime::from_unix_ms(ann.time_ms),
                                                    now_mono_ms, now_mono_ns, ts_cfg.source_timeout_ms));
            remote_update.commit(st.remote_sources);
            st.clock.commit_source(std::move(clock_update));
            bool leader_is_sender = false;
            {
                timesync::TimeSyncTracker& tracker = *st.tracker;
                tracker.commit_source(std::move(tracker_update));
                const auto leader = tracker.leader(now_mono_ms, has_usable_time);
                leader_is_sender = leader && leader->is_remote() && leader->remote.sender == pkt.sender();
            }
            const bool should_steer = leader_is_sender && (!st.v2.has_samples_from(pkt.sender())
                                                           // UTC replacing unanchored time is taken from the
                                                           // announce at once, as before.
                                                           || (quality.anchored && !st.clock_anchored)
                                                           // So is a new epoch: the source stepped.
                                                           || pkt.time_epoch() > st.epoch.epoch);
            if (should_steer) {
                timesync_steer_remote_locked(st, now_mono_ns, ann.time_ms, quality.anchored, pkt.time_epoch());
            }
            poll_after = true;
        } else if (ty == DataType::TIME_SYNC_REQUEST) {
            SEDS_TRY_ASSIGN(const timesync::TimeSyncRequestFields req, timesync::decode_timesync_request(pkt));
            const uint32_t target = static_cast<uint32_t>(req.seq >> 32);
            bool should_serve = false;
            {
                const timesync::TimeSyncTracker& tracker = *st.tracker;
                const auto leader = tracker.leader(now_mono_ms, has_usable_time);
                should_serve = tracker.should_serve(now_mono_ms, has_usable_time) ||
                               timesync_reserve_locked(st, leader_ptr(leader), now_mono_ns, multi_side).has_value();
            }
            should_serve = should_serve && (target == 0 || target == timesync::timesync_sender_tag(sender.view()) ||
                                            target == local_address);
            if (should_serve) {
                std::optional<TimeSyncLeader> leader;
                if (st.tracker) leader = st.tracker->leader(now_mono_ms, has_usable_time);
                // A follower in a newer epoch: the leader adopts it, a relay
                // passes it upstream.
                if (leader && leader->is_local()) {
                    timesync_leader_note_request_epoch_locked(st, pkt.time_epoch(), pkt.timestamp(), now_mono_ns,
                                                              true);
                } else if (pkt.time_epoch() > st.epoch.epoch) {
                    timesync_note_subtree_epoch_locked(st, pkt.time_epoch(), now_mono_ns);
                }
                const timesync::TimeSyncStatus status = timesync_status_locked(st, leader_ptr(leader), now_mono_ns);
                timesync_note_utc_report_locked(st, pkt.sender(), req.seq, req.t1_ms, now_mono_ns);
                const auto [seq, t1, t2, t3] =
                    timesync_build_response_locked(st, pkt.sender(), req.seq, req.t1_ms, now_mono_ns, status);
                response = std::make_tuple(seq, t1, t2, t3, src, st.epoch.epoch);
            }
        } else if (ty == DataType::TIME_SYNC_RESPONSE) {
            SEDS_TRY_ASSIGN(const timesync::TimeSyncResponseFields resp, timesync::decode_timesync_response(pkt));
            std::optional<timesync::TimeSyncQuality> source_quality;
            if (st.tracker) {
                const auto leader = st.tracker->leader(now_mono_ms, has_usable_time);
                if (leader && leader->is_remote() && leader->remote.sender == pkt.sender()) {
                    source_quality = leader->remote.quality();
                }
            }
            if (source_quality) {
                const timesync::TimeSyncQuality quality = *source_quality;
                const bool answered = st.pending_request && st.pending_request->seq == resp.seq &&
                                      st.pending_request->t1_mono_ms == resp.t1_ms &&
                                      st.pending_request->source == pkt.sender();
                if (answered) {
                    st.pending_request.reset();
#if SEDSNET_FEATURE_PATH_ESTIMATION
                    if ((resp.seq & timesync::TIMESYNC_UTC_REPORT) == 0 && src) {
                        path_round_trip = std::make_pair(*src, sat_sub_u64(now_mono_ms, resp.t1_ms));
                    }
#endif
                }
                const bool steered = timesync_handle_response_locked(
                    st, pkt.sender(), std::make_tuple(resp.seq, resp.t1_ms, resp.t2_ms, resp.t3_ms), src, now_mono_ns,
                    quality.anchored, pkt.time_epoch());
                const uint16_t epoch = st.epoch.epoch;
                if (steered) {
                    if (const auto now_unix_ms = st.disciplined_clock.read_unix_ms(now_mono_ns)) {
                        if (auto it = st.remote_sources.find(pkt.sender()); it != st.remote_sources.end()) {
                            RemoteTimeSyncSource& remote = *it->second;
                            remote.last_sample_mono_ms = now_mono_ms;
                            remote.sample_unix_ms = *now_unix_ms;
                            remote.epoch = epoch;
                        }
                    }
                }
            }
        }
    }

#if SEDSNET_FEATURE_PATH_ESTIMATION
    if (path_round_trip && path_round_trip->second <= 60'000) {
        const auto [side, rtt_ms] = *path_round_trip;
        auto st = state.lock();
        if (auto it = st->adaptive_route_stats.find(side); it != st->adaptive_route_stats.end()) {
            it->second.note_round_trip(sat_mul_u64(rtt_ms, 1'000), now_mono_ms);
        }
#if SEDSNET_FEATURE_STD
        note_destination_round_trip_locked(*st, sender_hash(pkt.sender()), pkt.sender(), side,
                                           sat_mul_u64(rtt_ms, 1'000), now_mono_ms, "timesync");
#endif
    }
#endif
    if (response) {
        const auto& [seq, t1, t2, t3, dst, epoch] = *response;
        SEDS_TRY(queue_internal_timesync_response(seq, t1, t2, t3, dst, called_from_queue, epoch));
    }
    if (poll_after) {
        SEDS_TRY(memory_admission::allow_drain(poll_timesync()));
    }
    // Time sync is hop-by-hop: this node re-serves its elected source
    // downstream instead of relaying announces, requests or responses.
    return true;
}

#endif  // SEDSNET_FEATURE_TIMESYNC

}  // namespace sedsnet::router
