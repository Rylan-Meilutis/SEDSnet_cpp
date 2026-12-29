// Port of src/router/internal_packets.rs.
#include "small_map.hpp"
#include "router.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace sedsnet::router {

namespace {

#if SEDSNET_FEATURE_STD
/// `{:?}` of an `Option<u64>`.
std::string debug_option_u64(std::optional<uint64_t> value) {
    if (!value.has_value()) return "None";
    return "Some(" + std::to_string(*value) + ")";
}

/// `{:?}` of a `BTreeMap<u64, usize>`.
std::string debug_destinations(const OrdMap<uint64_t, RouterSideId>& map) {
    std::string out = "{";
    bool first = true;
    for (const auto& [key, side] : map) {
        if (!first) out += ", ";
        first = false;
        out += std::to_string(key) + ": " + std::to_string(side);
    }
    out += "}";
    return out;
}
#endif

}  // namespace

Result<bool> Router::handle_internal_reliable_packet(const Packet& pkt, std::optional<RouterSideId> src,
                                                     bool called_from_queue) const {
    const DataType pkt_ty = pkt.data_type();
    if (!(pkt_ty == DataType::RELIABLE_ACK || pkt_ty == DataType::RELIABLE_PARTIAL_ACK ||
          pkt_ty == DataType::RELIABLE_PACKET_REQUEST)) {
        return false;
    }

    if (!src.has_value()) {
        return false;
    }
    const RouterSideId src_side = *src;

    if (is_end_to_end_ack_packet(pkt)) {
        auto decoded = decode_end_to_end_reliable_ack(pkt.payload());
        if (decoded.is_ok()) {
            const uint64_t packet_id = *decoded;
            const uint64_t local_hash = sender_hash(sender_arc().view());
            const auto targets = pkt.wire_target_senders();
#if SEDSNET_FEATURE_STD
            const bool explicit_completion_receipt = targets.size() == 2 && targets[1] == local_hash;
#endif
            bool targets_contains_local = false;
            for (uint64_t t : targets) {
                if (t == local_hash) {
                    targets_contains_local = true;
                    break;
                }
            }
            const bool targets_local_sender =
                routing_config::local_services(cfg.role) && (targets.empty() || targets_contains_local);
            if (!targets_local_sender) {
                if (auto owner = end_to_end_ack_sender_hash(pkt)) {
                    auto st = this->state.lock();
                    note_end_to_end_acked_destination_locked(*st, packet_id, *owner);
                }
            }
            std::optional<ReliableReturnRouteState> alias;
            {
                auto st = this->state.lock();
                auto it = st->reliable_return_routes.find(packet_id);
                if (it != st->reliable_return_routes.end() && it->second.upstream_contract.has_value()) {
                    alias = it->second;
                }
            }
            if (alias.has_value()) {
                const auto [upstream_id, publisher_hash] = *alias->upstream_contract;  // expect("checked alias")
#if SEDSNET_FEATURE_STD
                if (reliable_trace_enabled()) {
                    std::fprintf(stderr, "[sedsnet-reliable] proxy receipt id=%#" PRIx64 " upstream=%#" PRIx64 " owner=%s\n",
                                 packet_id, upstream_id, debug_option_u64(end_to_end_ack_sender_hash(pkt)).c_str());
                }
#endif
                bool completed = false;
                {
                    auto st = this->state.lock();
                    auto sent_it = st->end_to_end_reliable_tx.find(packet_id);
                    if (sent_it != st->end_to_end_reliable_tx.end()) {
                        EndToEndReliableSent& sent = *sent_it->second;
                        if (auto owner = end_to_end_ack_sender_hash(pkt)) {
                            sent.pending_destinations.erase(*owner);
                        }
                        if (!sent.pending_destinations.empty()) {
                            return true;
                        }
                        st->end_to_end_reliable_tx.erase(sent_it);
                        completed = true;
                    } else {
                        // An expired replay record is not evidence that the
                        // whole child cohort completed. Let the parent retry.
                        return true;
                    }
                }
                // The segment receipt went upstream when the cohort was
                // accepted; a lost one is answered on the parent's retry.
                bool already_acknowledged = false;
                if (completed) {
                    auto st = this->state.lock();
                    {
                        auto route = st->reliable_return_routes.find(upstream_id);
                        already_acknowledged =
                            route != st->reliable_return_routes.end() && route->second.delivery_completed;
                    }
                    if (remember_reliable_return_route_locked(*st, upstream_id)) {
                        auto route = st->reliable_return_routes.find(upstream_id);
                        if (route != st->reliable_return_routes.end()) {
                            route->second.delivery_completed = true;
                            route->second.upstream_contract = std::make_pair(upstream_id, publisher_hash);
                        } else {
                            ReliableReturnRouteState fresh;
                            fresh.side = alias->side;
                            fresh.delivery_completed = true;
                            fresh.local_admission_completed = true;
                            fresh.local_admission_token = 0;
                            fresh.admission_cancelled = false;
                            fresh.admission_committing = false;
                            fresh.last_replay_ms = alias->last_replay_ms;
                            fresh.upstream_contract = std::make_pair(upstream_id, publisher_hash);
                            st->reliable_return_routes.emplace(upstream_id, std::move(fresh));
                        }
                    }
                }
                if (!already_acknowledged) {
                    SEDS_TRY(queue_end_to_end_reliable_ack_for_sender_hash(upstream_id, publisher_hash,
                                                                           called_from_queue));
                }
                SEDS_TRY(release_ordered_successors());
                return true;
            }
            // Relays may also keep a retransmission record for the forwarded
            // packet. Clearing that local record must not consume an ACK whose
            // frozen wire contract targets the original sender beyond this
            // router; it still has to travel back along the learned return
            // route. This occurs when a router is itself one managed-variable
            // owner while additional owners sit behind another side.
            auto st = this->state.lock();
            auto sent_it = st->end_to_end_reliable_tx.find(packet_id);
            if (sent_it != st->end_to_end_reliable_tx.end()) {
                EndToEndReliableSent& sent = *sent_it->second;
                if (sent.waiting_for_predecessor) {
                    return targets_local_sender;
                }
                if (auto sender_hash_opt = end_to_end_ack_sender_hash(pkt)) {
                    const uint64_t ack_sender_hash = *sender_hash_opt;
                    std::optional<RouterSideId> removed;
                    {
                        auto dest = sent.pending_destinations.find(ack_sender_hash);
                        if (dest != sent.pending_destinations.end()) {
                            removed = dest->second;
                            sent.pending_destinations.erase(dest);
                        }
                    }
#if SEDSNET_FEATURE_STD
                    std::optional<std::pair<RouterSideId, uint64_t>> receipt_round_trip;
                    if (removed.has_value() && sent.retries == 0) {
                        receipt_round_trip = std::make_pair(*removed, sent.last_send_ms);
                    }
                    if (reliable_trace_enabled()) {
                        std::fprintf(stderr,
                                     "[sedsnet-reliable] receipt time=%" PRIu64 " id=%#" PRIx64 " sender=%#" PRIx64
                                     " matched=%s remaining=%s\n",
                                     clock->now_ms(), packet_id, ack_sender_hash, removed.has_value() ? "true" : "false",
                                     debug_destinations(sent.pending_destinations).c_str());
                    }
                    std::unique_ptr<EndToEndReliableSent> completion;
                    if (removed.has_value() && explicit_completion_receipt && targets_local_sender &&
                        sent.tracked_destinations && sent.pending_destinations.empty()) {
                        completion = std::move(sent_it->second);
                        st->end_to_end_reliable_tx.erase(sent_it);
                    }
                    if (!completion) {
                        auto again = st->end_to_end_reliable_tx.find(packet_id);
                        if (again != st->end_to_end_reliable_tx.end() && again->second->pending_destinations.empty()) {
                            st->end_to_end_reliable_tx.erase(again);
                        }
                    }
                    if (receipt_round_trip.has_value()) {
                        const auto [rt_side, sent_at] = *receipt_round_trip;
                        const uint64_t now_ms = clock->now_ms();
                        note_destination_round_trip_locked(*st, ack_sender_hash, std::nullopt, rt_side,
                                                           sat_mul_u64(sat_sub_u64(now_ms, sent_at), 1'000), now_ms,
                                                           "receipt");
                    }
                    const uint64_t completion_cutoff = completion ? serial() : 0;
                    {
                        auto dropped = std::move(st);
                    }
                    Result<void> release_result = release_ordered_successors();
                    if (completion) {
                        retire_completed_writes(packet_id, *completion, completion_cutoff);
                    }
                    SEDS_TRY(release_result);
#else
                    (void)removed;
                    if (sent.pending_destinations.empty()) {
                        st->end_to_end_reliable_tx.erase(sent_it);
                    }
                    {
                        auto dropped = std::move(st);
                    }
                    SEDS_TRY(release_ordered_successors());
#endif
                    return targets_local_sender;
                }
                st->end_to_end_reliable_tx.erase(sent_it);
                {
                    auto dropped = std::move(st);
                }
                SEDS_TRY(release_ordered_successors());
                return targets_local_sender;
            }
            // A late or duplicate receipt addressed to this publisher is
            // complete locally; it must not leak onto another network side.
            return targets_local_sender;
        }
    }

    SEDS_TRY_ASSIGN(std::vector<uint32_t> vals, pkt.data_as_u32());
    if (vals.size() != 2) {
        return TelemetryError::Unpack("bad reliable control payload");
    }
    const std::optional<DataType> ty_opt = DataType::try_from_u32(vals[0]);
    if (!ty_opt.has_value()) {
        return TelemetryError::InvalidType();
    }
    const DataType ty = *ty_opt;
    const uint32_t seq = vals[1];

    if (pkt_ty == DataType::RELIABLE_ACK) {
        handle_reliable_ack(src_side, ty, seq);
        return true;
    }
    if (pkt_ty == DataType::RELIABLE_PARTIAL_ACK) {
        handle_reliable_partial_ack(src_side, ty, seq);
        return true;
    }
    if (pkt_ty == DataType::RELIABLE_PACKET_REQUEST) {
        SEDS_TRY(queue_reliable_retransmit(src_side, ty, seq, called_from_queue));
        return true;
    }
    return false;
}

Result<void> Router::forward_requested_managed_observation(const RouterRxItem& item, bool duplicate,
                                                           DataType ty) const {
    if (!item.src.has_value()) {
        return {};
    }
    const RouterSideId src = *item.src;
    if (!is_managed_variable_type(ty) || is_internal_control_type(ty)) {
        return {};
    }
    const uint64_t id = get_hash(item.data);
    SEDS_TRY_ASSIGN(wire_format::TargetSenderSet targets, item_target_senders(item.data));
    const bool untargeted = targets.is_empty();
    const uint64_t now = clock->now_ms();
    SEDS_TRY_ASSIGN(const uint8_t priority, item_service_priority(item.data));
    auto state = this->state.lock();
    std::optional<std::pair<uint64_t, uint32_t>> current;
    if (state->local_services) {
        auto it = state->local_services->managed_variable_latest.find(ty.as_u32());
        if (it != state->local_services->managed_variable_latest.end()) {
            current = std::make_pair(it->second->packet.packet_id(), it->second->sender_address);
        }
    }
    // A different revision cancels the grant, not completes a response.
    // Normal routing owns fresh updates; a backstep cannot extend a grant.
    for (auto& [side_id, route] : state->discovery_routes.get_mut()) {
        (void)side_id;
        for (ManagedVariableSubscription& request : route.requested_network_variables) {
            if (request.ty == ty && request.refresh_pending &&
                (now < request.last_seen_ms || now - request.last_seen_ms > discovery::DISCOVERY_ROUTE_TTL_MS ||
                 current != std::optional<std::pair<uint64_t, uint32_t>>(std::make_pair(request.value_id, request.writer)))) {
                request.refresh_pending = false;
            }
        }
    }
    if (!duplicate || !untargeted) {
        return {};
    }
    for (;;) {
        std::optional<std::pair<RouterSideId, ManagedVariableSubscription>> candidate;
        for (const auto& [side, route] : state->discovery_routes.get()) {
            if (side == src) continue;
            auto link = side_ref(*state, side);
            if (!(link.is_ok() && (*link)->opts.egress_enabled)) continue;
            for (const ManagedVariableSubscription& request : route.requested_network_variables) {
                if (request.ty == ty && request.refresh_pending && request.upstream == src &&
                    request.value_id == id) {
                    candidate = std::make_pair(side, request);
                    break;
                }
            }
            if (candidate.has_value()) break;
        }
        if (!candidate.has_value()) {
            break;
        }
        const RouterSideId side = candidate->first;
        const ManagedVariableSubscription owner = candidate->second;
        // Reuse an already admitted untracked hop for this exact source
        // observation. It cannot be retired by an old reader ACK. Never alias
        // a frozen child/replay owner or rewrite an active payload.
        bool owned = false;
        for (const TxQueued& queued : state->transmit_queue.iter()) {
            if (!queued.ignore_local || queued.delivery_state != QueuedDelivery::Untracked ||
                (queued.disposable & TX_E2E_CHILD) != 0) {
                continue;
            }
            const RouterTxItem::ToSide* to_side = queued.item.as_to_side();
            if (to_side != nullptr && to_side->src == std::optional<RouterSideId>(src) && to_side->dst == side &&
                get_hash(to_side->data) == id) {
                owned = true;
                break;
            }
        }
        if (!owned) {
            // Ordinary ToSide work, not a new end-to-end reader cohort.
            // Refusal leaves the grant pending; admission and grant
            // consumption share this lock. No new priority or credit.
            TxQueued queued;
            queued.disposable = TX_FRESH;
            queued.item = RouterTxItem::ToSide{src, side, item.data};
            queued.ignore_local = true;
            queued.priority = priority;
            queued.delivery_state = QueuedDelivery::Untracked;
            queued.accepted_type = 0;
            queued.deferred_since_ms = 0;
            queued.retry_after_ms = 0;
            SEDS_TRY(state->push_transmit(std::move(queued)));
        }
        // `discovery_routes.get_mut(&side)` goes through `DerefMut`.
        auto& routes = state->discovery_routes.get_mut();
        auto route_it = routes.find(side);
        if (route_it != routes.end()) {
            for (ManagedVariableSubscription& request : route_it->second.requested_network_variables) {
                if (request.ty == ty && request.request_id == owner.request_id && request.requester == owner.requester) {
                    request.refresh_pending = false;
                    request.next_refresh_ms = sat_add_u64(now, config::runtime_reliable_retransmit_ms());
                    break;
                }
            }
        }
    }
    return {};
}

}  // namespace sedsnet::router
