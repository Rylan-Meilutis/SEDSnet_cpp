// Port of src/router/tx_retry.rs: TX item dispatch with handler retries.
#include "small_map.hpp"
#include "router.hpp"
#include "router/test_hooks.hpp"

#include <algorithm>

#include "discovery.hpp"
#include "message_meta.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

namespace {

/// The `match &data { Packet => handle_callback_error, Packed =>
/// handle_callback_error_from_env }` report shared by every failed side send.
void report_tx_failure(const Router& router, const RouterItem& data, TelemetryError e, bool called_from_queue) {
    if (const Packet* pkt = data.as_packet()) {
        (void)router.handle_callback_error(*pkt, std::nullopt, std::move(e), called_from_queue);
        return;
    }
    auto env = wire_format::peek_envelope_unchecked(std::span<const uint8_t>(*data.as_packed()));
    if (env.is_ok()) (void)router.handle_callback_error_from_env(env.value(), std::nullopt, std::move(e), called_from_queue);
}

}  // namespace

Result<void> Router::tx_item_impl_with_retry(RouterTxItem item, bool ignore_local, bool called_from_queue,
                                             DispatchContext& context) const {
#if SEDSNET_FEATURE_STD
    IntentGuard _clear_retry_intent = retry_queued_intent(context.claim);
#endif
    if (RouterTxItem::Broadcast* broadcast = item.as_broadcast()) {
        RouterItem data = std::move(broadcast->data);
        const std::optional<TxClaim> claim = context.claim;
        const std::optional<uint64_t> deferred_since = context.since;
        SEDS_TRY_ASSIGN(const DataType ty, item_data_type(data));

        if (!called_from_queue && !context.claim) {
            SEDS_TRY_ASSIGN(const bool candidate, local_ordered_candidate(data, ty));
            if (candidate) return dispatch_direct_local_ordered(std::move(data), ignore_local);
        }

        if (deferred_since) {
            Result<void> expired = expire_deferred_original(ty, *deferred_since, claim && claim->ordered);
            if (expired.is_err()) {
                context.mark_terminal();
                return expired;
            }
        }
        // A new original of an Ordered type queues behind that type's
        // queued originals, also when it skips local delivery (P2P and
        // other router-originated frames): it keeps that flag.
        if (!called_from_queue && !claim && [&] {
                const ReliableMode mode = reliable_mode(ty);
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
                managed_order_side_gate_causal::observe(*this, "original_reliability_decision");
#endif
                return mode;
            }() == ReliableMode::Ordered) {
            bool queued_behind = false;
            {
                auto st = state.lock();
                for (const TxQueued& queued : st->transmit_queue.iter()) {
                    if (RouterInner::ordered_original_type(queued) == std::optional<DataType>(ty)) {
                        queued_behind = true;
                        break;
                    }
                }
            }
            if (queued_behind) {
                return tx_queue_item_with_flags(RouterTxItem(RouterTxItem::Broadcast{std::move(data)}), ignore_local);
            }
        }

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
        managed_order_side_gate_causal::after_tail_guard(*this, data, called_from_queue, ignore_local);
#endif
        SEDS_TRY(ensure_e2e_egress_supported(ty, data));
        if (const Packet* pkt = data.as_packet(); pkt != nullptr && !is_internal_control_type(pkt->data_type())) {
            SEDS_TRY(remember_managed_variable_packet(*pkt, true));
        }
        const bool is_discovery = discovery::is_discovery_type(ty);
        if (!ignore_local) {
            SEDS_TRY_ASSIGN(const bool duplicate, is_duplicate_local_pkt(data));
            if (duplicate) return Ok();
            if (!is_discovery && !is_internal_control_type(ty)) {
                Result<void> local = dispatch_local_for_item(data, called_from_queue);
                if (local.is_err()) {
                    // Never repeat a partially applied local side effect.
                    if (claim) {
                        context.mark_terminal();
                        if (called_from_queue) return Err(TelemetryError::HandlerError("accepted local delivery failed"));
                    }
                    return local;
                }
            }
        }

        // An explicit queue clear cancelled the publication during its callback.
        if (!ignore_local && !mark_claim_local_delivered(claim)) return Ok();

        SEDS_TRY_ASSIGN(const bool schema_current, claim_schema_is_current(ty, claim));
        if (!schema_current) return Ok();

        // item_data_type already validated the same immutable packed bytes.
        if (const Packet* packet = data.as_packet()) SEDS_TRY(packet->validate());
        // Skipping local delivery does not waive a remote receipt
        // contract: a queued credit retry must still be registered.
        bool freezes_contract = false;
        if (!is_internal_control_type(ty)) {
            SEDS_TRY_ASSIGN(freezes_contract, item_requires_end_to_end_tracking(data, ty));
        }
        // The preliminary reachability check used to select a route,
        // allocate scratch, and advance weighted cursors, then repeat
        // all of it for dispatch. Reuse this per-dispatch plan when no
        // delivery contract can change its destination set. It is not
        // a persistent topology/schema cache.
        std::optional<RemoteSidePlan> cached_plan;
        if (!freezes_contract) {
            SEDS_TRY_ASSIGN(RemoteSidePlan preliminary, remote_side_plan(data, std::nullopt));
            cached_plan = std::move(preliminary);
        }
        bool send_remote = false;
        if (cached_plan) {
            send_remote = !cached_plan->target.empty();
        } else {
            SEDS_TRY_ASSIGN(send_remote, should_route_remote(data, std::nullopt));
        }

        if (!send_remote) {
            SEDS_TRY_ASSIGN(auto route_info, item_route_info(data));
            const EndpointList& endpoints = route_info.first;
            const DataType route_ty = route_info.second;
            if (!is_internal_control_type(route_ty) && is_reliable_type(route_ty) &&
                has_nonlocal_endpoint(std::span<const DataEndpoint>(endpoints.begin(), endpoints.size()), cfg) &&
                ![&] {
                    auto st = state.lock();
                    return st->is_managed_variable(route_ty.as_u32());
                }()) {
                // Nothing was queued or transmitted. Reporting success
                // here loses application state during route expiry.
                // Permit retry of the same packet after discovery heals.
                remove_pkt_id(data);
                if (called_from_queue) return park_unroutable_original(context);
                return Err(TelemetryError::Io("no discovered route"));
            }
            return Ok();
        }
        if (freezes_contract) {
            OrdMap<uint64_t, RouterSideId> pending;
            {
                auto st = state.lock();
                SEDS_TRY_ASSIGN(pending, expected_end_to_end_destinations_locked(*st, data, std::nullopt, false, false));
                filter_trackable_end_to_end_destinations_locked(*st, ty, pending, false);
            }
            if (!pending.empty()) {
                // RouterMap keys already form a sorted, unique frozen cohort.
                std::vector<uint64_t> targets;
                targets.reserve(pending.size());
                for (const auto& [target, side] : pending) {
                    (void)side;
                    targets.push_back(target);
                }
                SEDS_TRY_ASSIGN(data, attach_wire_contract_to_item(std::move(data), targets));
                Result<bool> registered = register_end_to_end_reliable_tx(data, std::move(pending));
                if (registered.is_ok()) {
                    context.mark_owner_transferred();
                    if (!registered.value()) return Ok();
                } else {
                    TelemetryError error = std::move(registered).error();
                    // Freezing destinations preserves the logical packet ID.
                    // Clear its dedupe mark without retaining/cloning the old item.
                    remove_pkt_id(data);
                    if (called_from_queue && (error.is(TelemetryError::Kind::Io, "reliable window full") ||
                                              error.is(TelemetryError::Kind::Io, "memory pressure"))) {
                        // Acceptance transferred ownership to this queue. A full
                        // receipt window is temporary credit pressure, not loss.
                        // Retain the frozen identity and skip local delivery on retry.
                        if (claim) SEDS_TRY(replace_claim_payload(*claim, std::move(data)));
                        SEDS_TRY(defer_accepted_original(context));
                        return Ok();
                    }
                    return Err(std::move(error));
                }
            }
        }
        RemoteSidePlan plan;
        if (cached_plan) {
            plan = std::move(*cached_plan);
        } else {
            SEDS_TRY_ASSIGN(plan, remote_side_plan(data, std::nullopt));
        }
        const std::vector<RouterSideId> sides = std::move(plan.target);
        if (context.claim && context.claim->ordered && !context.owner_transferred()) {
            SEDS_TRY_ASSIGN(const bool candidate, local_ordered_candidate(data, ty));
            if (candidate) return dispatch_local_ordered_group(std::move(data), sides, context, called_from_queue);
        }
        const std::optional<uint64_t> e2e_parent =
            context.owner_transferred() ? std::optional<uint64_t>(get_hash(data)) : std::nullopt;
#if SEDSNET_FEATURE_STD
        IntentGuard _retry_intent = retry_intent(e2e_parent, false);
#endif
        std::optional<ParentLease> _parent_lease = lease_e2e_send(e2e_parent);
        // Frames of an Ordered type without an end-to-end owner leave
        // toward each side in order: one a side refused waits in the
        // queue, and later ones for that side queue behind it.
        const std::optional<uint32_t> ordered_side =
            (!e2e_parent && reliable_mode(ty) == ReliableMode::Ordered) ? std::optional<uint32_t>(ty.as_u32())
                                                                        : std::nullopt;
        for (RouterSideId side : sides) {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
            SEDS_TRY_ASSIGN(const bool latest, queue_latest_egress(side, std::nullopt, data));
            if (latest) continue;
#endif
            if (ordered_side) {
                bool waits = false;
                {
                    auto st = state.lock();
                    waits = st->ordered_side_retry_queued(side, *ordered_side);
                }
                if (waits) {
                    std::optional<payload_codec::QueueReservation<RouterInner>> none;
                    SEDS_TRY(queue_ordered_side_retry(RouterTxItem(RouterTxItem::ToSide{std::nullopt, side, data}),
                                                      *ordered_side, std::nullopt, 0, 0, true, none));
                    continue;
                }
            }
            RouterItem side_data = data;
            auto [send_result, reservation] = send_queued_to_side_with_progress(side, side_data, false, context.admitted);
            if (send_result.is_err()) {
                TelemetryError e = std::move(send_result).error();
                if (is_transient_tx_error(e)) {
                    context.mark_refused();
                    if (e2e_parent) {
                        SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
                        SEDS_TRY(enqueue_e2e_child(
                            RouterTxItem(RouterTxItem::ToSide{std::nullopt, side, std::move(side_data)}), priority,
                            *e2e_parent, reservation));
                    } else if (ordered_side) {
                        SEDS_TRY(queue_ordered_side_retry(
                            RouterTxItem(RouterTxItem::ToSide{std::nullopt, side, std::move(side_data)}), *ordered_side,
                            std::nullopt, 0, 0, false, reservation));
                    } else {
                        SEDS_TRY(retry_codec_owner(
                            RouterTxItem(RouterTxItem::ToSide{std::nullopt, side, std::move(side_data)}), true,
                            reservation));
                    }
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
                    managed_order_side_gate_causal::observe(*this, "broadcast_side_retry_enqueued");
#endif
                    continue;
                }
                report_tx_failure(*this, data, std::move(e), called_from_queue);
                return Err(TelemetryError::HandlerError("tx handler failed"));
            }
        }
    } else if (RouterTxItem::ToSide* to_side = item.as_to_side()) {
        const std::optional<RouterSideId> src = to_side->src;
        const RouterSideId dst = to_side->dst;
        const EgressService egress_service = context.egress_service();
        RouterItem data = std::move(to_side->data);
        // Plain transit toward one side: routing facts parsed once.
        std::optional<SharedBytes> plain_bytes;
        std::optional<wire_format::RoutingFrameInfo> plain_frame;
        if (ignore_local && !context.claim) {
            if (const SharedBytes* bytes = data.as_packed()) {
                plain_bytes = *bytes;
                plain_frame = plain_side_frame(*plain_bytes);
                if (!plain_frame) plain_bytes.reset();
            }
        }
        std::optional<std::pair<Result<void>, SideReservation>> sent;
        if (plain_frame) {
            SEDS_TRY_ASSIGN(auto plain_sent, send_plain_to_side(src, dst, data, *plain_bytes, *plain_frame,
                                                                context.admitted, egress_service));
            if (plain_sent) sent.emplace(std::move(*plain_sent), SideReservation());
        } else {
            auto general = send_general_to_side(src, dst, data, ignore_local, called_from_queue, context, egress_service);
            if (general.is_err()) return Err(std::move(general).error());
            if (general.value()) sent.emplace(std::move(general.value()->first), std::move(general.value()->second));
        }
        if (!sent) return Ok();
        Result<void> send_result = std::move(sent->first);
        SideReservation reservation = std::move(sent->second);
        sent.reset();
        if (send_result.is_err()) {
            TelemetryError e = std::move(send_result).error();
            if (is_transient_tx_error(e)) {
                context.mark_refused();
                if (context.claim && context.claim->side_retry) {
                    SEDS_TRY(restore_e2e_child_claim(*context.claim));
                    return Ok();
                }
                SEDS_TRY_ASSIGN(const uint8_t service_priority, item_service_priority(data));
                const uint8_t retry_priority = std::max(context.priority, service_priority);
                const auto [turn_flags, immediate] = current_egress_requeue(context);
                if (!src && !context.claim && context.since) {
                    const uint64_t order = *context.since;
                    SEDS_TRY_ASSIGN(const DataType retry_ty, item_data_type(data));
                    return queue_ordered_side_retry(RouterTxItem(RouterTxItem::ToSide{src, dst, std::move(data)}),
                                                    retry_ty.as_u32(), static_cast<uint32_t>(order), retry_priority,
                                                    turn_flags, immediate, reservation);
                }
                SEDS_TRY(retry_codec_owner_at_priority(RouterTxItem(RouterTxItem::ToSide{src, dst, std::move(data)}),
                                                       true, reservation, retry_priority, turn_flags, immediate));
                return Ok();
            }
            if (!routing_config::local_services(cfg.role)) return Err(std::move(e));
            report_tx_failure(*this, data, std::move(e), called_from_queue);
            return Err(TelemetryError::HandlerError("tx handler failed"));
        }
    } else if (const RouterTxItem::EndToEndReplay* replay = item.as_end_to_end_replay()) {
        const uint64_t packet_id = replay->packet_id;
        auto retransmit = end_to_end_retransmit_sides(packet_id);
        if (!retransmit) return Ok();
        RouterItem data = std::move(std::get<0>(*retransmit));
        std::vector<RouterSideId> sides = std::move(std::get<1>(*retransmit));
        const bool plan = std::get<2>(*retransmit);
        if (plan) {
            // At most the recorded side is already there (see
            // `end_to_end_retransmit_sides`).
            SEDS_TRY_ASSIGN(RemoteSidePlan planned_plan, remote_side_plan(data, std::nullopt));
            std::vector<RouterSideId> planned = std::move(planned_plan.target);
            if (!sides.empty() && std::find(planned.begin(), planned.end(), sides.front()) == planned.end()) {
                planned.push_back(sides.front());
            }
            sides = std::move(planned);
        }
#if SEDSNET_FEATURE_STD
        IntentGuard _retry_intent = retry_intent(packet_id, true);
#endif
        std::optional<ParentLease> _parent_lease = lease_e2e_send(packet_id);
        {
            auto st = state.lock();
            sides.erase(std::remove_if(sides.begin(), sides.end(),
                                       [&](RouterSideId side) { return e2e_child_owned(st->transmit_queue, side, packet_id); }),
                        sides.end());
        }
        for (RouterSideId side : sides) {
            RouterItem side_data = data;
            auto [send_result, reservation] = send_queued_to_side_with_progress(side, side_data, false, context.admitted);
            if (send_result.is_err()) {
                TelemetryError e = std::move(send_result).error();
                if (is_transient_tx_error(e)) {
                    context.mark_refused();
                    const uint8_t retry_priority = router_item_priority_bumped(DataType::RELIABLE_ACK);
                    SEDS_TRY(enqueue_e2e_child(RouterTxItem(RouterTxItem::ToSide{std::nullopt, side, std::move(side_data)}),
                                               retry_priority, packet_id, reservation));
                    continue;
                }
                report_tx_failure(*this, data, std::move(e), called_from_queue);
                return Err(TelemetryError::HandlerError("tx handler failed"));
            }
        }
    } else {
        RouterTxItem::ReliableReplay& reliable_replay = *item.as_reliable_replay();
        const RouterSideId dst = reliable_replay.dst;
        const DataType ty = reliable_replay.ty;
        const uint32_t seq = reliable_replay.seq;
        SharedBytes bytes = std::move(reliable_replay.bytes);
        {
            auto st = state.lock();
            auto stream = st->reliable_tx.find(reliable_key(dst, ty));
            if (stream == st->reliable_tx.end()) return Ok();
            if (stream->second.next_seq == 0) return Err(TelemetryError::HandlerError("ordered hop stream failed"));
            auto sent = stream->second.sent.find(seq);
            if (sent == stream->second.sent.end()) return Ok();
            if (!shared_bytes::same_owner(sent->second.bytes, bytes)) return Ok();
            // Keep queued=true while the callback is outside Core;
            // concurrent maintenance must not manufacture another replay.
            sent->second.queued = true;
        }
        // The admission (and its side TX gate) stays held until this arm ends.
        Result<SideTxAdmission> admission = admit_side_tx(dst);
        Result<void> result;
        if (admission.is_ok()) {
            {
                auto st = state.lock();
                auto stream = st->reliable_tx.find(reliable_key(dst, ty));
                if (stream == st->reliable_tx.end()) return Ok();
                auto sent = stream->second.sent.find(seq);
                if (sent == stream->second.sent.end()) return Ok();
                if (!shared_bytes::same_owner(sent->second.bytes, bytes)) return Ok();
                if (first_hop_offer_pending(sent->second.first_offer)) sent->second.first_offer = FirstHopOffer::Active;
            }
            result = send_reliable_raw_to_admitted_side(admission.value(), bytes, false, context.admitted);
        } else {
            result = Err(admission.error());
        }
        Result<void> completion = complete_hop_offer(dst, ty, seq, bytes, result, true);
        if (result.is_err()) {
            if (is_transient_tx_error(result.error())) {
                SEDS_TRY(completion);
                context.mark_refused();
                SEDS_TRY(tx_queue_item_for_retry(
                    RouterTxItem(RouterTxItem::ReliableReplay{dst, ty, seq, std::move(bytes)}), true));
                return Ok();
            }
            return result;
        }
        SEDS_TRY(completion);
    }

    return Ok();
}

}  // namespace sedsnet::router
