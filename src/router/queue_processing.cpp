// Port of src/router/queue_processing.rs: callback errors and TX/RX/all-queue
// processing passes.
#include "router.hpp"

#include <algorithm>

#include "diag_text.hpp"
#include "memory_admission.hpp"
#include "small_sort.hpp"

namespace sedsnet::router {

namespace {

/// `recipients.sort(); recipients.dedup()` (`small_sort::sort` then
/// `Vec::dedup`).
void sort_dedup(std::vector<DataEndpoint>& recipients) {
    small_sort::sort(std::span<DataEndpoint>(recipients));
    recipients.erase(std::unique(recipients.begin(), recipients.end()), recipients.end());
}

/// The schema-response bookkeeping both queue clears share: a response in
/// flight is cancelled and marked pending again.
void reset_schema_responses(RouterInner& st) {
    for (auto& [side, response] : st.discovery_side_throttle) {
        (void)side;
        if (response.schema_response_active()) {
            response.set_schema_response_active(false);
            response.schema_response_phase = SchemaResponsePhase::Idle;
            response.set_schema_response_pending(true);
        }
    }
}

}  // namespace

Result<void> Router::handle_callback_error(const Packet& pkt, std::optional<DataEndpoint> dest, TelemetryError e,
                                           bool called_from_queue) const {
    if (!routing_config::local_services(cfg.role)) return Err(std::move(e));

    // Allocator refusal is backpressure, not a diagnostic packet. Even
    // formatting an error string can exhaust the remaining small blocks.
    if (e.is(TelemetryError::Kind::Io, "memory pressure")) return Err(std::move(e));

    const SharedStr device = sender_arc();
    const std::string error_msg = dest ? diag_text::handler_failed(dest, false, device.view(), e)
                                       : diag_text::tx_handler_failed(device.view(), e);

    std::vector<DataEndpoint> recipients;
    for (DataEndpoint ep : pkt.endpoints()) {
        if (cfg.is_local_endpoint(ep)) recipients.push_back(ep);
    }
    sort_dedup(recipients);

    if (dest) {
        recipients.erase(std::remove(recipients.begin(), recipients.end(), *dest), recipients.end());
    }

    // A side TX failure cannot be reported through the same failed
    // transport. Doing so recursively creates TelemetryError packets until
    // an embedded caller exhausts its stack.
    if (recipients.empty() && !dest) {
        fallback_stdout(error_msg);
        return Ok();
    }

    // Local endpoint failures may still be reported to the packet's other
    // endpoints when no local error recipient exists.
    if (recipients.empty()) {
        recipients.assign(pkt.endpoints().begin(), pkt.endpoints().end());
        sort_dedup(recipients);
        if (dest) {
            recipients.erase(std::remove(recipients.begin(), recipients.end(), *dest), recipients.end());
        }
    }

    if (recipients.empty()) {
        fallback_stdout(error_msg);
        return Ok();
    }

    SharedBytes payload = make_error_payload(error_msg);

    const SharedStr sender = sender_arc();
    SEDS_TRY_ASSIGN(Packet error_pkt,
                    Packet::make(DataType::TELEMETRY_ERROR, recipients, sender.view(), packet_timestamp_ms(),
                                 shared_bytes::convert<sedsnet::SharedSlice<uint8_t>>(std::move(payload))));

    return emit_internal_tx(RouterTxItem(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(error_pkt))}), false,
                            called_from_queue);
}

// ---------- PUBLIC API: queues ----------

Result<void> Router::process_tx_queue() const { return process_tx_queue_with_timeout(0); }

Result<void> Router::process_all_queues() const { return process_all_queues_with_timeout(0); }

