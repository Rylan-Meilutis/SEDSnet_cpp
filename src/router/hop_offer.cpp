// Port of src/router/hop_offer.rs: hop ownership, first-hop offers and
// packed side frame offers.
#include "router.hpp"
#include "router/test_hooks.hpp"

#include <bit>
#include <climits>

#include "memory_admission.hpp"
#include "message_meta.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

namespace {

bool packed_handler(const RouterTxHandlerFn& handler) {
    return handler.as_packed() != nullptr || handler.as_packed_with_priority() != nullptr;
}

/// `sent_order.retain(|candidate| *candidate != seq)`.
void retain_not_seq(VecDeque<uint32_t>& order, uint32_t seq) {
    for (size_t i = order.len(); i-- > 0;) {
        if (*order.get(i) == seq) (void)order.remove(i);
    }
}

}  // namespace

Result<std::optional<SharedBytes>> Router::encode_hop_owner(RouterItem data, DataType ty, uint8_t flags,
                                                            uint32_t seq) const {
    using Out = std::optional<SharedBytes>;
    if (const Packet* packet = data.as_packet()) {
        SEDS_TRY_ASSIGN(SharedBytes bytes, pack_packet_for_router(*packet, wire_format::ReliableHeader{flags, seq, 0}));
        return Out(std::move(bytes));
    }
    SharedBytes bytes = std::move(*data.as_packed());
    if (e2e_seal_config_for_type(ty).has_value()) {
        SEDS_TRY_ASSIGN(SharedBytes sealed,
                        prepare_packed_for_remote(std::move(bytes), std::optional<std::optional<wire_format::ReliableHeader>>(
                                                                        wire_format::ReliableHeader{flags, seq, 0})));
        return Out(std::move(sealed));
    }
    SEDS_TRY_ASSIGN(auto rewritten,
                    wire_format::rewrite_reliable_header_owned(std::span<const uint8_t>(bytes), flags, seq, 0));
    if (!rewritten) return Out();
    return Out(shared_bytes::convert<SharedBytes>(std::move(*rewritten)));
}

// Finalize only the exact retained immutable owner. Callback reentrance,
// ACK retirement or side removal can never create/reinsert a history row.
Result<void> Router::complete_hop_offer(RouterSideId side, DataType ty, uint32_t seq, const SharedBytes& bytes,
                                        const Result<void>& result, bool replay) const {
    const bool ordered = reliable_mode(ty) == ReliableMode::Ordered;
    std::optional<uint64_t> completed_at;
    if (result.is_ok()) completed_at = clock->now_ms();
    auto state_guard = state.lock();
    RouterInner& st = *state_guard;
    // The retry timer and the round-trip sample start when the frame is
    // expected to leave the wire, not when the driver queued it: behind
    // a modelled backlog on a slow link, a handoff-based timer re-sends
    // frames still waiting to go out (a retransmit storm) and counts the
    // queueing as latency.
#if SEDSNET_FEATURE_PATH_ESTIMATION
    if (completed_at) {
        if (auto it = st.adaptive_route_stats.find(side); it != st.adaptive_route_stats.end()) {
            completed_at = it->second.departure_ms(static_cast<uint64_t>(bytes.len()), *completed_at);
        }
    }
#endif
    auto stream_it = st.reliable_tx.find(reliable_key(side, ty));
    if (stream_it == st.reliable_tx.end()) return Ok();
    ReliableTxState& stream = stream_it->second;
    if (ordered && stream.next_seq == 0) return Err(TelemetryError::HandlerError("ordered hop stream failed"));
    auto sent_it = stream.sent.find(seq);
    if (sent_it == stream.sent.end()) return Ok();
    ReliableSent& sent = sent_it->second;
    if (!shared_bytes::same_owner(sent.bytes, bytes)) return Ok();
    if (result.is_ok()) {
        if (sent.first_offer == FirstHopOffer::AckedActive) {
            stream.sent.erase(sent_it);
            retain_not_seq(stream.sent_order, seq);
            return Ok();
        }
        if (replay && !first_hop_offer_pending(sent.first_offer)) {
            sent.retries = sent.retries == UINT32_MAX ? UINT32_MAX : sent.retries + 1;
        }
        sent.first_offer = FirstHopOffer::Complete;
        sent.offer_stamp = *completed_at;
        sent.queued = false;
    } else if (is_transient_tx_error(result.error())) {
        if (first_hop_offer_pending(sent.first_offer)) sent.first_offer = FirstHopOffer::Pending;
        sent.queued = false;
    } else if (ordered) {
        stream.next_seq = 0;
        stream.resync.reset();
        stream.sent.clear();
        stream.sent_order.clear();
    } else {
        stream.sent.erase(sent_it);
        retain_not_seq(stream.sent_order, seq);
    }
    return Ok();
}

