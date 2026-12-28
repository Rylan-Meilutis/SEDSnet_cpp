// Port of src/router/side_tx.rs: side TX handler calls, reliable adjustment
// and exhausted-reliable tracking.
#include "router.hpp"

#include "message_meta.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

namespace {

/// `side_runtime_stats.entry(side).or_default()`.
SideRuntimeStatsInner& side_stats_entry(RouterInner& st, RouterSideId side) {
    auto& slot = st.side_runtime_stats[side];
    if (!slot) slot = std::make_unique<SideRuntimeStatsInner>();
    return *slot;
}

bool packed_handler(const RouterTxHandlerFn& handler) {
    return handler.as_packed() != nullptr || handler.as_packed_with_priority() != nullptr;
}

#if SEDSNET_FEATURE_TIMESYNC
/// `Disarm<'a>(&'a Router, bool)`: disarms the time sync transmit mark when
/// the handoff ends, on every return path.
struct Disarm {
    const Router* router;
    bool armed;
    Disarm(const Router* r, bool a) : router(r), armed(a) {}
    Disarm(const Disarm&) = delete;
    Disarm& operator=(const Disarm&) = delete;
    ~Disarm() {
        if (armed) router->timesync_disarm();
    }
};
#endif

}  // namespace

uint8_t Router::effective_transport_priority(DataType ty) const {
    if (is_managed_variable_type(ty)) return transport_priority(DataType::MANAGED_VARIABLE_VALUE);
    return transport_priority(ty);
}

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
Result<void> Router::call_side_tx_handler(RouterSideId side, const RouterTxHandlerFn& handler, const RouterItem& data,
                                          bool relayed) const {
    bool admitted = false;
    return call_side_tx_handler_with_progress(side, handler, data, relayed, admitted);
}

Result<void> Router::call_side_tx_handler_with_progress(RouterSideId side, const RouterTxHandlerFn& handler,
                                                        const RouterItem& data, bool relayed, bool& admitted) const {
    return call_side_tx_handler_with_service(side, handler, data, relayed, admitted, EgressService{});
}

Result<void> Router::call_side_tx_handler_with_service(RouterSideId side, const RouterTxHandlerFn& handler,
                                                       const RouterItem& data, bool relayed, bool& admitted,
                                                       EgressService service) const {
    SEDS_TRY_ASSIGN(SideTxAdmission admission, admit_side_tx(side));
    return call_side_tx_handler_admitted_with_service(admission, handler, data, relayed, admitted, service);
}
#endif

// This branch streams canonical plaintext parts directly; no payload/header
// dictionary, encryption origin, or side template is advanced by an offer.
bool Router::canonical_catalog_stream(const Packet& packet, size_t max_frame_bytes) {
    return packet.data_type() == DataType::DISCOVERY_SCHEMA && max_frame_bytes != 0 &&
           packet.data_size() > max_frame_bytes;
}