void Router::clear_queues() const {
    {
        auto st = state.lock();
        st->retain_transmit([](const TxQueued&) { return false; });
        st->transmit_queue.cancel_deferred_turn();
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        if (st->latest_turn_phase < 3) {
            st->latest_turn_phase = 0;
            st->latest_turn_credit = 0;
        }
#endif
        reset_schema_responses(*st);
        st->tx_policy_flags &= static_cast<uint8_t>(~1u);
        st->received_queue.clear();
        st->rx_priority_burst = 0;
    }
    if (isr_rx_queue) (void)isr_rx_queue->clear();
}

void Router::clear_rx_queue() const {
    {
        auto st = state.lock();
        st->received_queue.clear();
        st->rx_priority_burst = 0;
    }
    if (isr_rx_queue) (void)isr_rx_queue->clear();
}

void Router::clear_tx_queue() const {
    auto st = state.lock();
    st->retain_transmit([](const TxQueued&) { return false; });
    st->transmit_queue.cancel_deferred_turn();
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (st->latest_turn_phase < 3) {
        st->latest_turn_phase = 0;
        st->latest_turn_credit = 0;
    }
#endif
    reset_schema_responses(*st);
    st->tx_priority_burst = 0;
    st->tx_policy_flags &= static_cast<uint8_t>(~1u);
}

#if SEDSNET_TEST_HOOKS
std::optional<TxWork> Router::pop_transmit_queue_locked(RouterInner& st, uint64_t now_ms, bool control_only) {
    PassBusySides busy;
    return pop_transmit_queue_skipping(st, now_ms, control_only, busy);
}
#endif

