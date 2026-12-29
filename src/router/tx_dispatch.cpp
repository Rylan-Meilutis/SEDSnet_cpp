// Port of src/router/tx_dispatch.rs: TX queue items, ordered retries,
// claims and queued-item dispatch.
#include "router.hpp"
#include "platform.hpp"
#include "router/test_hooks.hpp"

#include "../config.hpp"
#include "message_meta.hpp"

namespace sedsnet::router {

Result<void> Router::tx_queue_item_with_flags(RouterTxItem item, bool ignore_local) const {
    return tx_queue_item_with_flags_at(std::move(item), ignore_local, 0);
}

Result<void> Router::retry_codec_owner(RouterTxItem item, bool ignore_local,
                                       std::optional<payload_codec::QueueReservation<RouterInner>>& reservation) const {
    return retry_codec_owner_at_priority(std::move(item), ignore_local, reservation, 0, 0, false);
}

Result<void> Router::retry_codec_owner_at_priority(
    RouterTxItem item, bool ignore_local, std::optional<payload_codec::QueueReservation<RouterInner>>& reservation,
    uint8_t priority_floor, uint8_t _turn_flags, bool immediate) const {
    const RouterTxItem::ToSide* to_side = item.as_to_side();
    if (to_side == nullptr) return Err(TelemetryError::BadArg());
    SEDS_TRY_ASSIGN(const uint8_t service_priority, item_service_priority(to_side->data));
    const uint8_t priority = std::max(priority_floor, service_priority);
    const auto schema_owner = RouterInner::schema_response_owner(item);
    auto state_guard = state.lock();
    RouterInner& st = *state_guard;
    if (reservation) reservation->release_locked(st);
    const uint64_t retry_after_ms = sat_add_u64(clock->now_ms(), immediate ? 0 : 1);
    Result<void> result = st.push_transmit(TxQueued{static_cast<uint8_t>(TX_DISPOSABLE | _turn_flags), std::move(item),
                                                    ignore_local, priority, QueuedDelivery::Untracked, 0, 0,
                                                    retry_after_ms});
    if (result.is_err()) RouterInner::schema_response_owner_lost(st.discovery_side_throttle, schema_owner);
    return result;
}

Result<void> Router::queue_ordered_side_retry(
    RouterTxItem item, uint32_t ty, std::optional<uint32_t> order, uint8_t priority_floor, uint8_t turn_flags,
    bool immediate, std::optional<payload_codec::QueueReservation<RouterInner>>& reservation) const {
    const RouterTxItem::ToSide* to_side = item.as_to_side();
    if (to_side == nullptr) return Err(TelemetryError::BadArg());
    SEDS_TRY_ASSIGN(const uint8_t service_priority, item_service_priority(to_side->data));
    const uint8_t priority = std::max(priority_floor, service_priority);
    const auto schema_owner = RouterInner::schema_response_owner(item);
    auto state_guard = state.lock();
    RouterInner& st = *state_guard;
    if (reservation) reservation->release_locked(st);
    uint32_t place = 0;
    if (order) {
        place = *order;
    } else {
        st.ordered_side_seq = std::max<uint32_t>(st.ordered_side_seq + 1, 1);
        place = st.ordered_side_seq;
    }
    const uint64_t retry_after_ms = sat_add_u64(clock->now_ms(), immediate ? 0 : 1);
    Result<void> result = st.push_transmit(TxQueued{static_cast<uint8_t>(TX_DISPOSABLE | turn_flags), std::move(item), true,
                                                    priority, QueuedDelivery::Untracked, ty, uint64_t{place},
                                                    retry_after_ms});
    if (result.is_err()) RouterInner::schema_response_owner_lost(st.discovery_side_throttle, schema_owner);
    return result;
}

Result<bool> Router::claim_schema_is_current(DataType ty, std::optional<TxClaim> claim) const {
    if (!claim) return true;
    const ReliableMode expected = claim->ordered ? ReliableMode::Ordered : ReliableMode::Unordered;
    const ReliableMode current = reliable_mode(ty);
    auto st = state.lock();
    const bool owned = st->claim_index(claim->token).has_value();
    if (!owned) return false;
    if (current == expected) return true;
    st->cancel_accepted_type(ty.as_u32());
    st->refresh_retry_hint();
    return Err(TelemetryError::HandlerError("accepted reliable schema changed before dispatch"));
}

bool Router::mark_claim_local_delivered(std::optional<TxClaim> claim) const {
    if (!claim) return true;
    auto st = state.lock();
    const auto index = st->claim_index(claim->token);
    if (!index) return false;
    st->transmit_queue.update_metadata(*index, [](TxQueued& item) { item.ignore_local = true; });
    return true;
}

Result<void> Router::dispatch_queued_item(TxWork work) const {
    return dispatch_queued_item_with_origin(std::move(work), true);
}

// Initial synchronous sends retain their legacy reporting/error contract;
// queue workers alone may turn an already accepted refusal into deferral.
Result<void> Router::dispatch_queued_item_with_origin(TxWork work, bool called_from_queue) const {
#if SEDSNET_TEST_HOOKS
    test_dispatch_counter::bump();
#endif
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    managed_order_side_gate_causal::observe(*this, "dispatch_queued");
#endif
    const bool owed_turn = work.owed_turn;
    TxQueued queued = std::move(work.queued);
    const bool local_side_work = RouterInner::local_ordered_side(queued);
    const std::optional<uint64_t> parent =
        (queued.disposable & TX_E2E_CHILD) != 0 ? std::optional<uint64_t>(queued.deferred_since_ms) : std::nullopt;
    std::optional<uint64_t> since;
    if (queued.delivery_state == QueuedDelivery::DeferredOrdered ||
        queued.delivery_state == QueuedDelivery::DeferredUnordered ||
        queued.delivery_state == QueuedDelivery::DeferredLocalOrderedSide) {
        since = queued.deferred_since_ms;
    } else if (auto retry = RouterInner::ordered_side_retry(queued)) {
        since = uint64_t{std::get<2>(*retry)};
    }
    DispatchContext context;
    context.priority = queued.priority;
    context.claim = work.claim;
    context.since = since;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    context.completion_flags = static_cast<uint8_t>(queued.disposable & (TX_CANONICAL_TURN | TX_LATEST_TURN));
    context.latest_service = work.service;
#else
    context.completion_flags = 0;
#endif
    context.admitted = false;
    Result<bool> schema = (work.claim && work.claim->side_retry)
                              ? Result<bool>(true)
                              : claim_schema_is_current(DataType(queued.accepted_type), work.claim);
    if (!(schema.is_ok() && schema.value())) {
        finish_dispatch_turn(owed_turn, context);
        if (local_side_work && schema.is_ok()) return Err(local_ordered_retired());
        if (schema.is_err()) return Err(std::move(schema).error());
        return Ok();
    }
    std::optional<ChildUnwind> child_unwind;
    if (work.claim && work.claim->side_retry) child_unwind.emplace(this, *work.claim, true);
    ClaimUnwind local_unwind(this, work.claim, true, false);
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (local_side_work) {
        if (!work.claim) std::abort();  // expect("actual local claim")
        managed_order_side_gate_causal::before_local_child_dispatch(*this, *work.claim);
    }
#endif
    Result<void> result = local_side_work ? dispatch_local_side_work(std::move(queued.item), context, called_from_queue)
                                          : tx_item_impl_with_retry(std::move(queued.item), queued.ignore_local,
                                                                    called_from_queue, context);
    if (local_side_work) {
        local_unwind.armed = false;
        finish_dispatch_turn(owed_turn, context);
        return result;
    }
    local_unwind.armed = false;
    if (!called_from_queue && result.is_err()) {
        // Only this exact, still-untransmitted original is retired. A
        // callback may have canceled it and admitted a newer same-type head.
        {
            auto st = state.lock();
            if (work.claim) {
                if (auto index = st->claim_index(work.claim->token)) {
                    const TxQueued* row = st->transmit_queue.get(*index);
                    if (row != nullptr && row->delivery_state == QueuedDelivery::ClaimedOrdered &&
                        row->item.as_broadcast() != nullptr) {
                        const uint32_t ty = row->accepted_type;
                        (void)st->transmit_queue.remove_pos(*index);
                        st->promote_local_ordered_tail(ty);
                        st->refresh_retry_hint();
                    }
                }
            }
        }
        finish_dispatch_turn(owed_turn, context);
        return result;
    }
    if (work.claim) {
        const TxClaim claim = *work.claim;
        if (claim.side_retry) {
            // "child parent"
            if (!parent) SEDSNET_PANIC("child parent");
            SEDS_TRY(finish_e2e_child_claim(claim, *parent, context, result.is_ok()));
            if (child_unwind) child_unwind->armed = false;
            finish_dispatch_turn(owed_turn, context);
            return result;
        }
        std::optional<lock::RouterMutex<RouterInner>::Guard> st(state.lock());
        if (result.is_err() && !context.is_terminal() && !context.owner_transferred()) {
            const auto index = (*st)->claim_index(claim.token);
            if (!index) {
                st.reset();
                finish_dispatch_turn(owed_turn, context);
                return result;
            }
            const TxQueued* original = (*st)->transmit_queue.get(*index);
            // "claimed owner"
            if (original == nullptr) SEDSNET_PANIC("claimed owner");
            if (!original->ignore_local) {
                if (const auto* broadcast = original->item.as_broadcast()) {
                    const uint64_t id = get_hash(broadcast->data);
                    (*st)->forget_rx_id(id);
                }
            }
            st.reset();
            result = defer_accepted_original(context);
            if (result.is_ok()) {
                finish_dispatch_turn(owed_turn, context);
                return Ok();
            }
            st.emplace(state.lock());
        }
        RouterInner& inner = **st;
        if (const auto index = inner.claim_index(claim.token)) {
            const TxQueued* row = inner.transmit_queue.get(*index);
            // "claimed owner"
            if (row == nullptr) SEDSNET_PANIC("claimed owner");
            const uint32_t ty = row->accepted_type;
            if (context.is_terminal() && claim.ordered) {
                inner.cancel_accepted_type(ty);
            } else {
                (void)inner.transmit_queue.remove_pos(*index);
                if (claim.ordered) {
                    // Exactly one FIFO head per Ordered type can be eligible.
                    // Promotion changes metadata only, retaining the admitted payload.
                    std::optional<size_t> next;
                    size_t position = 0;
                    for (const TxQueued& item : inner.transmit_queue.iter()) {
                        if (item.delivery_state == QueuedDelivery::OrderedTail && item.accepted_type == ty) {
                            next = position;
                            break;
                        }
                        position += 1;
                    }
                    if (next) {
                        inner.transmit_queue.update_metadata(
                            *next, [](TxQueued& item) { item.delivery_state = QueuedDelivery::Ordered; });
                    }
                }
            }
        }
        inner.refresh_retry_hint();
    }
    finish_dispatch_turn(owed_turn, context);
    return result;
}

std::pair<uint8_t, bool> Router::current_egress_requeue(const DispatchContext& context) const {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    {
        const EgressService service = context.egress_service();
        auto st = state.lock();
        if (service.side == 0 || service.token != st->latest_service_seq ||
            st->latest_side() != std::optional<RouterSideId>(static_cast<size_t>(service.side - 1))) {
            return {0, false};
        }
    }
#endif
    return {context.canonical_turn_flags(), context.yielded_canonical_turn()};
}

void Router::finish_dispatch_turn(bool owed_turn, const DispatchContext& context) const {
    auto guard = state.lock();
    RouterInner& st = *guard;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (context.latest_service.side != 0 && context.latest_service.token == st.latest_service_seq &&
        st.latest_side() == std::optional<RouterSideId>(static_cast<size_t>(context.latest_service.side - 1))) {
        int kind = 0;
        if ((context.completion_flags & TX_CANONICAL_OWED) != 0) {
            kind = 1;
        } else if ((context.completion_flags & TX_LATEST_TURN) != 0) {
            kind = 2;
        }
        if (kind == 1) {
            st.latest_turn_phase = context.admitted ? 2 : context.refused() ? 1 : 0;
        } else if (kind == 2) {
            if (context.admitted) {
                st.latest_turn_phase = st.latest_turn_credit > 0 ? 2 : 0;
            } else {
                st.latest_turn_phase = context.refused() ? 2 : 0;
            }
        }
    }
#endif
    st.transmit_queue.finish_deferred_turn(context.priority, owed_turn, context.admitted, context.refused(),
                                           st.tx_priority_burst);
}

Result<void> Router::expire_deferred_original(DataType ty, uint64_t since, bool ordered) const {
    const uint64_t lifetime =
        sat_mul_u64(config::runtime_reliable_retransmit_ms(), uint64_t{config::runtime_reliable_max_retries()} + 1);
    const uint64_t now = clock->now_ms();
    if (now >= since && now - since < lifetime) return Ok();
    if (ordered) {
        auto st = state.lock();
        st->cancel_accepted_type(ty.as_u32());
        st->refresh_retry_hint();
    }
    return Err(TelemetryError::HandlerError("accepted reliable delivery expired before dispatch"));
}

Result<void> Router::defer_accepted_original(DispatchContext& context) const {
    return defer_accepted_original_with(context, false);
}

// Park an accepted original that no side can reach. Re-dispatching it
// every millisecond burned the whole queue budget while a destination
// stayed unreachable. It now waits until routing state changes (see
// `RouterInner::wake_unroutable_parked`), with a doubling, bounded
// re-check as a fallback. The re-check never passes the delivery
// lifetime, so expiry still fires on time.
Result<void> Router::park_unroutable_original(DispatchContext& context) const {
    return defer_accepted_original_with(context, true);
}

Result<void> Router::defer_accepted_original_with(DispatchContext& context, bool unroutable) const {
    context.mark_refused();
    if (!context.claim) return Err(TelemetryError::Io("reliable owner unavailable"));
    const TxClaim claim = *context.claim;
    const uint64_t now = clock->now_ms();
    if (now == UINT64_MAX) {
        context.mark_terminal();
        return Err(TelemetryError::HandlerError("accepted reliable clock exhausted"));
    }
    uint64_t retry_after_ms = now + 1;
    const uint64_t since = context.since.value_or(now);
    if (unroutable) {
        const uint64_t lifetime =
            sat_mul_u64(config::runtime_reliable_retransmit_ms(), uint64_t{config::runtime_reliable_max_retries()} + 1);
        const uint64_t waited = sat_sub_u64(now, since);
        const uint64_t recheck = sat_add_u64(now, std::clamp<uint64_t>(waited, 1, UNROUTABLE_RECHECK_MAX_MS));
        retry_after_ms = std::max(std::min(recheck, sat_add_u64(since, lifetime)), retry_after_ms);
    }
    auto st = state.lock();
    const auto index = st->claim_index(claim.token);
    if (!index) return Ok();
    st->transmit_queue.update_metadata(*index, [&](TxQueued& item) {
        item.delivery_state = claim.ordered ? QueuedDelivery::DeferredOrdered : QueuedDelivery::DeferredUnordered;
        item.deferred_since_ms = since;
        item.retry_after_ms = retry_after_ms;
    });
    st->tx_policy_flags |= 1;
    st->unroutable_parked |= unroutable;
    return Ok();
}

Result<void> Router::replace_claim_payload(TxClaim claim, RouterItem data) const {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(data.park_for_queue());
#endif
    const size_t payload_cost = router_item_byte_cost(data);
    auto st = state.lock();
    auto index = st->claim_index(claim.token);
    if (!index) return Ok();
    const TxQueued* original = st->transmit_queue.get(*index);
    // "claimed owner"
    if (original == nullptr) SEDSNET_PANIC("claimed owner");
    const size_t old_cost = original->byte_cost();
    const size_t new_cost = sat_add(sat_sub(old_cost, original->item.byte_cost()), payload_cost);
    const uint8_t priority = original->priority;
    const size_t growth = sat_sub(new_cost, old_cost);
    if (growth != 0) SEDS_TRY(st->make_shared_queue_room(growth, priority, nullptr));
    index = st->claim_index(claim.token);
    if (!index) return Ok();
    return st->transmit_queue.update_admitted(*index, new_cost, [&](TxQueued& item) {
        item.item = RouterTxItem(RouterTxItem::Broadcast{std::move(data)});
    });
}

Result<void> Router::tx_queue_item_for_retry(RouterTxItem item, bool ignore_local) const {
    return tx_queue_item_with_flags_at(std::move(item), ignore_local, sat_add_u64(clock->now_ms(), 1));
}

Result<void> Router::tx_queue_item_with_flags_at(RouterTxItem item, bool ignore_local, uint64_t retry_after_ms) const {
    uint8_t priority = 0;
    if (const auto* broadcast = item.as_broadcast()) {
        SEDS_TRY_ASSIGN(priority, item_service_priority(broadcast->data));
    } else if (item.as_end_to_end_replay() != nullptr) {
        priority = router_item_priority_bumped(DataType::RELIABLE_ACK);
    } else if (const auto* to_side = item.as_to_side()) {
        SEDS_TRY_ASSIGN(priority, item_service_priority(to_side->data));
    } else {
        priority = router_item_priority_bumped(item.as_reliable_replay()->ty);
    }
    return tx_queue_item_with_priority_at(std::move(item), ignore_local, priority, retry_after_ms);
}

Result<void> Router::tx_queue_item_with_priority(RouterTxItem item, bool ignore_local, uint8_t priority) const {
    return tx_queue_item_with_priority_at(std::move(item), ignore_local, priority, 0);
}

Result<void> Router::tx_queue_item_with_priority_at(RouterTxItem item, bool ignore_local, uint8_t priority,
                                                    uint64_t retry_after_ms) const {
    return tx_queue_item_with_priority_and_turn_at(std::move(item), ignore_local, priority, retry_after_ms, 0);
}

Result<void> Router::tx_queue_item_with_priority_and_turn_at(RouterTxItem item, bool ignore_local, uint8_t priority,
                                                             uint64_t retry_after_ms, uint8_t turn_flags) const {
    auto st = state.lock();
    SEDS_TRY(st->push_transmit(TxQueued{static_cast<uint8_t>(TX_DISPOSABLE | turn_flags), std::move(item), ignore_local,
                                        priority, QueuedDelivery::Untracked, 0, 0, retry_after_ms}));
    return Ok();
}

Result<void> Router::tx_queue_item(RouterTxItem item) const { return tx_queue_item_with_flags(std::move(item), false); }

Result<SideTxAdmission> Router::admit_side_tx(RouterSideId side) const {
    RouterSideOptions opts;
    RouterTxHandlerFn handler;
#if SEDSNET_FEATURE_STD
    std::shared_ptr<lock::ReentryGate> gate;
#endif
    {
        auto st = state.lock();
        SEDS_TRY_ASSIGN(const RouterSide* side_ref_, side_ref(*st, side));
#if SEDSNET_FEATURE_STD
        if (auto it = st->side_transport.find(side); it != st->side_transport.end()) gate = it->second->tx_callback_gate;
#endif
        opts = side_ref_->opts;
        handler = side_ref_->tx_handler;
    }
#if SEDSNET_FEATURE_STD
    std::optional<lock::ActiveSideTxGuard> guard =
        gate ? try_enter_side_tx_gate(side, std::move(gate)) : std::optional<lock::ActiveSideTxGuard>();
#else
    std::optional<lock::ReentryGate::Guard> guard = try_enter_side_tx(side);
#endif
    if (!guard) return Err(TelemetryError::Io("side tx busy"));
    return SideTxAdmission{side, std::move(opts), std::move(handler), std::move(*guard)};
}

}  // namespace sedsnet::router
