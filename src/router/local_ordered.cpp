// Port of src/router/local_ordered.rs: local, non-protocol Ordered side
// continuations. One active group per type; the normal claimed Broadcast
// slot becomes the first child, not a parent. IDs/UTC stay in immutable
// data; grouping/claim matching never parses payload.
#include <cstdlib>
#include "platform.hpp"
#include <limits>

#include "memory_admission.hpp"
#include "router.hpp"
#include "router/test_hooks.hpp"

namespace sedsnet::router {

namespace {

/// `result.and(other)`: `result`'s error when it failed, else `other`.
Result<void> result_and(Result<void> result, Result<void> other) {
    if (result.is_err()) return result;
    return other;
}

bool is_transient_err(const Result<void>& result) {
    return result.is_err() && Router::is_transient_tx_error(result.error());
}

}  // namespace

ClaimUnwind::~ClaimUnwind() {
    if (router == nullptr) return;  // moved from
    if (!armed || !claim) return;
    auto st = router->state.lock();
    std::optional<size_t> index = st->claim_index(claim->token);
    if (!index) return;
    const TxQueued* row = st->transmit_queue.get(*index);
    if (row == nullptr) return;
    if (RouterInner::local_ordered_side(*row) ||
        (cancel_original && row->delivery_state == QueuedDelivery::ClaimedOrdered && row->item.as_broadcast() != nullptr)) {
        uint32_t ty = row->accepted_type;
        st->cancel_accepted_type(ty);
        st->refresh_retry_hint();
    }
}

// Covers all preclaimed siblings, including a panic before their first send.
// Exact tokens fence cleanup from a newer same-type group after cancellation.
LocalGroupUnwind::~LocalGroupUnwind() {
    if (router == nullptr) return;  // moved from
    if (!armed) return;
    auto st = router->state.lock();
    for (const auto& entry : work) {
        const TxClaim& claim = entry.second;
        std::optional<size_t> index = st->claim_index(claim.token);
        if (!index) continue;
        const TxQueued* row = st->transmit_queue.get(*index);
        if (row == nullptr || !RouterInner::local_ordered_side(*row)) continue;
        uint32_t ty = row->accepted_type;
        st->cancel_accepted_type(ty);
        st->refresh_retry_hint();
        break;
    }
}

bool RouterInner::local_ordered_side(const TxQueued& row) {
    if ((row.disposable & TX_E2E_CHILD) != 0) return false;
    const auto* to_side = row.item.as_to_side();
    if (to_side == nullptr || to_side->src.has_value()) return false;
    switch (row.delivery_state) {
        case QueuedDelivery::LocalOrderedSide:
        case QueuedDelivery::DeferredLocalOrderedSide:
        case QueuedDelivery::ClaimedLocalOrderedSide:
        case QueuedDelivery::ClaimedAnchoredLocalOrderedSide:
            return true;
        default:
            return false;
    }
}

std::optional<uint64_t> RouterInner::local_side_anchor(const TxQueued& row) {
    switch (row.delivery_state) {
        case QueuedDelivery::DeferredLocalOrderedSide:
            return row.deferred_since_ms;
        case QueuedDelivery::ClaimedAnchoredLocalOrderedSide:
            return row.retry_after_ms;
        default:
            return std::nullopt;
    }
}

void RouterInner::anchor_local_ordered_group(uint32_t ty, uint64_t first) {
    for (size_t index = 0; index < transmit_queue.len(); ++index) {
        const TxQueued* row = transmit_queue.get(index);
        if (row == nullptr) SEDSNET_PANIC("called `Option::unwrap()` on a `None` value");  // unwrap
        if (row->accepted_type != ty || !local_ordered_side(*row)) continue;
        if (std::optional<uint64_t> anchor = local_side_anchor(*row)) {
            if (*anchor != first) SEDSNET_PANIC("one immutable group anchor");  // assert_eq!(.., "one immutable group anchor")
            continue;
        }
        transmit_queue.update_metadata(index, [&](TxQueued& r) {
            switch (r.delivery_state) {
                case QueuedDelivery::LocalOrderedSide:
                    r.delivery_state = QueuedDelivery::DeferredLocalOrderedSide;
                    r.deferred_since_ms = first;
                    r.retry_after_ms = 0;  // Sibling remains immediately eligible.
                    break;
                case QueuedDelivery::ClaimedLocalOrderedSide:
                    // deferred_since remains the exact current claim token.
                    r.delivery_state = QueuedDelivery::ClaimedAnchoredLocalOrderedSide;
                    r.retry_after_ms = first;
                    break;
                default:
                    SEDSNET_PANIC("checked unanchored local sibling");  // unreachable!("checked unanchored local sibling")
            }
        });
    }
}

void RouterInner::promote_local_ordered_tail(uint32_t ty) {
    for (const TxQueued& row : transmit_queue.iter()) {
        if (row.accepted_type == ty && local_ordered_side(row)) return;
    }
    std::optional<size_t> next;
    size_t i = 0;
    for (const TxQueued& row : transmit_queue.iter()) {
        if (row.accepted_type == ty && row.delivery_state == QueuedDelivery::OrderedTail) {
            next = i;
            break;
        }
        ++i;
    }
    if (next) {
        transmit_queue.update_metadata(*next, [](TxQueued& row) { row.delivery_state = QueuedDelivery::Ordered; });
    }
}

Result<bool> Router::local_ordered_candidate(const RouterItem& data, DataType ty) const {
    if (!routing_config::local_services(cfg.role) || is_internal_control_type(ty) ||
        reliable_mode(ty) != ReliableMode::Ordered) {
        return false;
    }
    SharedStr local = sender_arc();
    if (const Packet* packet = data.as_packet()) {
        return packet->sender() == local.view() && packet->wire_target_senders().empty();
    }
    // CRC/shape-validated numeric identity works without std's hostname
    // registry. Do not decode/decrypt/hash payloads here.
    SEDS_TRY_ASSIGN(wire_format::RoutingFrameInfo frame,
                    wire_format::peek_routing_frame_info_unchecked(data.as_packed()->span()));
    return frame.envelope.source_address == packet::sender_address_u32(local.view()) &&
           frame.envelope.target_sender_count() == 0;
}

TelemetryError Router::local_ordered_retired() {
    return TelemetryError::HandlerError("local ordered claim retired before dispatch");
}

Result<void> Router::dispatch_local_side_work(RouterTxItem item, DispatchContext& context,
                                              bool called_from_queue) const {
    // Preserve the exact guard formerly installed by generic ToSide entry.
#if SEDSNET_FEATURE_STD
    IntentGuard clear_retry_intent = retry_queued_intent(context.claim);
#endif
    if (!context.claim || !context.claim->ordered || context.claim->side_retry) {
        return Err(local_ordered_retired());
    }
    TxClaim claim = *context.claim;
    Result<void> result = Ok();
    auto* to_side = item.as_to_side();
    if (to_side != nullptr && !to_side->src.has_value()) {
        result = send_local_ordered_side(to_side->dst, std::move(to_side->data), context, called_from_queue);
    } else {
        result = Err(TelemetryError::BadArg());
    }
    if (is_transient_err(result)) context.mark_refused();
    // Finish here even for the first converted side. The outer Broadcast
    // finisher then finds its old claim retired/deferred, never a child to
    // remove/promote twice. No E2E ownership flag is repurposed.
    return finish_local_ordered_claim(claim, context, std::move(result));
}

Result<void> Router::dispatch_direct_local_ordered(RouterItem data, bool ignore_local) const {
    SEDS_TRY_ASSIGN(DataType ty, item_data_type(data));
    if (SharedBytes* bytes = data.as_packed()) {
        if (bytes->len() > 0 && ((bytes->span()[0] & 0x11) == 1)) {
            // The budget snapshot is the only Core operation in staging.
            // Decode/allocator admission happens outside Core, before any new
            // original ownership. Never leave compressed data for the legacy
            // push_transmit(None) codec helper to decode under the owner.
            size_t budget;
            {
                budget = state.lock()->memory.max_queue_budget;
            }
            SEDS_TRY_ASSIGN(std::optional<sedsnet::SharedSlice<uint8_t>> raw_opt,
                            wire_format::payload_encoding_for_retention(bytes->span(), budget));
            if (!raw_opt) return Err(TelemetryError::Io("compressed local original not prepared"));
            sedsnet::SharedSlice<uint8_t> raw = std::move(*raw_opt);
            if (raw.len() > 0 && ((raw.span()[0] & 0x11) == 1)) {
                return Err(TelemetryError::Io("compressed local original not prepared"));
            }
            *bytes = shared_bytes::convert<SharedBytes>(std::move(raw));
        }
    }
    SEDS_TRY_ASSIGN(uint8_t priority, item_service_priority(data));
    TxQueued row;
    row.disposable = 0;
    row.item = RouterTxItem::Broadcast{std::move(data)};
    row.ignore_local = ignore_local;
    row.priority = priority;
    row.delivery_state = QueuedDelivery::Ordered;
    row.accepted_type = ty.as_u32();
    row.deferred_since_ms = 0;
    row.retry_after_ms = 0;
#if SEDSNET_FEATURE_STD
    std::optional<std::pair<TxWork, QueuedTxActivityGuard>> work;
#else
    std::optional<TxWork> work;
#endif
    {
        auto st = state.lock();
        std::optional<uint8_t> older;
        for (const TxQueued& queued : st->transmit_queue.iter()) {
            if (RouterInner::ordered_original_type(queued) == std::optional<DataType>(ty)) {
                older = queued.priority;
                break;
            }
        }
#if SEDSNET_FEATURE_STD
        bool can_claim = active_queued_tx.load(std::memory_order_acquire) != std::numeric_limits<size_t>::max();
#else
        bool can_claim = true;
#endif
        auto bump = [](uint32_t t) {
            uint32_t n = t + 1;
            return n > 1 ? n : 1;
        };
        uint32_t token = bump(st->ordered_claim_seq);
        while (st->claim_index(token).has_value()) token = bump(token);
        if (older) {
            row.priority = *older;
            row.delivery_state = QueuedDelivery::OrderedTail;
        } else if (can_claim) {
            row.delivery_state = QueuedDelivery::ClaimedOrdered;
            row.deferred_since_ms = static_cast<uint64_t>(token);
        }
        bool claimed = row.delivery_state == QueuedDelivery::ClaimedOrdered;
        // Admission and the final same-type race check share Core. The legacy
        // queue's capacity/protection policy remains authoritative.
        SEDS_TRY(st->push_transmit(std::move(row)));
        std::optional<TxWork> claimed_work;
        if (claimed) {
            st->ordered_claim_seq = token;
            st->tx_policy_flags |= 1;
            std::optional<size_t> index = st->claim_index(token);
            if (!index) SEDSNET_PANIC("new claimed original");  // expect("new claimed original")
            TxWork w;
            w.queued = *st->transmit_queue.get(*index);
            w.claim = TxClaim{token, true, false};
            w.owed_turn = false;
            claimed_work = std::move(w);
        }
#if SEDSNET_FEATURE_STD
        auto tracked = track_queued_tx(st.get(), std::move(claimed_work));
        if (tracked) work.emplace(std::move(*tracked));
#else
        work = std::move(claimed_work);
#endif
    }
    if (!work) return Ok();
#if SEDSNET_FEATURE_STD
    TxWork w = std::move(work->first);
    QueuedTxActivityGuard activity = std::move(work->second);
#else
    TxWork w = std::move(*work);
#endif
    ClaimUnwind unwind(this, w.claim, true, true);
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (const auto* broadcast = w.queued.item.as_broadcast()) {
        managed_order_side_gate_causal::after_tail_guard(*this, broadcast->data, false, ignore_local);
    }
#endif
    Result<void> result = dispatch_queued_item_with_origin(std::move(w), false);
    unwind.armed = false;
    return result;
}

size_t Router::side_row_cost(const TxQueued& row) {
    const auto* to_side = row.item.as_to_side();
    if (to_side == nullptr) return SIZE_MAX;
    size_t payload;
    if (const Packet* packet = to_side->data.as_packet()) {
        payload = packet->queue_byte_cost_saturated();
    } else {
        payload = sat_add(rust_size::SHARED_BYTES, to_side->data.as_packed()->len());
    }
    return TxQueued::cost_with_item(payload);
}

Result<std::optional<std::vector<std::pair<RouterTxItem, TxClaim>>>> Router::admit_local_ordered_group(
    const RouterItem& data, std::span<const RouterSideId> sides, TxClaim claim, std::optional<uint64_t> since) const {
    using Work = std::vector<std::pair<RouterTxItem, TxClaim>>;
    const size_t per = sat_add(sat_add(rust_size::TX_QUEUED_USIZE, rust_size::USIZE), rust_size::ROUTER_TX_ITEM_CLAIM);
    if (sides.size() != 0 && per > SIZE_MAX / sides.size()) return Err(TelemetryError::Io("memory pressure"));
    size_t temporary_bytes = sides.size() * per;
    SEDS_TRY(memory_admission::check(temporary_bytes, temporary_bytes));
    std::vector<std::pair<TxQueued, size_t>> children;
    std::vector<size_t> costs;
    Work work;
    work.reserve(sides.size());
    children.reserve(sides.size());
    costs.reserve(sides.size());
    for (size_t n = 0; n < sides.size(); ++n) {
        RouterSideId side = sides[n];
        TxQueued child;
        child.disposable = 0;
        child.item = RouterTxItem::ToSide{std::nullopt, side, data};
        child.ignore_local = true;
        child.priority = 0;
        // Unpublished staging row; every child is claimed atomically below.
        child.delivery_state = QueuedDelivery::LocalOrderedSide;
        child.deferred_since_ms = n == 0 ? static_cast<uint64_t>(claim.token) : 0;
        child.retry_after_ms = since.value_or(0);
        child.accepted_type = 0;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        SEDS_TRY(child.park_for_queue());
#endif
        size_t cost = side_row_cost(child);
        costs.push_back(cost);
        children.emplace_back(std::move(child), cost);
    }
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    managed_order_side_gate_causal::before_local_group_accounting(*this, claim);
#endif
    auto st = state.lock();
    std::optional<size_t> index = st->claim_index(claim.token);
    if (!index) return std::optional<Work>();
    const TxQueued* original = st->transmit_queue.get(*index);
    if (original == nullptr) SEDSNET_PANIC("called `Option::unwrap()` on a `None` value");  // unwrap
    if (original->delivery_state != QueuedDelivery::ClaimedOrdered || original->item.as_broadcast() == nullptr) {
        return Err(TelemetryError::BadArg());
    }
    uint32_t ty = original->accepted_type;
    uint8_t priority = original->priority;
    size_t old_cost = original->byte_cost();
    for (const TxQueued& row : st->transmit_queue.iter()) {
        // assert!(.., "one active local group per type")
        if (row.accepted_type == ty && RouterInner::local_ordered_side(row)) SEDSNET_PANIC("one active local group per type");
    }
    for (RouterSideId side : sides) {
        SEDS_TRY(side_ref(st.get(), side));
    }
#if SEDSNET_FEATURE_STD
    std::optional<config::PreparedSchemaGuard> schema = config::ordinary_schema_guard();
    if (!schema) return Err(TelemetryError::Io("memory pressure"));
    size_t used = st->queued_packet_budget_used(*schema);
#else
    size_t used = st->shared_queue_bytes_used();
#endif
    bool any_max = false;
    for (size_t c : costs) any_max |= c == SIZE_MAX;
    bool over = true;
    if (used >= old_cost) {
        size_t total = used - old_cost;
        bool overflow = false;
        for (size_t c : costs) {
            if (c > SIZE_MAX - total) {
                overflow = true;
                break;
            }
            total += c;
        }
        over = overflow || total > st->memory.max_queue_budget;
    }
    if (used == SIZE_MAX || any_max || over || !st->transmit_queue.fits_replacement_group(*index, costs)) {
        return Err(TelemetryError::Io("memory pressure"));
    }
    // Compute every token before publishing any converted row. Exhaustion
    // refuses the original intact; tokens never wrap into retired work.
    uint32_t next_token = st->ordered_claim_seq;
    for (size_t n = 0; n < children.size(); ++n) {
        TxQueued& child = children[n].first;
        uint32_t token;
        if (n == 0) {
            token = claim.token;
        } else {
            for (;;) {
                if (next_token == UINT32_MAX) {
                    return Err(TelemetryError::HandlerError("local ordered claim tokens exhausted"));
                }
                next_token += 1;
                if (next_token != claim.token && !st->claim_index(next_token).has_value()) break;
            }
            token = next_token;
        }
        child.delivery_state =
            since.has_value() ? QueuedDelivery::ClaimedAnchoredLocalOrderedSide : QueuedDelivery::ClaimedLocalOrderedSide;
        child.deferred_since_ms = static_cast<uint64_t>(token);
        child.accepted_type = ty;
        child.priority = priority;
        work.emplace_back(child.item, TxClaim{token, true, false});
    }
    st->transmit_queue.replace_prepared_group(*index, std::move(children), [](const TxQueued& row) { return row.priority; });
    st->ordered_claim_seq = next_token;
    st->refresh_retry_hint();
    return std::optional<Work>(std::move(work));
}

Result<void> Router::dispatch_local_ordered_group(RouterItem data, std::span<const RouterSideId> sides,
                                                  DispatchContext& context, bool called_from_queue) const {
    if (sides.empty()) return Ok();
    if (!context.claim) SEDSNET_PANIC("checked original claim");  // expect("checked original claim")
    TxClaim claim = *context.claim;
    auto admitted = admit_local_ordered_group(data, sides, claim, context.since);
    if (admitted.is_ok()) {
        if (!admitted.value()) return Err(local_ordered_retired());
        const std::vector<std::pair<RouterTxItem, TxClaim>>& work = *admitted.value();
        LocalGroupUnwind unwind(this, std::span<const std::pair<RouterTxItem, TxClaim>>(work), true);
        Result<void> result = Ok();
        for (const auto& [item, child_claim] : work) {
            DispatchContext child;
            child.priority = context.priority;
            child.claim = child_claim;
            child.since = context.since;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
            child.latest_service = context.latest_service;
#endif
            Result<void> sent = dispatch_local_side_work(item, child, called_from_queue);
            context.admitted |= child.admitted;
            if (child.refused()) context.mark_refused();
            if (sent.is_err()) {
                result = std::move(sent);
                break;
            }
        }
        if (result.is_err()) {
            context.mark_terminal();
        } else {
            unwind.armed = false;
        }
        return result;
    }
    TelemetryError error = std::move(admitted).error();
    if (is_transient_tx_error(error)) return defer_accepted_original(context);
    context.mark_terminal();
    return Err(std::move(error));
}

Result<void> Router::expire_local_ordered_claim(DataType ty, uint64_t since, TxClaim claim) const {
    uint64_t lifetime =
        sat_mul_u64(config::runtime_reliable_retransmit_ms(), static_cast<uint64_t>(config::runtime_reliable_max_retries()) + 1);
    uint64_t now = clock->now_ms();
    auto st = state.lock();
    bool current = false;
    if (!claim.side_retry && claim.ordered) {
        if (std::optional<size_t> index = st->claim_index(claim.token)) {
            const TxQueued* row = st->transmit_queue.get(*index);
            current = row != nullptr && RouterInner::local_ordered_side(*row) &&
                      row->delivery_state == QueuedDelivery::ClaimedAnchoredLocalOrderedSide &&
                      row->accepted_type == ty.as_u32() && row->retry_after_ms == since;
        }
    }
    if (!current) return Err(TelemetryError::HandlerError("local ordered claim retired before dispatch"));
    if (now >= since && now - since < lifetime) return Ok();
    // Validation and this whole-group cancellation share the exact owner. A
    // canceled old work item can never cancel a newer same-type group.
    st->cancel_accepted_type(ty.as_u32());
    st->refresh_retry_hint();
    return Err(TelemetryError::HandlerError("accepted reliable delivery expired before dispatch"));
}

Result<void> Router::send_local_ordered_side(RouterSideId side, RouterItem data, DispatchContext& context,
                                             bool called_from_queue) const {
    if (!context.claim) SEDSNET_PANIC("checked local side claim");  // expect("checked local side claim")
    TxClaim claim = *context.claim;
    SEDS_TRY_ASSIGN(DataType ty, item_data_type(data));
    // The current local-group anchor of this claim: None when the claim is
    // gone or no longer a local side row, else Some(anchor).
    auto read_anchor = [&]() -> std::optional<std::optional<uint64_t>> {
        auto st = state.lock();
        std::optional<size_t> index = st->claim_index(claim.token);
        if (!index) return std::nullopt;
        const TxQueued* row = st->transmit_queue.get(*index);
        if (row == nullptr || !RouterInner::local_ordered_side(*row)) return std::nullopt;
        return RouterInner::local_side_anchor(*row);
    };
    std::optional<std::optional<uint64_t>> current_anchor = read_anchor();
    if (!current_anchor) return Err(local_ordered_retired());
    context.since = *current_anchor;
    if (context.since) {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
        managed_order_side_gate_causal::before_local_expiry(*this, claim);
#endif
        SEDS_TRY(expire_local_ordered_claim(ty, *context.since, claim));
    }
    SEDS_TRY_ASSIGN(bool schema_current, claim_schema_is_current(ty, claim));
    if (!schema_current) return Err(local_ordered_retired());
    bool allowed;
    {
        auto st = state.lock();
        allowed = route_allowed_locked(st.get(), std::nullopt, ty, side);
    }
    if (!allowed) return Err(TelemetryError::HandlerError("local ordered side route revoked"));
    SEDS_TRY_ASSIGN(SideTxAdmission admitted_side, admit_side_tx(side));
    std::optional<SideTxAdmission> admission(std::move(admitted_side));
    {
        SEDS_TRY_ASSIGN(std::optional<payload_codec::QueueReservation<RouterInner>> reservation,
                        prepare_queued_payload(side, data));
        if (reservation) {
            std::optional<TxQueued> retained_row;
            {
                auto st = state.lock();
                if (std::optional<size_t> index = st->claim_index(claim.token)) {
                    if (const TxQueued* r = st->transmit_queue.get(*index)) retained_row = *r;
                }
            }
            if (!retained_row) return Err(local_ordered_retired());
            TxQueued row = std::move(*retained_row);
            auto* retained = row.item.as_to_side();
            if (retained == nullptr) return Err(TelemetryError::BadArg());
            retained->data = data;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
            SEDS_TRY(row.park_for_queue());
#endif
            size_t cost = side_row_cost(row);
            const auto* prepared_side = row.item.as_to_side();
            if (prepared_side == nullptr) SEDSNET_PANIC("internal error: entered unreachable code");  // unreachable!()
            RouterItem prepared = prepared_side->data;
            auto st = state.lock();
            reservation->release_locked(st.get());
            std::optional<size_t> index = st->claim_index(claim.token);
            if (!index) return Err(local_ordered_retired());
            const TxQueued* old = st->transmit_queue.get(*index);
            if (old == nullptr) SEDSNET_PANIC("called `Option::unwrap()` on a `None` value");  // unwrap
            if (!RouterInner::local_ordered_side(*old) || old->accepted_type != row.accepted_type) {
                return Err(TelemetryError::BadArg());
            }
            size_t old_cost = old->byte_cost();
            row.delivery_state = old->delivery_state;
            row.deferred_since_ms = old->deferred_since_ms;
            row.retry_after_ms = old->retry_after_ms;
#if SEDSNET_FEATURE_STD
            std::optional<config::PreparedSchemaGuard> schema = config::ordinary_schema_guard();
            if (!schema) return Err(TelemetryError::Io("memory pressure"));
            size_t used = st->queued_packet_budget_used(*schema);
#else
            size_t used = st->shared_queue_bytes_used();
#endif
            bool over = used < old_cost || (used - old_cost) > SIZE_MAX - cost ||
                        (used - old_cost) + cost > st->memory.max_queue_budget;
            size_t one[1] = {cost};
            if (used == SIZE_MAX || cost == SIZE_MAX || over ||
                !st->transmit_queue.fits_replacement_group(*index, std::span<const size_t>(one, 1))) {
                return Err(TelemetryError::Io("memory pressure"));
            }
            st->transmit_queue.replace_prepared_item(*index, std::move(row), cost);
            data = std::move(prepared);
        }
    }
    // A sibling may have recorded the first refusal while this claim was
    // outside Core preparing its retained codec owner. Re-read that live
    // anchor before effects; never continue with a stale None snapshot.
    std::optional<std::optional<uint64_t>> live_anchor = read_anchor();
    if (!live_anchor) return Err(local_ordered_retired());
    if (*live_anchor != context.since) {
        context.since = *live_anchor;
        if (*live_anchor) {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
            managed_order_side_gate_causal::before_local_expiry(*this, claim);
#endif
            SEDS_TRY(expire_local_ordered_claim(ty, **live_anchor, claim));
        }
    }
    EgressService service = context.egress_service();
    RouterItem reporting_data = data;
    Result<void> result =
        send_reliable_to_admitted_side_with_service(*admission, std::move(data), false, context.admitted, service);
    // Diagnostic callbacks may reenter the router. Release the admitted side
    // first, exactly as the legacy Broadcast caller did on return.
    admission.reset();
    if (result.is_err() && !is_transient_tx_error(result.error())) {
        TelemetryError error = std::move(result).error();
        if (const Packet* packet = reporting_data.as_packet()) {
            (void)handle_callback_error(*packet, std::nullopt, std::move(error), called_from_queue);
        } else {
            auto env = wire_format::peek_envelope_unchecked(reporting_data.as_packed()->span());
            if (env.is_ok()) {
                (void)handle_callback_error_from_env(env.value(), std::nullopt, std::move(error), called_from_queue);
            }
        }
        return Err(TelemetryError::HandlerError("tx handler failed"));
    }
    return result;
}

Result<void> Router::finish_local_ordered_claim(TxClaim claim, const DispatchContext& context,
                                                Result<void> result) const {
    uint64_t now = clock->now_ms();
    auto st = state.lock();
    std::optional<size_t> index = st->claim_index(claim.token);
    if (!index) return result_and(std::move(result), Err(local_ordered_retired()));
    const TxQueued* row = st->transmit_queue.get(*index);
    if (row == nullptr) SEDSNET_PANIC("called `Option::unwrap()` on a `None` value");  // unwrap
    if (!RouterInner::local_ordered_side(*row)) return result_and(std::move(result), Err(local_ordered_retired()));
    uint32_t ty = row->accepted_type;
    std::optional<uint64_t> anchor = RouterInner::local_side_anchor(*row);
    if (is_transient_err(result) || context.refused()) {
        if (now == UINT64_MAX) {
            st->cancel_accepted_type(ty);
            st->refresh_retry_hint();
            return Err(TelemetryError::HandlerError("accepted reliable clock exhausted"));
        }
        uint64_t retry_after = now + 1;
        uint64_t group_anchor = anchor.value_or(now);
        st->anchor_local_ordered_group(ty, group_anchor);
        st->transmit_queue.update_metadata(*index, [&](TxQueued& r) {
            r.delivery_state = QueuedDelivery::DeferredLocalOrderedSide;
            r.deferred_since_ms = group_anchor;
            r.retry_after_ms = retry_after;
        });
        st->refresh_retry_hint();
        return Ok();
    }
    if (result.is_ok() && context.admitted) {
        (void)st->transmit_queue.remove_pos(*index);
        st->promote_local_ordered_tail(ty);
        st->refresh_retry_hint();
        return Ok();
    }
    // No full callback success is proved. Partial progress/unknown owner is
    // never completion, even if an internal path returned Ok.
    st->cancel_accepted_type(ty);
    st->refresh_retry_hint();
    return result_and(std::move(result), Err(TelemetryError::HandlerError("local ordered side did not complete")));
}

}  // namespace sedsnet::router