std::optional<TxWork> Router::pop_transmit_queue_skipping(RouterInner& st, uint64_t now_ms, bool control_only,
                                                          PassBusySides& busy) {
    const bool slow = (st.tx_policy_flags & 1) != 0;
    uint32_t next_token = std::max<uint32_t>(st.ordered_claim_seq + 1, 1);
    if (slow) {
        while (st.claim_index(next_token).has_value()) next_token = std::max<uint32_t>(next_token + 1, 1);
    }
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    const std::optional<RouterSideId> latest_blocked = st.latest_blocked_side(now_ms);
    const std::optional<size_t> latest_turn = st.latest_turn_selection(!latest_blocked.has_value(), now_ms);
    const std::optional<RouterSideId> latest_side = st.latest_side();
    size_t latest_frame = 0;
    if (latest_side) {
        const auto& sides = st.sides.get();
        if (*latest_side < sides.size() && sides[*latest_side]) latest_frame = sides[*latest_side]->opts.max_frame_bytes;
    }
#endif
    // After a refusal, work for other sides goes first; when nothing else
    // can go, the refusing sides are offered their frames again.
    bool passing_over = busy.due(now_ms);
    auto eligible = [&](const VecDeque<TxQueued>& queue, const TxQueued& item) -> bool {
        switch (item.delivery_state) {
            case QueuedDelivery::ClaimedOrdered:
            case QueuedDelivery::ClaimedUnordered:
            case QueuedDelivery::OrderedTail:
            case QueuedDelivery::ClaimedLocalOrderedSide:
            case QueuedDelivery::ClaimedAnchoredLocalOrderedSide:
                return false;
            default:
                break;
        }
        if (item.retry_after_ms > now_ms) return false;
        if (control_only && item.priority < 200) return false;
        if (passing_over && busy.passes_over(item)) return false;
        if (RouterInner::ordered_side_retry_waits(queue, item)) return false;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        const bool turn_ready = !latest_turn || !managed_turn_item(item, latest_side, latest_frame) ||
                                queue.get(*latest_turn) == &item;
        if (!turn_ready) return false;
        if ((item.disposable & TX_LATEST_PENDING) != 0) {
            const auto* to_side = item.item.as_to_side();
            if (to_side != nullptr && latest_blocked == std::optional<RouterSideId>(to_side->dst)) return false;
        }
#endif
        return true;
    };
    auto priority_of = [](const TxQueued& item) { return item.priority; };
    // A pick that passes over refusing sides is an extra turn for the
    // others, outside the priority rotation: it neither spends nor resets
    // the bounded turn lower bands are owed (on the refusing side too).
    const uint8_t burst_before = st.tx_priority_burst;
    const auto fair_before = st.transmit_queue.fair_state();
    std::optional<std::pair<size_t, bool>> selection = st.transmit_queue.select_front_fair_deferred(
        st.tx_priority_burst, MAX_PRIORITY_BURST, priority_of, std::ref(eligible));
    if (passing_over && selection) {
        st.tx_priority_burst = burst_before;
        st.transmit_queue.restore_fair_state(fair_before);
        selection->second = false;
    }
    if (!selection && passing_over) {
        passing_over = false;
        selection = st.transmit_queue.select_front_fair_deferred(st.tx_priority_burst, MAX_PRIORITY_BURST, priority_of,
                                                                 std::ref(eligible));
        busy.clear();
    } else {
        busy.passed_over = passing_over;
    }
    if (!selection) return std::nullopt;
    const size_t selected = selection->first;
    const bool owed_turn = selection->second;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (latest_turn == std::optional<size_t>(selected)) {
        if (st.latest_service_seq != UINT32_MAX) {
            st.latest_service_seq += 1;
        } else {
            st.tx_policy_flags &= 1;
            st.latest_turn_phase = 0;
            st.latest_turn_credit = 0;
            st.clear_canonical_turn_flags();
        }
        if (st.latest_side().has_value()) {
            const TxQueued* chosen = st.transmit_queue.get(selected);
            if (chosen == nullptr) return std::nullopt;
            if (st.canonical_catalog_owner(*chosen)) {
                st.latest_turn_phase = 3;
            } else if (auto side = st.latest_side()) {
                const TxQueued* queued = st.transmit_queue.get(selected);
                if (queued != nullptr && (queued->disposable & TX_LATEST_TURN) == 0) {
                    if (auto it = st.side_transport.find(*side);
                        it != st.side_transport.end() && it->second->tx_chunk_progress) {
                        // A genuinely new logical report cannot inherit an old
                        // cursor classification left by cancellation or rebind.
                        it->second->tx_chunk_progress->clear_latest_owner();
                    }
                }
                st.latest_turn_phase = 4;
                st.transmit_queue.update_metadata(selected, [](TxQueued& q) { q.disposable |= TX_LATEST_TURN; });
            }
        }
    }
#endif
    const TxQueued* current = st.transmit_queue.get(selected);
    if (current == nullptr) return std::nullopt;
    const bool local_side = RouterInner::local_ordered_side(*current);
    const std::optional<uint64_t> local_anchor = RouterInner::local_side_anchor(*current);
    const bool reliable = local_side || RouterInner::reliable_original_type(*current).has_value();
    const bool ordered = reliable && RouterInner::ordered_original_type(*current).has_value();
    const bool child = (current->disposable & TX_E2E_CHILD) != 0;
    TxQueued queued;
    std::optional<TxClaim> claim;
    if (child) {
        queued = *current;
        st.transmit_queue.update_metadata(selected, [&](TxQueued& item) {
            item.delivery_state = QueuedDelivery::ClaimedUnordered;
            if (auto* to_side = item.item.as_to_side()) to_side->src = static_cast<size_t>(next_token);
        });
        st.ordered_claim_seq = next_token;
        claim = TxClaim{next_token, false, true};
    } else if (reliable) {
        queued = *current;
        st.transmit_queue.update_metadata(selected, [&](TxQueued& item) {
            if (local_side && local_anchor) {
                item.delivery_state = QueuedDelivery::ClaimedAnchoredLocalOrderedSide;
            } else if (local_side) {
                item.delivery_state = QueuedDelivery::ClaimedLocalOrderedSide;
            } else if (ordered) {
                item.delivery_state = QueuedDelivery::ClaimedOrdered;
            } else {
                item.delivery_state = QueuedDelivery::ClaimedUnordered;
            }
            item.deferred_since_ms = uint64_t{next_token};
            if (local_anchor) item.retry_after_ms = *local_anchor;
        });
        st.ordered_claim_seq = next_token;
        claim = TxClaim{next_token, ordered, false};
    } else {
        auto removed = st.transmit_queue.remove_pos(selected);
        if (!removed) return std::nullopt;
        queued = std::move(*removed);
    }
    if (claim) {
        st.tx_policy_flags |= 1;
    } else if (slow) {
        st.refresh_retry_hint();
    }
    // Selecting work transfers it to encoding/transport ownership. Even a
    // refused first callback may have advanced codec history. Never coalesce it.
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if ((queued.disposable & TX_LATEST_PENDING) != 0) {
        queued.disposable = static_cast<uint8_t>(TX_HISTORY_OWNED | (queued.disposable & TX_LATEST_TURN));
    }
    EgressService service;
    service.token = st.latest_service_seq;
    service.side = st.latest_dispatch_tag(queued);
    service.kind = (queued.disposable & TX_CANONICAL_OWED) != 0 ? 1 : (queued.disposable & TX_LATEST_TURN) != 0 ? 2 : 0;
#endif
    TxWork work;
    work.queued = std::move(queued);
    work.claim = claim;
    work.owed_turn = owed_turn;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    work.service = service;
#endif
    return work;
}