Result<void> Router::call_side_tx_handler_admitted_with_service(const SideTxAdmission& admission,
                                                                const RouterTxHandlerFn& handler, const RouterItem& data,
                                                                bool relayed, bool& admitted,
                                                                EgressService service) const {
    const RouterSideId side = admission.side;
    RouterSideOptions opts = admission.opts;
    const uint64_t started_ms = clock->now_ms();
    // Type and priority share one CRC-validated envelope in this call.
    SEDS_TRY_ASSIGN(const auto type_priority, item_service_type_priority(data));
    const DataType ty = type_priority.first;
    const uint8_t priority = type_priority.second;
    // Only time sync frames are throttled per side; others skip the lock.
#if SEDSNET_FEATURE_TIMESYNC
    if (is_timesync_type(ty)) {
        bool allowed = false;
        {
            auto st = state.lock();
            allowed = timesync_allowed_for_side_locked(*st, side, ty, clock->now_ms());
        }
        if (!allowed) return Ok();
    }
    const bool timesync_frame = ty == DataType::TIME_SYNC_REQUEST || ty == DataType::TIME_SYNC_RESPONSE;
    if (timesync_frame) timesync_note_handoff(side, data);
    Disarm _disarm(this, timesync_frame);
#endif
    const bool packed = packed_handler(handler);
    Expected<size_t, std::pair<TelemetryError, size_t>> result = Expected<size_t, std::pair<TelemetryError, size_t>>::ok(0);
    if (packed && data.is_packed()) {
        SEDS_TRY_ASSIGN(SharedBytes send_bytes, prepare_packed_for_remote(*data.as_packed(), std::nullopt));
#if SEDSNET_FEATURE_BATCH_DELTA
        if (batch_wanted(admission, ty, priority, service)) {
            const PackedFrameOffer offer{ty, priority, service};
            PackedFrameOutcome outcome = batch_or_offer(admission, handler, std::move(send_bytes), offer, admitted);
            SEDS_TRY(outcome.result);
            note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
            return Ok();
        }
        SEDS_TRY(batch_before_direct(admission, handler, ty));
#endif
        SEDS_TRY_ASSIGN(side_transport::SideTransportFrames frames,
                        encode_side_transport_frames(side, std::move(opts), std::move(send_bytes)));
        PackedFrameOutcome outcome =
            offer_packed_side_frames(admission, handler, std::move(frames), PackedFrameOffer{ty, priority, service}, admitted);
        SEDS_TRY(outcome.result);
        note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
        return Ok();
    } else if (const PacketHandlerFn* f = handler.as_packet(); f != nullptr && data.is_packet()) {
        const Packet& pkt = *data.as_packet();
        result = retry_with_attempts(config::runtime_max_handler_retries(), [&]() -> Result<void> { return (*f)(pkt); });
    } else if (packed && data.is_packet()) {
        const Packet& pkt = *data.as_packet();
        // Internal schemas are plaintext and use self-describing frames.
        // This path is reached after hop-reliable handling; no replay
        // buffer is needed here. Stream fragments from the payload.
        if (canonical_catalog_stream(pkt, opts.max_frame_bytes)) {
            size_t attempts_total = 0;
            size_t sent_bytes = 0;
            const uint64_t key = side_transport::canonical_packet_progress_key(pkt.packet_id(), opts.max_frame_bytes);
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
            bool bounded_turn = false;
            {
                auto st = state.lock();
                bounded_turn = service.kind == 1 && service.side != 0 &&
                               static_cast<size_t>(service.side - 1) == side &&
                               service.token == st->latest_service_seq &&
                               st->latest_side() == std::optional<RouterSideId>(side);
            }
#else
            const bool bounded_turn = false;
#endif
            size_t admitted_chunks = 0;
            bool yielded = false;
            const size_t max_frame_bytes = opts.max_frame_bytes;
            auto chunked = run_side_chunk_transfer<std::tuple<size_t, size_t, size_t>>(
                side, key, false, service, [&](size_t& next) -> Result<std::tuple<size_t, size_t, size_t>> {
                    const SharedStr sender = sender_arc();
                    const std::string_view text = sender.view();
                    return side_transport::send_packet_chunks(
                        pkt, max_frame_bytes,
                        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()), next,
                        [&](std::span<const uint8_t> frame) -> Result<void> {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
                            bool fresh_waiting = false;
                            if (bounded_turn && admitted_chunks != 0) {
                                auto st = state.lock();
                                if (st->latest_side() == std::optional<RouterSideId>(side)) {
                                    for (const TxQueued& queued : st->transmit_queue.iter()) {
                                        const auto* to_side = queued.item.as_to_side();
                                        if ((queued.disposable & (TX_LATEST_PENDING | TX_LATEST_TURN)) != 0 &&
                                            to_side != nullptr && to_side->dst == side) {
                                            fresh_waiting = true;
                                            break;
                                        }
                                    }
                                }
                            }
#else
                            const bool fresh_waiting = bounded_turn && admitted_chunks != 0;
#endif
                            if (fresh_waiting) {
                                yielded = true;
                                return Err(TelemetryError::Io("side tx busy"));
                            }
                            auto attempt = retry_with_attempts(config::runtime_max_handler_retries(), [&]() -> Result<void> {
                                return packed_handler_call(side, handler, frame, priority, service);
                            });
                            if (attempt.is_ok()) {
                                admitted = true;
                                attempts_total += attempt.value();
                                sent_bytes += frame.size();
                                admitted_chunks += 1;
                                return Ok();
                            }
                            auto [err, attempts] = std::move(attempt).error();
                            attempts_total += attempts;
                            return Err(std::move(err));
                        });
                });
            if (chunked.is_err()) {
                if (!yielded) note_side_tx_failure(side, ty, attempts_total);
                return Err(std::move(chunked).error());
            }
            const auto [raw_len, wire_len, chunks] = chunked.value();
            {
                auto st = state.lock();
                SideRuntimeStatsInner& stats = side_stats_entry(*st, side);
                stats.note_side_transport_full(raw_len, wire_len);
                if (chunks > 1) stats.note_side_transport_chunks(chunks);
            }
            note_side_tx_complete(side, ty, sent_bytes, relayed, attempts_total, started_ms);
            return Ok();
        }
        SEDS_TRY_ASSIGN(SharedBytes owned, pack_packet_for_router(pkt, std::nullopt));
#if SEDSNET_FEATURE_BATCH_DELTA
        if (batch_wanted(admission, ty, priority, service)) {
            const PackedFrameOffer offer{ty, priority, service};
            PackedFrameOutcome outcome = batch_or_offer(admission, handler, std::move(owned), offer, admitted);
            SEDS_TRY(outcome.result);
            note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
            return Ok();
        }
        SEDS_TRY(batch_before_direct(admission, handler, ty));
#endif
        SEDS_TRY_ASSIGN(side_transport::SideTransportFrames frames,
                        encode_side_transport_frames(side, std::move(opts), std::move(owned)));
        PackedFrameOutcome outcome =
            offer_packed_side_frames(admission, handler, std::move(frames), PackedFrameOffer{ty, priority, service}, admitted);
        SEDS_TRY(outcome.result);
        note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
        return Ok();
    } else {
        // (Packet handler, Packed item)
        const PacketHandlerFn& f = *handler.as_packet();
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(std::span<const uint8_t>(*data.as_packed())));
        result = retry_with_attempts(config::runtime_max_handler_retries(), [&]() -> Result<void> { return f(pkt); });
    }
    if (result.is_ok()) {
        admitted = true;
        auto bytes = router_item_wire_len(data);
        if (bytes.is_ok()) note_side_tx_complete(side, ty, bytes.value(), relayed, result.value(), started_ms);
        return Ok();
    }
    auto [err, attempts] = std::move(result).error();
    note_side_tx_failure(side, ty, attempts);
    return Err(std::move(err));
}

