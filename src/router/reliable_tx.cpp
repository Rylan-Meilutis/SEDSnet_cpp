// Port of src/router/reliable_tx.rs: hop-by-hop reliable ACK/retransmit and
// reliable sends to sides.
#include <algorithm>

#include "router.hpp"

namespace sedsnet::router {

std::pair<RouterSideId, uint32_t> Router::reliable_key(RouterSideId side, DataType ty) { return {side, ty.as_u32()}; }

ReliableTxState& Router::reliable_tx_state_mut(RouterInner& st, RouterSideId side, DataType ty) const {
    auto key = reliable_key(side, ty);
    auto it = st.reliable_tx.find(key);
    if (it == st.reliable_tx.end()) {
        ReliableTxState fresh;
        fresh.next_seq = 1;
        it = st.reliable_tx.emplace(key, std::move(fresh)).first;
    }
    return it->second;
}

ReliableRxState& Router::reliable_rx_state_mut(RouterInner& st, RouterSideId side, DataType ty) const {
    auto key = reliable_key(side, ty);
    auto it = st.reliable_rx.find(key);
    if (it == st.reliable_rx.end()) {
        ReliableRxState fresh;
        fresh.expected_seq = 1;
        fresh.control_mode = ControlRxMode::HopWindow;
        fresh.control_token = 0;
        it = st.reliable_rx.emplace(key, std::move(fresh)).first;
    }
    return it->second;
}

Result<Packet> Router::reliable_control_packet(DataType control_ty, DataType ty, uint32_t seq) const {
    uint8_t bytes[8];
    uint32_t t = ty.as_u32();
    for (int i = 0; i < 4; ++i) bytes[i] = static_cast<uint8_t>(t >> (8 * i));
    for (int i = 0; i < 4; ++i) bytes[4 + i] = static_cast<uint8_t>(seq >> (8 * i));
    return Packet::new_local(control_ty, message_meta(control_ty).endpoints_owned(), sender_arc(), packet_timestamp_ms(),
                             config::StandardSmallPayload::make(std::span<const uint8_t>(bytes, 8)));
}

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

Result<void> queue_reliable_control(const Router& self, DataType control_ty, RouterSideId side, DataType ty,
                                    uint32_t seq, bool called_from_queue) {
    SEDS_TRY_ASSIGN(Packet pkt, self.reliable_control_packet(control_ty, ty, seq));
    return self.emit_internal_tx_with_priority(
        RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(std::move(pkt))}, true,
        message_priority(control_ty), called_from_queue);
}

}  // namespace

Result<void> Router::queue_reliable_ack(RouterSideId side, DataType ty, uint32_t seq, bool called_from_queue) const {
    return queue_reliable_control(*this, DataType::RELIABLE_ACK, side, ty, seq, called_from_queue);
}

Result<void> Router::queue_reliable_packet_request(RouterSideId side, DataType ty, uint32_t seq,
                                                   bool called_from_queue) const {
    return queue_reliable_control(*this, DataType::RELIABLE_PACKET_REQUEST, side, ty, seq, called_from_queue);
}

Result<void> Router::queue_reliable_partial_ack(RouterSideId side, DataType ty, uint32_t seq,
                                                bool called_from_queue) const {
    return queue_reliable_control(*this, DataType::RELIABLE_PARTIAL_ACK, side, ty, seq, called_from_queue);
}