Result<void> Router::process_tx_queue_with_timeout_impl(uint32_t timeout_ms) const {
    Result<void> result = process_tx_queue_pass(timeout_ms);
    // Due delta batches leave after the pass's queued frames, so a batch
    // never takes the link ahead of an ABORT or command already waiting.
#if SEDSNET_FEATURE_BATCH_DELTA
    batch_flush_due();
#endif
    return result;
}

Result<void> Router::process_tx_queue_pass(uint32_t timeout_ms) const {
    expire_side_chunks();
    const uint64_t start = clock->now_ms();
    PassBusySides busy;
    for (;;) {
        SEDS_TRY_ASSIGN(const bool received_control,
                        memory_admission::allow_drain(drain_queued_control_rx_before_tx(start, timeout_ms)));
        const bool control_budget_used =
            received_control && timeout_ms != 0 && clock->now_ms() - start >= uint64_t{timeout_ms};
        // Complete one RX/TX pair even after a cooperative RX overrun.
        // Defer timeout cancellation until queued receipts are serviced.
        if (!control_budget_used) SEDS_TRY(process_queue_pass_timeouts(clock->now_ms()));

        auto pkt_opt = [&] {
            auto st = state.lock();
            const uint64_t pick_now = clock->now_ms();
            busy.take_failures(*st, pick_now);
#if SEDSNET_FEATURE_STD
            std::optional<TxWork> work;
            if (active_queued_tx.load(std::memory_order_acquire) != SIZE_MAX) {
                work = pop_transmit_queue_skipping(*st, pick_now, false, busy);
            }  // else: leave ownership queued; never wrap the active total.
            return track_queued_tx(*st, std::move(work));
#else
            return pop_transmit_queue_skipping(*st, pick_now, false, busy);
#endif
        }();
        if (!pkt_opt) break;
#if SEDSNET_FEATURE_STD
        TxWork pkt = std::move(pkt_opt->first);
#else
        TxWork pkt = std::move(*pkt_opt);
#endif
        busy.dispatched(pkt);
        SEDS_TRY(dispatch_queued_item(std::move(pkt)));
        if (timeout_ms != 0 && clock->now_ms() - start >= uint64_t{timeout_ms}) break;
    }
    return Ok();
}

Result<void> Router::process_tx_queue_with_timeout(uint32_t timeout_ms) const {
#if SEDSNET_FEATURE_TIMESYNC
    SEDS_TRY(memory_admission::allow_drain(poll_timesync()));
#endif
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    return process_tx_queue_with_timeout_impl(timeout_ms);
}