Result<std::optional<RouterItem>> Router::adjust_reliable_for_side(RouterSideOptions opts, RouterItem data,
                                                                   bool preserve_end_to_end_ack) const {
    using Out = std::optional<RouterItem>;
    if (opts.reliable_enabled) return Out(std::move(data));

    if (SharedBytes* bytes = data.as_packed()) {
        SEDS_TRY_ASSIGN(auto frame, wire_format::peek_routing_frame_info_unchecked(std::span<const uint8_t>(*bytes)));
        if (is_reliable_type(frame.envelope.ty) && frame.reliable) {
            const wire_format::ReliableHeader hdr = *frame.reliable;
            if ((hdr.flags & wire_format::RELIABLE_FLAG_ACK_ONLY) != 0) return Out();
            if ((hdr.flags & wire_format::RELIABLE_FLAG_UNSEQUENCED) == 0) {
                SEDS_TRY_ASSIGN(auto rewritten,
                                wire_format::rewrite_reliable_header_owned(
                                    std::span<const uint8_t>(*bytes), wire_format::RELIABLE_FLAG_UNSEQUENCED, hdr.seq, 0));
                if (!rewritten) return Out(RouterItem::from_packed(std::move(*bytes)));
                return Out(RouterItem::from_packed(shared_bytes::convert<SharedBytes>(std::move(*rewritten))));
            }
        }
        return Out(RouterItem::from_packed(std::move(*bytes)));
    }
    const Packet& pkt = *data.as_packet();
    const DataType ty = pkt.data_type();
    if (ty == DataType::RELIABLE_ACK || ty == DataType::RELIABLE_PARTIAL_ACK || ty == DataType::RELIABLE_PACKET_REQUEST) {
        if (preserve_end_to_end_ack && is_end_to_end_ack_packet(pkt)) return Out(std::move(data));
        return Out();
    }
    return Out(std::move(data));
}