void Router::handle_reliable_ack(RouterSideId side, DataType ty, uint32_t ack) const {
    bool unordered = reliable_mode(ty) == ReliableMode::Unordered;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    uint64_t now_ms = clock->now_ms();
#endif
    auto st = state.lock();
    auto stream_it = st->reliable_tx.find(reliable_key(side, ty));
    if (stream_it == st->reliable_tx.end()) return;
    ReliableTxState& stream = stream_it->second;
    // Round trip of a frame acknowledged on its first complete offer (Karn: a
    // retransmitted frame's ACK is ambiguous).
    std::optional<uint64_t> sent_at;
    if (unordered) {
        auto sent_it = stream.sent.find(ack);
        if (sent_it == stream.sent.end()) return;
        ReliableSent& sent = sent_it->second;
        if (first_hop_offer_pending(sent.first_offer)) {
            if (first_hop_offer_active(sent.first_offer)) sent.first_offer = FirstHopOffer::AckedActive;
        } else {
            if (sent.retries == 0) sent_at = sent.offer_stamp;
            stream.sent.erase(sent_it);
            deque_retain(stream.sent_order, [&](const uint32_t& seq) { return seq != ack; });
        }
    } else {
        if (stream.resync) {
            HopResync& resync = *stream.resync;
            // The receiver's cumulative ACK: where the stream resumes once late
            // ACKs from before the outage have drained.
            if (ack >= resync.probe) {
                resync.ack = resync.ack ? std::max(*resync.ack, ack) : ack;
                resync.ack_at_ms = clock->now_ms();
            }
            return;
        }
        while (const uint32_t* front = stream.sent_order.front()) {
            uint32_t seq = *front;
            if (seq > ack) break;
            auto sent_it = stream.sent.find(seq);
            if (sent_it != stream.sent.end()) {
                ReliableSent& sent = sent_it->second;
                if (first_hop_offer_pending(sent.first_offer)) {
                    if (first_hop_offer_active(sent.first_offer)) sent.first_offer = FirstHopOffer::AckedActive;
                    break;
                }
                if (seq == ack && sent.retries == 0) sent_at = sent.offer_stamp;
            }
            (void)stream.sent_order.pop_front();
            stream.sent.erase(seq);
        }
    }
#if SEDSNET_FEATURE_PATH_ESTIMATION
    if (sent_at) {
        auto stats = st->adaptive_route_stats.find(side);
        if (stats != st->adaptive_route_stats.end()) {
            stats->second.note_round_trip(sat_mul_u64(sat_sub_u64(now_ms, *sent_at), 1'000), now_ms);
        }
    }
#else
    (void)sent_at;
#endif
}

void Router::handle_reliable_partial_ack(RouterSideId side, DataType ty, uint32_t seq) const {
    auto st = state.lock();
    auto stream = st->reliable_tx.find(reliable_key(side, ty));
    if (stream == st->reliable_tx.end()) return;
    auto sent = stream->second.sent.find(seq);
    if (sent != stream->second.sent.end() && !first_hop_offer_pending(sent->second.first_offer)) {
        sent->second.partial_acked = true;
    }
}

Result<void> Router::queue_reliable_retransmit(RouterSideId side, DataType ty, uint32_t seq,
                                               bool called_from_queue) const {
    std::optional<SharedBytes> queued;
    {
        auto st = state.lock();
        ReliableTxState& tx_state = reliable_tx_state_mut(st.get(), side, ty);
        if (tx_state.next_seq == 0) return Err(TelemetryError::HandlerError("ordered hop stream failed"));
        auto sent = tx_state.sent.find(seq);
        if (sent != tx_state.sent.end() && !sent->second.queued) {
            sent->second.partial_acked = false;
            queued = sent->second.bytes;
        }
    }
    if (queued) {
        if (called_from_queue) {
            SEDS_TRY(tx_queue_item_with_priority(RouterTxItem::ReliableReplay{side, ty, seq, std::move(*queued)}, true,
                                                 router_item_priority_bumped(ty)));
        } else {
            SEDS_TRY(tx_item_impl(RouterTxItem::ReliableReplay{side, ty, seq, std::move(*queued)}, true, false));
        }
    }
    return Ok();
}

Result<void> Router::send_reliable_raw_to_admitted_side(const SideTxAdmission& admission, SharedBytes bytes,
                                                        bool relayed, bool& admitted) const {
    RouterSideId side = admission.side;
    // Hop-reliable replays are not FEC-protected (see fec_side.rs).
    auto fec_replay = fec_replay_guard(side);
    (void)fec_replay;
    RouterTxHandlerFn handler;
    RouterSideOptions opts;
    {
        auto st = state.lock();
        SEDS_TRY_ASSIGN(const RouterSide* side_ref_ptr, side_ref(st.get(), side));
        if (!side_ref_ptr->opts.egress_enabled) return Ok();
        handler = side_ref_ptr->tx_handler;
        opts = side_ref_ptr->opts;
    }
    uint64_t started_ms = clock->now_ms();
    SEDS_TRY_ASSIGN(auto type_priority, item_type_priority(RouterItem::from_packed(bytes)));
    DataType ty = type_priority.first;
    uint8_t priority = std::max(type_priority.second, effective_transport_priority(ty));
    if (handler.as_packed() != nullptr || handler.as_packed_with_priority() != nullptr) {
        SEDS_TRY_ASSIGN(side_transport::SideTransportFrames frames,
                        encode_side_transport_frames(side, std::move(opts), bytes));
        PackedFrameOffer offer;
        offer.ty = ty;
        offer.priority = priority;
        offer.service = EgressService{};
        PackedFrameOutcome outcome = offer_packed_side_frames(admission, handler, std::move(frames), offer, admitted);
        SEDS_TRY(outcome.result);
        note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
        return Ok();
    }
    const PacketHandlerFn& f = *handler.as_packet();
    SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(bytes.span()));
    auto result = retry_with_attempts(config::runtime_max_handler_retries(), [&]() -> Result<void> { return f(pkt); });
    if (result.is_ok()) {
        admitted = true;
        note_side_tx_complete(side, ty, bytes.len(), relayed, result.value(), started_ms);
        return Ok();
    }
    auto [err, attempts] = std::move(result).error();
    note_side_tx_failure(side, ty, attempts);
    return Err(std::move(err));
}

#if SEDSNET_TEST_HOOKS
std::pair<Result<void>, std::optional<payload_codec::QueueReservation<RouterInner>>>
Router::send_queued_to_side(RouterSideId side, RouterItem& data, bool relayed) const {
    bool admitted = false;
    return send_queued_to_side_with_progress(side, data, relayed, admitted);
}

Result<void> Router::send_reliable_to_side(RouterSideId side, RouterItem data, bool relayed) const {
    bool admitted = false;
    return send_reliable_to_side_with_progress(side, std::move(data), relayed, admitted);
}

Result<void> Router::send_reliable_to_side_with_progress(RouterSideId side, RouterItem data, bool relayed,
                                                         bool& admitted) const {
    return send_reliable_to_side_with_service(side, std::move(data), relayed, admitted, EgressService{});
}

Result<void> Router::send_reliable_to_side_with_service(RouterSideId side, RouterItem data, bool relayed,
                                                        bool& admitted, EgressService service) const {
    auto admission = admit_side_tx(side);
    if (admission.is_err()) return Err(std::move(admission).error());
    return send_reliable_to_admitted_side_with_service(admission.value(), std::move(data), relayed, admitted, service);
}
#endif

std::pair<Result<void>, std::optional<payload_codec::QueueReservation<RouterInner>>>
Router::send_queued_to_side_with_progress(RouterSideId side, RouterItem& data, bool relayed, bool& admitted) const {
    return send_queued_to_side_with_service(side, data, relayed, admitted, EgressService{});
}

std::pair<Result<void>, std::optional<payload_codec::QueueReservation<RouterInner>>>
Router::send_queued_to_side_with_service(RouterSideId side, RouterItem& data, bool relayed, bool& admitted,
                                         EgressService service) const {
    using Out = std::pair<Result<void>, std::optional<payload_codec::QueueReservation<RouterInner>>>;
    auto admission = admit_side_tx(side);
    if (admission.is_err()) return Out(Err(std::move(admission).error()), std::nullopt);
    auto reservation = prepare_queued_payload(side, data);
    if (reservation.is_err()) return Out(Err(std::move(reservation).error()), std::nullopt);
    Result<void> result = send_reliable_to_admitted_side_with_service(admission.value(), data, relayed, admitted, service);
    return Out(std::move(result), std::move(reservation).value());
}

Result<void> Router::send_reliable_to_admitted_side_with_service(const SideTxAdmission& admission, RouterItem data,
                                                                 bool relayed, bool& admitted,
                                                                 EgressService service) const {
    RouterSideId side = admission.side;
    std::optional<uint64_t> schema_id;
    {
        auto ty = item_data_type(data);
        if (ty.is_ok() && ty.value() == DataType::DISCOVERY_SCHEMA) schema_id = get_hash(data);
    }
    if (schema_id) {
        auto st = state.lock();
        auto throttle_it = st->discovery_side_throttle.find(side);
        if (throttle_it != st->discovery_side_throttle.end()) {
            DiscoverySideThrottleState& throttle = throttle_it->second;
            if (throttle.schema_response_active() && throttle.schema_response_phase == SchemaResponsePhase::Owned &&
                throttle.schema_response_packet_id == *schema_id && !throttle.schema_response_started()) {
                throttle.set_schema_response_started(true);
                throttle.next_schema_response_ms = sat_add_u64(clock->now_ms(), discovery::DISCOVERY_FAST_INTERVAL_MS);
                // Another peer can restart after this generation was queued and
                // after an application packet consumed its initial full header.
                // Cover those coalesced requests at actual dispatch, once only;
                // partial retries retain their existing templates.
                auto transport = st->side_transport.find(side);
                if (transport != st->side_transport.end()) transport->second->refresh_transmit_header_templates();
            }
        }
    }
    Result<void> result = send_reliable_to_admitted_side_impl(admission, std::move(data), relayed, admitted, service);
    if (schema_id) {
        auto st = state.lock();
        auto throttle_it = st->discovery_side_throttle.find(side);
        if (throttle_it != st->discovery_side_throttle.end()) {
            DiscoverySideThrottleState& throttle = throttle_it->second;
            if (throttle.schema_response_active() && throttle.schema_response_phase == SchemaResponsePhase::Owned &&
                throttle.schema_response_packet_id == *schema_id) {
                // Transient partial IO retains this exact owner in the outer
                // queue path. It is not a new request for another catalog.
                if (!(result.is_err() && is_transient_tx_error(result.error()))) {
                    throttle.set_schema_response_active(false);
                    throttle.schema_response_phase = SchemaResponsePhase::Idle;
                    throttle.set_schema_response_pending(throttle.schema_response_pending() || result.is_err());
                }
            }
        }
    }
    return result;
}

}  // namespace sedsnet::router