Result<void> Router::dispatch_tx_queue_with_timeout(uint32_t timeout_ms) const {
    return process_tx_queue_with_timeout_impl(timeout_ms);
}

Result<void> Router::process_rx_queue_item(RouterRxItem item) const { return rx_item(item, true); }

Result<void> Router::process_rx_queue_with_timeout_impl(uint32_t timeout_ms) const {
    expire_side_chunks();
    const uint64_t start = clock->now_ms();
    for (;;) {
        std::optional<RouterRxItem> isr_item;
        if (isr_rx_queue) {
            auto popped = isr_rx_queue->pop_front();
            if (popped.is_ok()) isr_item = std::move(popped).value();
        }
        // Frames the ISR queued raw get their FEC ingest here, in task context.
#if SEDSNET_FEC_RX
        if (isr_item && fec_isr_rx(*isr_item)) continue;
#endif
        std::optional<RouterRxItem> item_opt = std::move(isr_item);
        if (!item_opt) {
            auto st = state.lock();
            item_opt = st->pop_received_fair();
        }
        if (!item_opt) break;
        SEDS_TRY(process_rx_queue_item(std::move(*item_opt)));
        if (timeout_ms != 0 && clock->now_ms() - start >= uint64_t{timeout_ms}) break;
    }
    return Ok();
}

Result<void> Router::process_rx_queue_with_timeout(uint32_t timeout_ms) const {
#if SEDSNET_FEATURE_TIMESYNC
    SEDS_TRY(memory_admission::allow_drain(poll_timesync()));
#endif
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    return process_rx_queue_with_timeout_impl(timeout_ms);
}

Result<bool> Router::process_one_queued_rx() const {
    std::optional<RouterRxItem> isr_item;
    if (isr_rx_queue) {
        auto popped = isr_rx_queue->pop_front();
        if (popped.is_ok()) isr_item = std::move(popped).value();
    }
    // Frames the ISR queued raw get their FEC ingest here, in task context.
#if SEDSNET_FEC_RX
    if (isr_item && fec_isr_rx(*isr_item)) return true;
#endif
    std::optional<RouterRxItem> item = std::move(isr_item);
    if (!item) {
        auto st = state.lock();
        item = st->pop_received_fair();
    }
    if (!item) return false;
    SEDS_TRY(process_rx_queue_item(std::move(*item)));
    return true;
}

Result<void> Router::process_all_queues_with_timeout_impl(uint32_t timeout_ms) const {
    Result<void> result = process_all_queues_pass(timeout_ms);
    // After the pass's queued frames, as in the transmit-only pass.
#if SEDSNET_FEATURE_BATCH_DELTA
    batch_flush_due();
#endif
    return result;
}