#if SEDSNET_FEATURE_STD
void Router::note_exhausted(diagnostics::ReliableExhaustionCounts& counts,
                            VecDeque<diagnostics::ExhaustedReliable>& recent,
                            diagnostics::ExhaustedReliable exhausted) {
#else
void Router::note_exhausted(diagnostics::ReliableExhaustionCounts& counts, diagnostics::ExhaustedReliable exhausted) {
#endif
    uint64_t* counter = nullptr;
    if (exhausted.end_to_end && exhausted.ordered) {
        counter = &counts.end_to_end_ordered;
    } else if (exhausted.end_to_end) {
        counter = &counts.end_to_end_unordered;
    } else if (exhausted.ordered) {
        counter = &counts.hop_ordered;
    } else {
        counter = &counts.hop_unordered;
    }
    *counter = sat_add_u64(*counter, 1);
#if SEDSNET_FEATURE_STD
    if (recent.len() >= EXHAUSTED_RECENT) (void)recent.pop_front();
    recent.push_back(exhausted);
#endif
}

#if SEDSNET_FEATURE_STD
std::vector<diagnostics::ExhaustedReliable> Router::take_exhausted_reliable() const {
    auto st = state.lock();
    std::vector<diagnostics::ExhaustedReliable> out;
    out.reserve(st->exhausted_recent.len());
    while (auto item = st->exhausted_recent.pop_front()) out.push_back(*item);
    return out;
}
#endif

void Router::install_hop_probe(RouterSideId side, DataType ty, uint32_t probe, const SharedBytes& first,
                               uint64_t now) const {
    const bool sealed = e2e_seal_config_for_type(ty).has_value();
    std::optional<SharedBytes> renumbered;
    if (!sealed) {
        auto rewritten = shared_bytes::with_slice(first, [&](std::span<const uint8_t> wire) {
            return wire_format::rewrite_reliable_header_owned(wire, 0, probe, 0);
        });
        if (rewritten.is_ok() && rewritten.value().is_ok() && rewritten.value().value().has_value()) {
            renumbered = shared_bytes::convert<SharedBytes>(std::move(*rewritten.value().value()));
        }
    }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    if (renumbered) (void)renumbered->park_for_queue();
#endif
    auto st = state.lock();
    auto it = st->reliable_tx.find(reliable_key(side, ty));
    if (it == st->reliable_tx.end()) return;
    ReliableTxState& stream = it->second;
    if (!stream.resync || stream.resync->probe != probe || !stream.sent.empty()) return;
    if (renumbered) {
        // Sent at the next retransmit interval.
        stream.sent.insert_or_assign(probe, ReliableSent{std::move(*renumbered), now, FirstHopOffer::Complete, 0, false, false});
        stream.sent_order.push_back(probe);
    } else {
        stream.resync.reset();
        stream.next_seq = 0;
    }
}

}  // namespace sedsnet::router