Result<void> Router::send_reliable_to_admitted_side_impl(const SideTxAdmission& admission, RouterItem data,
                                                         bool relayed, bool& admitted, EgressService service) const {
    const RouterSideId side = admission.side;
    // Reliability needs only the type and frozen-owner presence; endpoint
    // normalization and an owned wire-owner array are unnecessary here.
    DataType ty;
    bool addressed = false;
    if (const Packet* pkt = data.as_packet()) {
        ty = pkt->data_type();
        addressed = !pkt->wire_target_senders().empty();
    } else {
        SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
        ty = env.ty;
        addressed = env.target_sender_count() != 0;
    }
    const bool end_to_end_ordered = addressed && reliable_mode(ty) == ReliableMode::Ordered;
    const bool announcer_bootstrap =
        discovery::is_announcer_bootstrap_type(ty) || discovery::is_periodic_discovery_request_type(ty);
    const RouterTxHandlerFn handler = admission.handler;
    RouterSideOptions opts = admission.opts;
    const bool hop_reliable_enabled = opts.reliable_enabled && !announcer_bootstrap && !end_to_end_ordered &&
                                      cfg.reliable_enabled() && [&] {
                                          auto st = state.lock();
                                          return !side_has_multiple_announcers_locked(*st, side, clock->now_ms());
                                      }();

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    managed_order_side_gate_causal::observe(*this, "hop_decision");
#endif

    if (!packed_handler(handler)) {
        return call_side_tx_handler_admitted_with_service(admission, handler, data, relayed, admitted, service);
    }

    if (!hop_reliable_enabled) {
        RouterSideOptions adjusted_opts = std::move(opts);
        adjusted_opts.reliable_enabled = false;
        // End-to-end ACKs are ordinary routed control packets and must cross best-effort
        // segments. `reliable_enabled` controls only this side's hop sequencing/replay; using
        // it to discard an ACK prevents a reliable origin from ever confirming destinations
        // behind Pico-Fi, UDP, radio, or another transport with its own reliability layer.
        const bool preserve_end_to_end_ack = true;
        SEDS_TRY_ASSIGN(auto adjusted,
                        adjust_reliable_for_side(std::move(adjusted_opts), std::move(data), preserve_end_to_end_ack));
        if (adjusted) {
            return call_side_tx_handler_admitted_with_service(admission, handler, *adjusted, relayed, admitted, service);
        }
        return Ok();
    }

    if (const SharedBytes* bytes = data.as_packed()) {
        SEDS_TRY(wire_format::peek_routing_frame_info_unchecked(std::span<const uint8_t>(*bytes)));
    }
    SEDS_TRY_ASSIGN(const uint8_t priority, item_service_priority(data));

    if (!is_reliable_type(ty)) {
        SEDS_TRY_ASSIGN(auto adjusted, adjust_reliable_for_side(opts, std::move(data), true));
        if (adjusted) {
            SEDS_TRY(call_side_tx_handler_admitted_with_service(admission, handler, *adjusted, relayed, admitted, service));
        }
        return Ok();
    }

    if (SharedBytes* bytes = data.as_packed()) {
        size_t budget = 0;
        {
            auto st = state.lock();
            budget = st->memory.max_queue_budget;
        }
        SEDS_TRY_ASSIGN(auto normalized,
                        wire_format::payload_encoding_for_retention(std::span<const uint8_t>(*bytes), budget));
        if (normalized) *bytes = shared_bytes::convert<SharedBytes>(std::move(*normalized));
    }
    const uint64_t origin_key = get_hash(data);
    const uint8_t flags = reliable_mode(ty) == ReliableMode::Unordered ? wire_format::RELIABLE_FLAG_UNORDERED : 0;
    const auto key = reliable_key(side, ty);
    // The key is only a bounded filter. Compare the entire canonical wire
    // (including frozen recipients/payload/source/type/UTC) outside Core.
    std::optional<uint32_t> cursor;
    for (;;) {
        std::optional<std::pair<uint32_t, SharedBytes>> pending;
        {
            auto st = state.lock();
            if (auto it = st->reliable_tx.find(key); it != st->reliable_tx.end()) {
                for (const auto& [seq, sent] : it->second.sent) {
                    if ((!cursor || seq > *cursor) && first_hop_offer_pending(sent.first_offer) &&
                        sent.offer_stamp == origin_key) {
                        pending.emplace(seq, sent.bytes);
                        break;
                    }
                }
            }
        }
        if (!pending) break;
        const uint32_t seq = pending->first;
        const SharedBytes owner = std::move(pending->second);
        cursor = seq;
        SEDS_TRY_ASSIGN(auto candidate, encode_hop_owner(data, ty, flags, seq));
        if (candidate) {
            SEDS_TRY_ASSIGN(const bool equal, shared_bytes::equal_bytes(owner, *candidate));
            if (equal) {
                auto st = state.lock();
                bool retained = false;
                if (auto it = st->reliable_tx.find(key); it != st->reliable_tx.end()) {
                    if (auto sent = it->second.sent.find(seq); sent != it->second.sent.end()) {
                        retained = first_hop_offer_pending(sent->second.first_offer) &&
                                   sent->second.offer_stamp == origin_key &&
                                   shared_bytes::same_owner(sent->second.bytes, owner);
                    }
                }
                // Already retained, not a new callback/wire admission.
                if (retained) return Ok();
            }
        }
    }
    uint32_t seq = 0;
    size_t rows = 0;
    {
        auto st = state.lock();
        if (auto it = st->reliable_tx.find(key); it != st->reliable_tx.end()) {
            const ReliableTxState& stream = it->second;
            if (stream.next_seq == 0) return Err(TelemetryError::HandlerError("ordered hop stream failed"));
            // A resynchronising stream takes nothing new until it
            // knows where the receiver stands; the frame waits.
            if (stream.resync) return Err(TelemetryError::Io("reliable window full"));
            if (stream.sent.size() >= config::runtime_reliable_max_pending()) {
                return Err(TelemetryError::Io("reliable window full"));
            }
            seq = stream.next_seq;
            rows = stream.sent.size();
        } else {
            seq = 1;
            rows = 0;
        }
    }
    SEDS_TRY_ASSIGN(auto encoded, encode_hop_owner(data, ty, flags, seq));
    if (!encoded) {
        return call_side_tx_handler_admitted_with_service(admission, handler, data, relayed, admitted, service);
    }
    SharedBytes bytes = std::move(*encoded);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    (void)bytes.park_for_queue();
#endif
    // Encode any transport envelope before committing a sequence. Failure
    // at this stage owns no work and cannot leave a numeric hole.
    SEDS_TRY_ASSIGN(side_transport::SideTransportFrames frames, encode_side_transport_frames(side, opts, bytes));
    const size_t node = sat_add(sat_mul(rust_size::U32_RELIABLE_SENT, 11), 24 * sizeof(size_t));
    const size_t levels =
        static_cast<size_t>(sizeof(size_t) * CHAR_BIT - static_cast<size_t>(std::countl_zero(sat_add(rows, 1)))) + 2;
    SEDS_TRY(memory_admission::check(sat_add(sat_mul(node, levels), bytes.len()), node));
    {
        auto st = state.lock();
        SEDS_TRY_ASSIGN(const RouterSide* current, side_ref(*st, side));
        if (!same_hop_side_owner(current->tx_handler, handler)) return Err(TelemetryError::Io("side tx owner changed"));
        const size_t cost = sat_add(bytes.len(), rust_size::RELIABLE_SENT + 3 * sizeof(size_t));
        if (sat_add(st->shared_queue_bytes_used(), cost) > st->memory.max_queue_budget) {
            return Err(TelemetryError::Io("memory pressure"));
        }
        ReliableTxState& stream = reliable_tx_state_mut(*st, side, ty);
        if (stream.resync) return Err(TelemetryError::Io("reliable window full"));
        if (stream.next_seq != seq || stream.sent.count(seq) != 0) {
            return Err(TelemetryError::Io("reliable owner changed"));
        }
        if (stream.sent.size() >= config::runtime_reliable_max_pending()) return Err(TelemetryError::Io("reliable window full"));
        stream.sent.insert_or_assign(seq, ReliableSent{bytes, origin_key, FirstHopOffer::Active, 0, true, false});
        stream.sent_order.push_back(seq);
        const uint32_t next = seq + 1;
        stream.next_seq = next == 0 ? 1 : next;
    }
    const uint64_t started_ms = clock->now_ms();
    PackedFrameOutcome outcome =
        offer_packed_side_frames(admission, handler, std::move(frames), PackedFrameOffer{ty, priority, service}, admitted);
    Result<void> completion = complete_hop_offer(side, ty, seq, bytes, outcome.result, false);
    if (outcome.result.is_ok()) {
        note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
        return completion;
    }
    // Success here means the SDK retained the exact owner. The caller
    // must not requeue/re-encode it under another hop sequence.
    if (is_transient_tx_error(outcome.result.error())) return completion;
    return std::move(outcome.result);
}