Result<void> Router::process_all_queues_pass(uint32_t timeout_ms) const {
    // Share the deadline between directions. Splitting a 1 ms budget in
    // half rounded TX down to zero and serviced only one transmit item,
    // even when the remainder of the pass was idle. One TX/RX pair is
    // atomic for fairness; a slow handler may overrun the deadline.
    const bool receive_first = !routing_config::local_services(cfg.role);
    const uint64_t start = clock->now_ms();
    // One clock reading serves a pass's timeout and transmit decisions
    // until work that can run callbacks (received items) intervenes; the
    // pass's own deadline checks still read the clock.
    std::optional<uint64_t> pass_now = start;
    // Abandoned chunk transfers expire first, under the first control
    // check's lock.
    std::optional<uint64_t> expire_at = start;
    PassBusySides busy;
    for (;;) {
        // Without std, a pass with no control item serves its idle timeouts
        // under the control check's lock, at the pass's clock reading.
        std::optional<uint64_t> prologue_now;
#if !SEDSNET_FEATURE_STD
        if (pass_now) {
            prologue_now = *pass_now;
            pass_now.reset();
        } else {
            prologue_now = clock->now_ms();
        }
#endif
        bool timeouts_done = false;
        std::optional<uint64_t> expire_now = expire_at;
        expire_at.reset();
        SEDS_TRY_ASSIGN(const bool received_control,
                        memory_admission::allow_drain(drain_queued_control_rx_or_timeouts(
                            start, timeout_ms, expire_now, prologue_now, timeouts_done)));
        std::optional<uint64_t> candidate = prologue_now;
        if (!candidate) {
            candidate = pass_now;
            pass_now.reset();
        }
        uint64_t now = (candidate && !received_control) ? *candidate : clock->now_ms();
        bool did_any = received_control;
        const bool control_budget_used = received_control && timeout_ms != 0 && now - start >= uint64_t{timeout_ms};
        if (!control_budget_used && !timeouts_done) SEDS_TRY(process_queue_pass_timeouts(now));

        if (receive_first && !control_budget_used) {
            SEDS_TRY_ASSIGN(const bool processed, process_one_queued_rx());
            if (processed) {
                did_any = true;
                now = clock->now_ms();
            }
        }

        auto pkt_opt = [&] {
            auto st = state.lock();
            busy.take_failures(*st, now);
            // Complete one fair TX even after RX uses the deadline.
            // Priority burst limits still prefer and protect queued ACKs.
#if SEDSNET_FEATURE_STD
            std::optional<TxWork> work;
            if (active_queued_tx.load(std::memory_order_acquire) != SIZE_MAX) {
                work = pop_transmit_queue_skipping(*st, now, false, busy);
            }  // else: leave ownership queued; never wrap the active total.
            return track_queued_tx(*st, std::move(work));
#else
            return pop_transmit_queue_skipping(*st, now, false, busy);
#endif
        }();
        if (pkt_opt) {
#if SEDSNET_FEATURE_STD
            TxWork pkt = std::move(pkt_opt->first);
#else
            TxWork pkt = std::move(*pkt_opt);
#endif
            busy.dispatched(pkt);
            SEDS_TRY(dispatch_queued_item(std::move(pkt)));
            did_any = true;
        }
        pkt_opt.reset();
        // Control reception must not starve queued ACKs/transmissions.
        if (control_budget_used) return Ok();
        if (!receive_first) {
            SEDS_TRY_ASSIGN(const bool processed, process_one_queued_rx());
            did_any |= processed;
        }
        if (!did_any) break;
        if (timeout_ms != 0) {
            const uint64_t later = clock->now_ms();
            if (later - start >= uint64_t{timeout_ms}) break;
            pass_now = later;
        }
        // Work emptied both queues: another pass would only repeat this
        // pass's timeout and control checks at the same time and find
        // nothing. With one frame per call that idle pass was a third of
        // the fixed per-call cost.
        if (queues_empty()) break;
    }

    return Ok();
}

Result<void> Router::process_all_queues_with_timeout(uint32_t timeout_ms) const {
#if SEDSNET_FEATURE_TIMESYNC
    SEDS_TRY(memory_admission::allow_drain(poll_timesync()));
#endif
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    return process_all_queues_with_timeout_impl(timeout_ms);
}

Result<void> Router::drain_queues_with_timeout(uint32_t timeout_ms) const {
    return process_all_queues_with_timeout_impl(timeout_ms);
}

Result<void> Router::periodic(uint32_t timeout_ms) const {
    fec_flush_due();
#if SEDSNET_FEATURE_TIMESYNC
    SEDS_TRY(memory_admission::allow_drain(poll_timesync()));
#endif
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    return process_all_queues_with_timeout_impl(timeout_ms);
}

Result<void> Router::periodic_no_timesync(uint32_t timeout_ms) const {
    fec_flush_due();
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    return process_all_queues_with_timeout_impl(timeout_ms);
}

}  // namespace sedsnet::router
