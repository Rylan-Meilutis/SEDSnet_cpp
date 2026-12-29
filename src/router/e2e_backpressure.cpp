// Port of src/router/e2e_backpressure.rs: stable ownership for
// publisher-side E2E retries through side backpressure.
#include <cstdlib>
#include "platform.hpp"

#include "router.hpp"

namespace sedsnet::router {

ChildUnwind::~ChildUnwind() {
    if (router == nullptr) return;  // moved from
    if (armed) (void)router->restore_e2e_child_claim(claim);
}

ParentLease::~ParentLease() {
    if (router == nullptr) return;  // moved from
    auto st = router->state.lock();
    auto it = st->end_to_end_reliable_tx.find(id);
    if (it != st->end_to_end_reliable_tx.end()) it->second->queued = false;
}

std::optional<ParentLease> Router::lease_e2e_send(std::optional<uint64_t> id) const {
    if (!id) return std::nullopt;
    {
        auto st = state.lock();
        auto it = st->end_to_end_reliable_tx.find(*id);
        if (it == st->end_to_end_reliable_tx.end()) return std::nullopt;
        it->second->queued = true;
    }
    return std::optional<ParentLease>(std::in_place, this, *id);
}

bool Router::e2e_child_owned(const BoundedDeque<TxQueued>& queue, size_t side, uint64_t parent) {
    for (const TxQueued& q : queue.iter()) {
        if ((q.disposable & TX_E2E_CHILD) == 0 || q.deferred_since_ms != parent) continue;
        const auto* to_side = q.item.as_to_side();
        if (to_side != nullptr && to_side->dst == side) return true;
    }
    return false;
}

Result<void> Router::enqueue_e2e_child(RouterTxItem item, uint8_t priority, uint64_t parent,
                                       std::optional<payload_codec::QueueReservation<RouterInner>>& reservation) const {
    auto st = state.lock();
    if (reservation) reservation->release_locked(st.get());
    TxQueued queued;
#if SEDSNET_FEATURE_STD
    queued.disposable = static_cast<uint8_t>(TX_E2E_CHILD | (is_retry_intent() ? TX_E2E_RETRY : 0));
#else
    queued.disposable = TX_E2E_CHILD;
#endif
    queued.item = std::move(item);
    queued.ignore_local = true;
    queued.priority = priority;
    queued.delivery_state = QueuedDelivery::Untracked;
    queued.accepted_type = 0;
    queued.deferred_since_ms = parent;
    queued.retry_after_ms = sat_add_u64(clock->now_ms(), 1);
    return st->push_transmit(std::move(queued));
}

Result<void> Router::restore_e2e_child_claim(TxClaim claim) const {
    auto st = state.lock();
    std::optional<size_t> index = st->claim_index(claim.token);
    if (!index) return Ok();
    st->transmit_queue.update_metadata(*index, [&](TxQueued& q) {
        q.delivery_state = QueuedDelivery::Untracked;
        q.retry_after_ms = sat_add_u64(clock->now_ms(), 1);
        if (auto* to_side = q.item.as_to_side()) to_side->src = std::nullopt;
    });
    st->refresh_retry_hint();
    return Ok();
}

Result<void> Router::finish_e2e_child_claim(TxClaim claim, uint64_t parent, const DispatchContext& context,
                                            bool ok) const {
    auto st = state.lock();
    if (std::optional<size_t> index = st->claim_index(claim.token)) {
        if (ok && !context.refused()) {
            (void)st->transmit_queue.remove_pos(*index);
            if (context.admitted) {
                auto it = st->end_to_end_reliable_tx.find(parent);
                if (it != st->end_to_end_reliable_tx.end()) it->second->last_send_ms = clock->now_ms();
            }
        } else {
            st->transmit_queue.update_metadata(*index, [&](TxQueued& q) {
                q.delivery_state = QueuedDelivery::Untracked;
                q.retry_after_ms = sat_add_u64(clock->now_ms(), 1);
                if (auto* to_side = q.item.as_to_side()) to_side->src = std::nullopt;
            });
        }
    }
    st->refresh_retry_hint();
    return Ok();
}

Result<void> Router::prepare_e2e_child_for_send(TxClaim claim, size_t side, RouterItem& data) const {
    SEDS_TRY_ASSIGN(std::optional<payload_codec::QueueReservation<RouterInner>> reservation,
                    prepare_queued_payload(side, data));
    if (!reservation) return Ok();
    auto st = state.lock();
    reservation->release_locked(st.get());
    std::optional<size_t> index = st->claim_index(claim.token);
    if (!index) return Err(TelemetryError::Io("side tx busy"));
    const TxQueued* old = st->transmit_queue.get(*index);
    if (old == nullptr) SEDSNET_PANIC("claimed child");  // expect("claimed child")
    size_t old_cost = old->byte_cost();
    TxQueued replacement = *old;
    auto* retained = replacement.item.as_to_side();
    if (retained == nullptr) return Err(TelemetryError::BadArg());
    retained->data = data;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(replacement.park_for_queue());
#endif
    size_t cost = replacement.byte_cost();
    if (sat_add(sat_sub(st->shared_queue_bytes_used(), old_cost), cost) > st->memory.max_queue_budget) {
        return Err(TelemetryError::Io("memory pressure"));
    }
    const auto* prepared_side = replacement.item.as_to_side();
    if (prepared_side == nullptr) SEDSNET_PANIC("internal error: entered unreachable code");  // unreachable!()
    RouterItem prepared = prepared_side->data;
    SEDS_TRY(st->transmit_queue.update_admitted(*index, cost, [&](TxQueued& owner) { owner = std::move(replacement); }));
    data = std::move(prepared);
    return Ok();
}

}  // namespace sedsnet::router