bool Router::same_hop_side_owner(const RouterTxHandlerFn& left, const RouterTxHandlerFn& right) {
    if (const auto* a = left.as_packed()) {
        const auto* b = right.as_packed();
        return b != nullptr && a->ptr_eq(*b);
    }
    if (const auto* a = left.as_packed_with_priority()) {
        const auto* b = right.as_packed_with_priority();
        return b != nullptr && a->ptr_eq(*b);
    }
    if (const auto* a = left.as_packet()) {
        const auto* b = right.as_packet();
        return b != nullptr && a->ptr_eq(*b);
    }
    return false;
}

template <class T>
Result<T> Router::run_side_chunk_transfer(RouterSideId side, uint64_t key, bool history_dependent,
                                          EgressService service, DynFnMut<Result<T>(size_t&)> send) const {
    size_t next = 0;
    {
        auto guard = state.lock();
        RouterInner& st = *guard;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        const bool defer_capacity = st.latest_side() == std::optional<RouterSideId>(side);
        const bool latest_owner = defer_capacity && service.token != 0 && service.side != 0 &&
                                  side == static_cast<size_t>(service.side - 1) &&
                                  service.token == st.latest_service_seq && service.kind == 2 &&
                                  st.latest_turn_phase == 4;
#endif
        auto it = st.side_transport.find(side);
        if (it == st.side_transport.end()) return Err(TelemetryError::BadArg());
        SideTransportState& transport = *it->second;
        if (!transport.tx_chunk_progress) {
            SEDS_TRY(memory_admission::check(512, rust_size::SIDE_TX_PROGRESS));
            transport.tx_chunk_progress = Box<side_transport::SideTxProgress>::make(side_transport::SideTxProgress());
        }
        side_transport::SideTxProgress& progress = *transport.tx_chunk_progress;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        if (defer_capacity && !progress.has_available_slot(clock->now_ms()) &&
            !progress.has_live_key(key, clock->now_ms())) {
            // This is a known bounded admission refusal before any bytes
            // are sent, not a reinterpretation of an arbitrary IO error.
            return Err(TelemetryError::Io("side tx busy"));
        }
        SEDS_TRY_ASSIGN(next, progress.begin_classified(key, clock->now_ms(), history_dependent, latest_owner));
#else
        (void)service;
        SEDS_TRY_ASSIGN(next, progress.begin(key, clock->now_ms(), history_dependent));
#endif
    }
    Result<T> result = send(next);
    {
        auto st = state.lock();
        if (auto it = st->side_transport.find(side); it != st->side_transport.end() && it->second->tx_chunk_progress) {
            it->second->tx_chunk_progress->finish(key, next, clock->now_ms(), result);
        }
    }
    return result;
}

