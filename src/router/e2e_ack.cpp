// Port of src/router/e2e_ack.rs: ordered successors and end-to-end reliable
// ACK/retransmit queueing.
#include "small_map.hpp"
#include <algorithm>
#include "platform.hpp"
#include <cinttypes>
#include <cstdio>
#include <limits>
#include <string>

#include "router.hpp"
#include "small_sort.hpp"

namespace sedsnet::router {

Result<void> Router::release_ordered_successors() const {
    std::vector<uint64_t> ready;
    {
        auto st = state.lock();
        VecDeque<uint64_t>& order = st->end_to_end_reliable_tx_order;
        auto& pending = st->end_to_end_reliable_tx;
        for (size_t index = 0; index < order.len(); ++index) {
            uint64_t id = order[index];
            auto it = pending.find(id);
            if (it == pending.end()) continue;
            EndToEndReliableSent& sent = *it->second;
            if (!sent.waiting_for_predecessor) continue;
            if (!sent.ordered_type) continue;
            uint32_t ty = *sent.ordered_type;
            // The retained window is bounded. Inspect earlier entries instead
            // of rebuilding an allocated active-type set on every idle service
            // pass. Only an actual release needs ready storage.
            bool earlier_same = false;
            for (size_t j = 0; j < index; ++j) {
                auto earlier = pending.find(order[j]);
                if (earlier != pending.end() && earlier->second->ordered_type == std::optional<uint32_t>(ty)) {
                    earlier_same = true;
                    break;
                }
            }
            if (earlier_same) continue;
            sent.waiting_for_predecessor = false;
            sent.last_send_ms = clock->now_ms();
            ready.push_back(id);
        }
    }
    for (uint64_t id : ready) SEDS_TRY(queue_end_to_end_reliable_retransmit(id));
    return Ok();
}

Result<void> Router::reconcile_end_to_end_reliable_destinations_locked(RouterInner& st) const {
    reconcile_forwarded_receipts_locked(st);
    if (st.end_to_end_reliable_tx.empty()) return Ok();
    OrdMap<uint64_t, RouterSideId> active_destinations = active_end_to_end_destinations_locked(st);
    std::vector<uint64_t> packet_ids;
    packet_ids.reserve(st.end_to_end_reliable_tx.size());
    for (const auto& [id, sent] : st.end_to_end_reliable_tx) packet_ids.push_back(id);

    for (uint64_t packet_id : packet_ids) {
        auto found = st.end_to_end_reliable_tx.find(packet_id);
        if (found == st.end_to_end_reliable_tx.end()) continue;
        RouterItem data = found->second->data;
        std::optional<RouterSideId> excluded;
        {
            auto route = st.reliable_return_routes.find(packet_id);
            if (route != st.reliable_return_routes.end() && route->second.upstream_contract) {
                excluded = route->second.side;
            }
        }
        using Destinations = OrdMap<uint64_t, RouterSideId>;
        SEDS_TRY_ASSIGN(Destinations expected,
                        expected_end_to_end_destinations_locked(st, data, excluded, false, false));
        auto sent_it = st.end_to_end_reliable_tx.find(packet_id);
        if (sent_it == st.end_to_end_reliable_tx.end()) continue;
        EndToEndReliableSent& sent = *sent_it->second;
        if (!sent.tracked_destinations) continue;
        // A topology withdrawal is not a destination receipt, for either
        // reliable mode. Keep the frozen cohort until a real ACK or the bounded
        // delivery timeout; only update a known owner's next hop.
        for (auto& [sender, side] : sent.pending_destinations) {
            auto e = expected.find(sender);
            if (e != expected.end()) {
                side = e->second;
                continue;
            }
            auto a = active_destinations.find(sender);
            if (a != active_destinations.end() && std::optional<RouterSideId>(a->second) != excluded) side = a->second;
        }
    }
    return Ok();
}

OrdMap<uint64_t, RouterSideId> Router::active_end_to_end_destinations_locked(const RouterInner& st) const {
    uint64_t now_ms = clock->now_ms();
    OrdMap<uint64_t, RouterSideId> out;
    const size_t cap = std::max<size_t>(config::runtime_reliable_max_end_to_end_pending(), 1);
    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (sat_sub_u64(now_ms, route.last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
        for (const auto& [sender_name, sender_state] : route.announcers) {
            if (sat_sub_u64(now_ms, sender_state->last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
            if (is_end_to_end_destination_sender(sender_name)) out.insert_or_assign(sender_hash(sender_name), side);
            for (const discovery::TopologyBoardNode& board : *sender_state->topology_boards) {
                if (!is_end_to_end_destination_sender(board.sender_id)) continue;
                out.insert_or_assign(sender_hash(board.sender_id), side);
                if (out.size() >= cap) return out;
            }
        }
    }
    return out;
}

bool Router::side_supports_end_to_end_tracking_locked(const RouterInner& st, RouterSideId side) {
    const auto& sides = st.sides.get();
    if (side >= sides.size() || !sides[side]) return false;
    const RouterTxHandlerFn& handler = sides[side]->tx_handler;
    return handler.as_packed() != nullptr || handler.as_packed_with_priority() != nullptr;
}

/// Owners a frame was frozen to (its wire target senders).
size_t Router::frozen_owner_count(const RouterItem& data) {
    if (const Packet* packet = data.as_packet()) return packet->wire_target_senders().size();
    auto envelope = wire_format::peek_routing_envelope_unchecked(data.as_packed()->span());
    return envelope.is_ok() ? envelope.value().target_sender_count() : 0;
}

void Router::filter_trackable_end_to_end_destinations_locked(const RouterInner& st, DataType ty,
                                                             OrdMap<uint64_t, RouterSideId>& pending,
                                                             bool frozen) const {
    if (frozen) return;
    uint64_t now_ms = clock->now_ms();
    erase_if(pending, [&](const auto& entry) {
        RouterSideId side = entry.second;
        bool keep = side_supports_end_to_end_tracking_locked(st, side) &&
                    (st.is_managed_variable(ty.as_u32()) || is_reliable_type(ty) ||
                     !side_has_multiple_announcers_locked(st, side, now_ms));
        return !keep;
    });
}

bool Router::side_has_multiple_announcers_locked(const RouterInner& st, RouterSideId side, uint64_t now_ms) const {
    const DiscoverySideState* route = st.discovery_routes.find(side);
    if (route == nullptr) return false;
    size_t count = 0;
    for (const auto& [name, sender] : route->announcers) {
        if (!sender->has_live_hop_local_evidence(now_ms)) continue;
        if (++count >= 2) break;
    }
    return count > 1;
}

Result<void> Router::queue_end_to_end_reliable_ack_for_packet_id(uint64_t packet_id, std::string_view original_sender,
                                                                 bool called_from_queue) const {
    if (!cfg.reliable_enabled()) return Ok();
    uint64_t original_sender_hash;
    {
        auto st = state.lock();
        // This helper is reached after local delivery succeeds, before
        // attempting its final receipt. Keep that fact in the existing bounded
        // reliable return-route cache: best-effort telemetry can churn
        // recent_rx thousands of times while this receipt retries.
        auto route = st->reliable_return_routes.find(packet_id);
        if (route != st->reliable_return_routes.end()) route->second.delivery_completed = true;
        original_sender_hash = sender_hash(canonical_sender_locked(st.get(), original_sender));
    }
    return queue_end_to_end_reliable_ack_for_sender_hash(packet_id, original_sender_hash, called_from_queue);
}

Result<RouterItem> Router::build_end_to_end_ack_data(uint64_t packet_id, uint64_t original_sender_hash) const {
    std::string ack_sender = encode_end_to_end_ack_sender();
    uint8_t id_bytes[8];
    for (size_t i = 0; i < 8; ++i) id_bytes[i] = static_cast<uint8_t>(packet_id >> (8 * i));
    SEDS_TRY_ASSIGN(Packet ack,
                    Packet::new_local(DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_owned(),
                                      SharedStr(ack_sender), packet_timestamp_ms(),
                                      config::StandardSmallPayload::make(std::span<const uint8_t>(id_bytes, 8))));
    SharedStr local_sender = sender_arc();
    // Keep the acknowledging owner first for compatibility. The second
    // identity is the original publisher: it lets a busy relay recover the ACK
    // route from discovery after its bounded packet-id cache expires.
    const uint64_t contract[2] = {sender_hash(local_sender.view()), original_sender_hash};
    return attach_wire_contract_to_item(RouterItem::from_packet(std::move(ack)), std::span<const uint64_t>(contract, 2));
}

Result<void> Router::queue_admitted_end_to_end_ack(uint64_t packet_id, std::string_view original_sender,
                                                   bool called_from_queue,
                                                   const ReliableLocalAdmissionGuard* admission) const {
    if (admission == nullptr) {
        return queue_end_to_end_reliable_ack_for_packet_id(packet_id, original_sender, called_from_queue);
    }
    const ReliableLocalAdmissionGuard& guard = *admission;
    if (!cfg.reliable_enabled()) return Ok();
    if (guard.packet_id != packet_id || guard.router != this) return Err(TelemetryError::BadArg());
    uint64_t publisher_hash;
    {
        auto st = state.lock();
        SEDS_TRY(guard.check_locked(st.get()));
        auto route = st->reliable_return_routes.find(packet_id);
        if (route == st->reliable_return_routes.end()) SEDSNET_PANIC("checked lease");  // expect("checked lease")
        RouterSideId dst = route->second.side;
        // Receive-only observers accept local state without originating a
        // receipt. A real mid-RX revocation still fails the lease check.
        SEDS_TRY_ASSIGN(const RouterSide* dst_side, side_ref(st.get(), dst));
        if (!dst_side->opts.egress_enabled) return Ok();
        publisher_hash = sender_hash(canonical_sender_locked(st.get(), original_sender));
    }
    SEDS_TRY_ASSIGN(RouterItem data, build_end_to_end_ack_data(packet_id, publisher_hash));
    SEDS_TRY_ASSIGN(uint8_t priority, item_service_priority(data));
    // Only this small newly built ACK is hashed for eager selection, never the
    // original data or unrelated queued payloads.
    uint64_t ack_id = get_hash(data);
#if SEDSNET_FEATURE_STD
    std::optional<std::pair<TxWork, QueuedTxActivityGuard>> work;
#else
    std::optional<TxWork> work;
#endif
    {
        auto st = state.lock();
        SEDS_TRY(guard.check_locked(st.get()));
        auto route = st->reliable_return_routes.find(packet_id);
        if (route == st->reliable_return_routes.end()) SEDSNET_PANIC("checked lease");  // expect("checked lease")
        RouterSideId dst = route->second.side;
        {
            SEDS_TRY_ASSIGN(const RouterSide* dst_side, side_ref(st.get(), dst));
            if (!dst_side->opts.egress_enabled) return Ok();
        }
        if (guard.cross_side && *guard.cross_side != dst) {
            RouterSideId cross = *guard.cross_side;
            auto cross_side = side_ref(st.get(), cross);
            if (cross_side.is_ok() && cross_side.value()->opts.egress_enabled &&
                !receipt_queued_locked(st.get(), cross, packet_id)) {
                TxQueued queued;
                queued.disposable = TX_DISPOSABLE;
                queued.item = RouterTxItem::ToSide{std::nullopt, cross, data};
                queued.ignore_local = true;
                queued.priority = priority;
                queued.delivery_state = QueuedDelivery::Untracked;
                queued.accepted_type = DataType::RELIABLE_ACK.as_u32();
                queued.deferred_since_ms = 0;
                queued.retry_after_ms = 0;
                SEDS_TRY(st->push_transmit(std::move(queued)));
            }
        }
        {
            TxQueued queued;
            queued.disposable = TX_DISPOSABLE;
            queued.item = RouterTxItem::ToSide{std::nullopt, dst, std::move(data)};
            queued.ignore_local = true;
            queued.priority = priority;
            queued.delivery_state = QueuedDelivery::Untracked;
            queued.accepted_type = DataType::RELIABLE_ACK.as_u32();
            queued.deferred_since_ms = 0;
            queued.retry_after_ms = 0;
            SEDS_TRY(st->push_transmit(std::move(queued)));
        }
        // Admission and completion have one state-locked linearization point.
        {
            auto r = st->reliable_return_routes.find(packet_id);
            if (r == st->reliable_return_routes.end()) SEDSNET_PANIC("checked lease");  // expect("checked lease")
            r->second.delivery_completed = true;
        }
        // Preserve the immediate-RX API's eager receipt without dispatching an
        // unrelated application command. Admission/completion above stays
        // atomic; claiming this one ACK uses normal queued-TX tracking/retry.
#if SEDSNET_FEATURE_STD
        bool can_claim = active_queued_tx.load(std::memory_order_acquire) != std::numeric_limits<size_t>::max();
#else
        bool can_claim = true;
#endif
        std::optional<TxWork> claimed;
        if (!called_from_queue && can_claim) {
            std::optional<size_t> index;
            size_t i = 0;
            for (const TxQueued& queued : st->transmit_queue.iter()) {
                bool hit = false;
                const auto* to_side = queued.item.as_to_side();
                if (queued.accepted_type == DataType::RELIABLE_ACK.as_u32() && to_side != nullptr &&
                    to_side->dst == dst) {
                    if (const Packet* packet = to_side->data.as_packet()) {
                        hit = packet->packet_id() == ack_id;
                    } else {
                        auto r = shared_bytes::with_slice(*to_side->data.as_packed(), [&](std::span<const uint8_t> view) {
                            auto id = wire_format::packet_id_from_wire_unchecked(view);
                            return id.is_ok() && id.value() == ack_id;
                        });
                        hit = r.is_ok() && r.value();
                    }
                }
                if (hit) {
                    index = i;
                    break;
                }
                ++i;
            }
            if (index) {
                if (std::optional<TxQueued> queued = st->transmit_queue.remove_pos(*index)) {
                    TxWork w;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
                    w.service.token = st->latest_service_seq;
                    w.service.side = st->latest_dispatch_tag(*queued);
                    w.service.kind = 0;
#endif
                    w.queued = std::move(*queued);
                    w.claim = std::nullopt;
                    w.owed_turn = false;
                    claimed = std::move(w);
                }
            }
        }
#if SEDSNET_FEATURE_STD
        auto tracked = track_queued_tx(st.get(), std::move(claimed));
        if (tracked) work.emplace(std::move(*tracked));
#else
        work = std::move(claimed);
#endif
    }
    if (work) {
#if SEDSNET_FEATURE_STD
        TxWork w = std::move(work->first);
        QueuedTxActivityGuard activity = std::move(work->second);
        SEDS_TRY(dispatch_queued_item(std::move(w)));
#else
        SEDS_TRY(dispatch_queued_item(std::move(*work)));
#endif
    }
    return Ok();
}

Result<void> Router::queue_end_to_end_reliable_ack_for_sender_hash(uint64_t packet_id, uint64_t original_sender_hash,
                                                                   bool called_from_queue) const {
    if (!cfg.reliable_enabled()) return Ok();
    SEDS_TRY_ASSIGN(RouterItem ack, build_end_to_end_ack_data(packet_id, original_sender_hash));
    // Freeze a known return side in the queued receipt itself. Its bounded
    // packet-id cache can churn before dispatch; an echoed data frame must not
    // redirect an ACK which already has a valid destination.
    std::optional<RouterSideId> return_side;
    {
        auto st = state.lock();
        auto route = st->reliable_return_routes.find(packet_id);
        if (route != st->reliable_return_routes.end()) return_side = route->second.side;
    }
    RouterTxItem item = return_side ? RouterTxItem(RouterTxItem::ToSide{std::nullopt, *return_side, std::move(ack)})
                                    : RouterTxItem(RouterTxItem::Broadcast{std::move(ack)});
    return emit_internal_tx(std::move(item), true, called_from_queue);
}

Result<void> Router::emit_internal_tx(RouterTxItem item, bool ignore_local, bool called_from_queue) const {
    if (called_from_queue) return tx_queue_item_with_flags(std::move(item), ignore_local);
    return tx_item_impl(std::move(item), ignore_local, false);
}

Result<void> Router::emit_internal_tx_with_priority(RouterTxItem item, bool ignore_local, uint8_t priority,
                                                    bool called_from_queue) const {
    if (called_from_queue) return tx_queue_item_with_priority(std::move(item), ignore_local, priority);
    return tx_item_impl(std::move(item), ignore_local, false);
}

Result<void> Router::queue_end_to_end_reliable_retransmit(uint64_t packet_id) const {
    uint64_t now = clock->now_ms();
    Result<void> result = tx_queue_item_with_priority(RouterTxItem::EndToEndReplay{packet_id}, true,
                                                      router_item_priority_bumped(DataType::RELIABLE_ACK));
    // A reservation is one retry attempt. If control admission later evicts
    // its marker, wait a full interval instead of exhausting the budget in
    // successive maintenance polls before any transport can run.
    if (result.is_ok()) {
        auto st = state.lock();
        auto it = st->end_to_end_reliable_tx.find(packet_id);
        if (it != st->end_to_end_reliable_tx.end()) it->second->last_send_ms = std::max(it->second->last_send_ms, now);
    }
    return result;
}

std::optional<std::tuple<RouterItem, std::vector<RouterSideId>, bool>> Router::end_to_end_retransmit_sides(
    uint64_t packet_id) const {
    auto st = state.lock();
    RouterItem data;
    bool tracked_destinations;
    std::vector<RouterSideId> sides;
    bool stuck_head;
    {
        auto it = st->end_to_end_reliable_tx.find(packet_id);
        if (it == st->end_to_end_reliable_tx.end()) return std::nullopt;
        EndToEndReliableSent& sent = *it->second;
#if SEDSNET_FEATURE_STD
        if (reliable_trace_enabled()) {
            std::string targets = "{";
            bool first = true;
            for (const auto& [owner, side] : sent.pending_destinations) {
                if (!first) targets += ", ";
                first = false;
                targets += std::to_string(owner) + ": " + std::to_string(side);
            }
            targets += "}";
            std::fprintf(stderr, "[sedsnet-reliable] replay time=%" PRIu64 " id=0x%" PRIx64 " retries=%" PRIu32
                                 " targets=%s\n",
                         clock->now_ms(), packet_id, sent.retries, targets.c_str());
        }
#endif
        sent.last_send_ms = clock->now_ms();
        data = sent.data;
        tracked_destinations = sent.tracked_destinations;
        for (const auto& [owner, side] : sent.pending_destinations) sides.push_back(side);
        // An Ordered frame re-sent for want of a receipt holds its stream.
        stuck_head = sent.retries != 0 && sent.ordered_type.has_value();
    }
    if (tracked_destinations && sides.empty()) {
        st->end_to_end_reliable_tx.erase(packet_id);
        return std::nullopt;
    }
    // A frame frozen to one destination takes that destination's route plan
    // now (`plan`): over redundant paths, the one the scheduler expects to
    // deliver first, not the side the destination was first recorded on. An
    // Ordered replay keeps the recorded side too: a second path when the plan
    // picks another, so the head of the stream does not spend its retry budget
    // on one dead path and fail the queued tail.
    bool plan;
    if (sides.size() == 1 && frozen_owner_count(data) == 1) {
        if (!stuck_head) sides.clear();
        plan = true;
    } else {
        small_sort::sort(std::span<RouterSideId>(sides));
        sides.erase(std::unique(sides.begin(), sides.end()), sides.end());
        plan = sides.empty();
    }
    return std::make_tuple(std::move(data), std::move(sides), plan);
}

}  // namespace sedsnet::router
