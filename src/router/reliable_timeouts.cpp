// Port of src/router/reliable_timeouts.rs: hop-by-hop and end-to-end
// reliable timeout processing.
#include "small_map.hpp"
#include <algorithm>
#include <set>
#include <tuple>

#include "memory_admission.hpp"
#include "router.hpp"

namespace sedsnet::router {

namespace {

/// `VecDeque::retain`.
template <class T, class F>
void deque_retain(VecDeque<T>& deque, F keep) {
    size_t i = 0;
    while (i < deque.len()) {
        if (keep(deque[i])) {
            ++i;
        } else {
            (void)deque.remove(i);
        }
    }
}

}  // namespace

Result<void> Router::process_reliable_timeouts_at(uint64_t now) const {
    std::vector<std::tuple<RouterSideId, DataType, uint32_t>> requeue;
    bool failed_ordered = false;
    // Ordered hops that just gave up: (side, type, probe sequence, the first
    // given-up frame). Probes are built outside Core.
    std::vector<std::tuple<RouterSideId, DataType, uint32_t, SharedBytes>> resyncs;

    {
        auto st = state.lock();
        if (st->reliable_tx.empty()) return Ok();

        RouterInner& inner = st.get();
        for (auto& [key, tx_state] : inner.reliable_tx) {
            const RouterSideId side = key.first;
            std::optional<DataType> ty_opt = DataType::try_from_u32(key.second);
            if (!ty_opt) continue;
            const DataType ty = *ty_opt;
            const uint64_t interval = config::runtime_reliable_retransmit_ms();
            if (tx_state.resync) {
                const HopResync resync = *tx_state.resync;
                if (resync.ack && now - resync.ack_at_ms >= interval) {
                    // ACKs have settled: resume right after the receiver's last
                    // delivered sequence.
                    uint32_t next = *resync.ack + 1;
                    tx_state.next_seq = next == 0 ? 1 : next;
                    tx_state.resync.reset();
                    tx_state.sent.clear();
                    tx_state.sent_order.clear();
                    continue;
                }
                // Re-send the probe with backoff (up to 8 intervals), and never
                // give up on it: it only asks where the receiver is.
                auto probe = tx_state.sent.find(resync.probe);
                if (probe != tx_state.sent.end() && !probe->second.queued) {
                    uint32_t retries = probe->second.retries == UINT32_MAX ? UINT32_MAX : probe->second.retries + 1;
                    uint64_t steps = std::min<uint64_t>(retries, 8);
                    if (now >= probe->second.offer_stamp + sat_mul_u64(interval, steps)) {
                        requeue.emplace_back(side, ty, resync.probe);
                    }
                }
                continue;
            }
            std::vector<uint32_t> sent_order(tx_state.sent_order.begin(), tx_state.sent_order.end());
            for (uint32_t seq : sent_order) {
                auto sent_it = tx_state.sent.find(seq);
                if (sent_it == tx_state.sent.end()) continue;
                ReliableSent& sent = sent_it->second;
                if (sent.queued || (!first_hop_offer_pending(sent.first_offer) && now < sent.offer_stamp + interval)) {
                    continue;
                }
                if (sent.partial_acked) {
                    // A partial ACK normally arrives with a request for the
                    // missing sequence. If that request is itself lost,
                    // retaining this flag forever pins the history entry and
                    // eventually rejects unrelated traffic with `reliable
                    // history full`. Give the request one retry interval, then
                    // resume normal bounded retransmission.
                    sent.partial_acked = false;
                    sent.offer_stamp = now;
                    continue;
                }
                if (sent.retries >= config::runtime_reliable_max_retries()) {
                    bool ordered = reliable_mode(ty) == ReliableMode::Ordered;
                    diagnostics::ExhaustedReliable exhausted;
                    exhausted.data_type = ty;
                    exhausted.packet_id = static_cast<uint64_t>(seq);
                    exhausted.ordered = ordered;
                    exhausted.end_to_end = false;
#if SEDSNET_FEATURE_STD
                    note_exhausted(inner.reliable_exhausted, inner.exhausted_recent, exhausted);
#else
                    note_exhausted(inner.reliable_exhausted, exhausted);
#endif
                    if (ordered) {
                        // The frames in flight are given up and reported once.
                        // The stream resynchronises (`HopResync`) instead of
                        // failing for good; the probe is the first given-up
                        // frame one sequence lower.
                        const uint32_t* front = tx_state.sent_order.front();
                        uint32_t base = front != nullptr ? *front : seq;
                        std::optional<SharedBytes> first;
                        auto base_it = tx_state.sent.find(base);
                        if (base_it != tx_state.sent.end()) first = base_it->second.bytes;
                        tx_state.sent.clear();
                        tx_state.sent_order.clear();
                        std::erase_if(requeue, [&](const auto& r) {
                            return !(std::get<0>(r) != side || std::get<1>(r) != ty);
                        });
                        if (first) {
                            uint32_t probe_seq = base - 1;
                            tx_state.resync = HopResync{probe_seq, std::nullopt, 0};
                            resyncs.emplace_back(side, ty, probe_seq, std::move(*first));
                        } else {
                            tx_state.next_seq = 0;
                        }
                        failed_ordered = true;
                        break;
                    }
                    tx_state.sent.erase(seq);
                    deque_retain(tx_state.sent_order, [&](const uint32_t& existing) { return existing != seq; });
                    continue;
                }
                requeue.emplace_back(side, ty, seq);
            }
        }
        // Each hop timeout is loss evidence for its link.
#if SEDSNET_FEATURE_PATH_ESTIMATION
        for (const auto& r : requeue) {
            auto stats = st->adaptive_route_stats.find(std::get<0>(r));
            if (stats != st->adaptive_route_stats.end()) stats->second.note_hop_loss(now);
        }
#endif
    }

    for (auto& [side, ty, probe, first] : resyncs) install_hop_probe(side, ty, probe, first, now);

    std::optional<TelemetryError> requeue_error;
    for (const auto& [side, ty, seq] : requeue) {
        Result<void> r = queue_reliable_retransmit(side, ty, seq, true);
        if (r.is_err() && !requeue_error) requeue_error = std::move(r).error();
    }

    // Do not mask the one transition notification behind an unrelated replay
    // queue refusal after the failed stream has been retired.
    if (failed_ordered) return Err(TelemetryError::HandlerError("ordered hop delivery exhausted retries"));
    if (requeue_error) return Err(std::move(*requeue_error));
    return Ok();
}

Result<void> Router::process_queue_pass_timeouts(uint64_t now) const {
#if SEDSNET_FEATURE_STD
    auto progress = retry_write_progress();
#endif
    {
        auto st = state.lock();
        // Hop streams keep their state between packets; one with nothing in
        // flight and no resync has nothing to time out.
        bool hop_idle = true;
        for (const auto& [key, tx_state] : st->reliable_tx) {
            if (!(tx_state.sent.empty() && !tx_state.resync.has_value())) {
                hop_idle = false;
                break;
            }
        }
        if (hop_idle && st->end_to_end_reliable_tx.empty()) {
            // Nothing in flight on any hop: the hop service does nothing. No
            // pending delivery: drained-write progress matches nothing and no
            // ordered successor can be released; only pruning remains.
            if (prune_discovery_routes_locked(st.get(), now)) {
                note_discovery_topology_change_locked(st.get(), now);
                SEDS_TRY(memory_admission::allow_drain(reconcile_end_to_end_reliable_destinations_locked(st.get())));
            }
            return Ok();
        }
    }
    SEDS_TRY(memory_admission::allow_drain(process_reliable_timeouts_at(now)));
#if SEDSNET_FEATURE_STD
    return memory_admission::allow_drain(process_end_to_end_reliable_timeouts_at(now, std::move(progress)));
#else
    return memory_admission::allow_drain(process_end_to_end_reliable_timeouts_at(now));
#endif
}

#if SEDSNET_FEATURE_STD
Result<void> Router::process_end_to_end_reliable_timeouts_at(
    uint64_t now, std::pair<std::vector<std::pair<uint64_t, uint64_t>>, std::vector<uint64_t>> progress) const {
#else
Result<void> Router::process_end_to_end_reliable_timeouts_at(uint64_t now) const {
#endif
    std::vector<uint64_t> requeue;
    OrdSet<uint32_t> failed_ordered_types;
    // Ordered types whose exhausted head was a segment proxy's cohort, with
    // the owners that missed it (see below).
    std::vector<std::pair<uint32_t, std::vector<uint64_t>>> proxy_gaps;
    std::vector<uint64_t> silenced;
#if SEDSNET_FEATURE_STD
    std::vector<std::pair<uint64_t, uint64_t>> drained = std::move(progress.first);
    std::vector<uint64_t> held = std::move(progress.second);
#endif

    {
        auto st = state.lock();
        // Urgent traffic (the ABORT class) keeps the handoff-based clock: it
        // never re-sends later than before drain tracking existed.
#if SEDSNET_FEATURE_STD
        for (const auto& [id, at] : drained) {
            auto it = st->end_to_end_reliable_tx.find(id);
            if (it != st->end_to_end_reliable_tx.end() && !is_urgent_item(it->second->data)) {
                it->second->last_send_ms = std::max(it->second->last_send_ms, at);
            }
        }
#endif
        {
            if (prune_discovery_routes_locked(st.get(), now)) {
                note_discovery_topology_change_locked(st.get(), now);
                SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(st.get()));
            }
            // Route updates reconcile their retained deliveries when the
            // topology changes. Rebuilding the destination map on every queue
            // item adds allocation and graph scans without changing the frozen
            // receipt contract.
        }
        // Retain walks the bounded pending map in place. A queue pass before
        // any retry deadline must not allocate a list of keys.
        RouterInner& inner = st.get();
        const uint64_t retransmit_ms = config::runtime_reliable_retransmit_ms();
        for (auto it = inner.end_to_end_reliable_tx.begin(); it != inner.end_to_end_reliable_tx.end();) {
            const uint64_t packet_id = it->first;
            EndToEndReliableSent& sent = *it->second;
            bool covered = !sent.pending_destinations.empty();
            if (covered) {
                for (const auto& [owner, side] : sent.pending_destinations) {
                    if (!e2e_child_owned(inner.transmit_queue, side, packet_id)) {
                        covered = false;
                        break;
                    }
                }
            }
#if SEDSNET_FEATURE_STD
            covered = covered || (std::find(held.begin(), held.end(), packet_id) != held.end() &&
                                  now - sent.last_send_ms < sat_mul_u64(retransmit_ms, 2) &&
                                  !is_urgent_item(sent.data));
#endif
            if (covered || sent.waiting_for_predecessor || sent.queued || now - sent.last_send_ms < retransmit_ms) {
                ++it;
                continue;
            }
            if (sent.retries >= config::runtime_reliable_max_retries()) {
                // An Unordered frame others acknowledged: the owners still
                // pending missed every retry (silent). It completes for the
                // others once they are retired below, from it and from the
                // other Unordered frames. Never an Ordered frame (its
                // exhaustion, with the owners that missed it, is what the
                // application re-sends from) and never an ABORT or urgent frame.
                bool urgent_or_abort = false;
                {
                    auto ty = item_data_type(sent.data);
                    urgent_or_abort = ty.is_ok() && (type_is_urgent(ty.value()) || ty.value().as_str().view() == "ABORT");
                }
                if (!sent.ordered_type && !urgent_or_abort &&
                    sent.pending_destinations.size() < frozen_owner_count(sent.data)) {
                    for (const auto& [owner, side] : sent.pending_destinations) {
                        if (std::find(silenced.begin(), silenced.end(), owner) == silenced.end()) {
                            silenced.push_back(owner);
                        }
                    }
                    ++it;
                    continue;
                }
                if (sent.ordered_type) {
                    // A segment proxy acknowledged this frame upstream when it
                    // accepted the cohort, so its publisher never learns of
                    // this exhaustion and cannot re-send. Failing the queued
                    // tail here would silently drop every later frame of the
                    // stream for the owners that did confirm this one. The gap
                    // belongs only to the owners that missed it: they are
                    // retired from the tail below, the others receive it in
                    // order.
                    uint32_t ty = *sent.ordered_type;
                    auto route = inner.reliable_return_routes.find(packet_id);
                    bool proxied =
                        route != inner.reliable_return_routes.end() && route->second.upstream_contract.has_value();
                    if (proxied) {
                        std::vector<uint64_t> owners;
                        for (const auto& [owner, side] : sent.pending_destinations) owners.push_back(owner);
                        proxy_gaps.emplace_back(ty, std::move(owners));
                    } else {
                        failed_ordered_types.insert(ty);
                    }
                }
#if SEDSNET_FEATURE_STD
                uint32_t ty = sent.pending_type;
#else
                uint32_t ty = sent.ordered_type.value_or(0);
#endif
                diagnostics::ExhaustedReliable exhausted;
                exhausted.data_type = DataType::try_from_u32(ty);
                exhausted.packet_id = packet_id;
                exhausted.ordered = sent.ordered_type.has_value();
                exhausted.end_to_end = true;
#if SEDSNET_FEATURE_STD
                note_exhausted(inner.reliable_exhausted, inner.exhausted_recent, exhausted);
#else
                note_exhausted(inner.reliable_exhausted, exhausted);
#endif
                it = inner.end_to_end_reliable_tx.erase(it);
                continue;
            }
            sent.retries += 1;
            requeue.push_back(packet_id);
            ++it;
        }
        // Fail the queued tail too; never deliver it past an unconfirmed gap.
        for (auto it = inner.end_to_end_reliable_tx.begin(); it != inner.end_to_end_reliable_tx.end();) {
            const auto& ordered_type = it->second->ordered_type;
            if (ordered_type && failed_ordered_types.count(*ordered_type) != 0) {
                it = inner.end_to_end_reliable_tx.erase(it);
            } else {
                ++it;
            }
        }
        // A proxy's tail continues for the owners that confirmed the exhausted
        // frame; never past the gap for those that missed it.
        std::erase_if(proxy_gaps, [&](const auto& gap) { return failed_ordered_types.count(gap.first) != 0; });
        if (!proxy_gaps.empty()) retire_ordered_gap_owners_locked(st.get(), proxy_gaps);
    }

    if (!silenced.empty()) SEDS_TRY(retire_owners_from_pending(silenced, true));
    for (uint64_t packet_id : requeue) SEDS_TRY(queue_end_to_end_reliable_retransmit(packet_id));
    SEDS_TRY(release_ordered_successors());
    if (!failed_ordered_types.empty()) {
        return Err(TelemetryError::HandlerError("ordered end-to-end delivery exhausted retries"));
    }
    return Ok();
}

}  // namespace sedsnet::router