template Result<void> Router::run_side_chunk_transfer<void>(RouterSideId, uint64_t, bool, EgressService,
                                                            DynFnMut<Result<void>(size_t&)>) const;
template Result<std::tuple<size_t, size_t, size_t>> Router::run_side_chunk_transfer<std::tuple<size_t, size_t, size_t>>(
    RouterSideId, uint64_t, bool, EgressService, DynFnMut<Result<std::tuple<size_t, size_t, size_t>>(size_t&)>) const;

// Offer exactly the already-encoded frames under the caller's existing
// side gate. Retry limits, per-frame callbacks and refusal statistics stay
// in their original order; caller clocks and retained owners stay outside.
PackedFrameOutcome Router::offer_packed_side_frames(const SideTxAdmission& admission, const RouterTxHandlerFn& handler,
                                                    side_transport::SideTransportFrames frames, PackedFrameOffer offer,
                                                    bool& admitted) const {
    const RouterSideId side = admission.side;
    const DataType ty = offer.ty;
    const uint8_t priority = offer.priority;
    const EgressService service = offer.service;
    size_t attempts_total = 0;
    size_t sent_bytes = 0;
    Result<void> result = send_side_frames_resumable_with_service(
        side, std::move(frames), service, [&](std::span<const uint8_t> frame) -> Result<void> {
            auto attempt = retry_with_attempts(config::runtime_max_handler_retries(), [&]() -> Result<void> {
                return packed_handler_call(side, handler, frame, priority, service);
            });
            if (attempt.is_ok()) {
                admitted = true;
                attempts_total = sat_add(attempts_total, attempt.value());
                sent_bytes = sat_add(sent_bytes, frame.size());
                return Ok();
            }
            auto [error, attempts] = std::move(attempt).error();
            note_side_tx_failure(side, ty, sat_add(attempts_total, attempts));
            return Err(std::move(error));
        });
    return PackedFrameOutcome{std::move(result), attempts_total, sent_bytes};
}

}  // namespace sedsnet::router
