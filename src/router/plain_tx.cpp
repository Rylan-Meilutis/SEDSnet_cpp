// Port of src/router/plain_tx.rs: plain and general side transmission.
#include "router.hpp"

#include "message_meta.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

Result<void> Router::tx_item_impl(RouterTxItem item, bool ignore_local, bool called_from_queue) const {
    DispatchContext context;
    return tx_item_impl_with_retry(std::move(item), ignore_local, called_from_queue, context);
}

std::optional<wire_format::RoutingFrameInfo> Router::plain_side_frame(const SharedBytes& bytes) const {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (plain_transit_test_switch::disabled()) return std::nullopt;
#endif
    const std::span<const uint8_t> view(bytes);
    // A pending codec preparation (0x01 without 0x10) or a reliable header
    // (0x02) rules plain transit out without parsing.
    if (!view.empty() && ((view[0] & 0x11) == 1 || (view[0] & 0x02) != 0)) return std::nullopt;
    auto parsed = wire_format::peek_routing_frame_info_unchecked(view);
    if (parsed.is_err()) return std::nullopt;
    wire_format::RoutingFrameInfo frame = std::move(parsed).value();
    const wire_format::RoutingEnvelope& env = frame.envelope;
    const bool plain = !is_internal_control_type(env.ty) && !is_reliable_type(env.ty) && !frame.reliable.has_value() &&
                       env.target_sender_count() == 0;
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (plain) plain_transit_test_switch::note_taken(1);
#endif
    if (!plain) return std::nullopt;
    return frame;
}

Result<std::optional<Result<void>>> Router::send_plain_to_side(std::optional<RouterSideId> src, RouterSideId dst,
                                                               const RouterItem& data, const SharedBytes& bytes,
                                                               const wire_format::RoutingFrameInfo& frame,
                                                               bool& admitted, EgressService service) const {
    using Out = std::optional<Result<void>>;
    const DataType ty = frame.envelope.ty;
    // `ensure_e2e_policy_supported_for_type`, keeping the sealing decision.
    const bool require_e2e = should_require_e2e_for_type(ty);
    const bool crypto_supported = require_e2e && e2e_crypto_supported();
    if (require_e2e && !crypto_supported && !wire_format::frame_is_sealed(std::span<const uint8_t>(bytes))) {
        return Err(TelemetryError::BadArg());
    }
    // Route permission and the side snapshot share one lock.
    RouterSideOptions opts;
    RouterTxHandlerFn handler;
#if SEDSNET_FEATURE_STD
    std::shared_ptr<lock::ReentryGate> gate;
#endif
    {
        auto st = state.lock();
        if (!route_allowed_locked(*st, src, ty, dst)) return Out();
        SEDS_TRY_ASSIGN(const RouterSide* side_ref_, side_ref(*st, dst));
#if SEDSNET_FEATURE_STD
        if (auto it = st->side_transport.find(dst); it != st->side_transport.end()) gate = it->second->tx_callback_gate;
#endif
        opts = side_ref_->opts;
        handler = side_ref_->tx_handler;
    }
#if SEDSNET_FEATURE_STD
    std::optional<lock::ActiveSideTxGuard> guard =
        gate ? try_enter_side_tx_gate(dst, std::move(gate)) : std::optional<lock::ActiveSideTxGuard>();
#else
    std::optional<lock::ReentryGate::Guard> guard = try_enter_side_tx(dst);
#endif
    if (!guard) return Out(Result<void>(Err(TelemetryError::Io("side tx busy"))));
    const SideTxAdmission admission{dst, std::move(opts), std::move(handler), std::move(*guard)};
    const bool relayed = src.has_value();
    const bool packed =
        admission.handler.as_packed() != nullptr || admission.handler.as_packed_with_priority() != nullptr;
    if (!packed) {
        const RouterTxHandlerFn handler_copy = admission.handler;
        return Out(call_side_tx_handler_admitted_with_service(admission, handler_copy, data, relayed, admitted, service));
    }
    return Out(call_plain_side_handler(admission, bytes, frame, crypto_supported, relayed, admitted, service));
}

Result<void> Router::call_plain_side_handler(const SideTxAdmission& admission, const SharedBytes& bytes,
                                             const wire_format::RoutingFrameInfo& frame, bool seal, bool relayed,
                                             bool& admitted, EgressService service) const {
    const RouterSideId side = admission.side;
    const uint64_t started_ms = clock->now_ms();
    auto [ty, priority] = packed_type_priority(std::span<const uint8_t>(bytes), frame);
    if (is_managed_variable_type(ty)) priority = transport_priority(DataType::MANAGED_VARIABLE_VALUE);
    // `prepare_packed_for_remote`: plain frames are sealed only when the
    // type requires it and cryptography is available.
    SharedBytes send_bytes;
    if (seal) {
        SEDS_TRY_ASSIGN(send_bytes, prepare_packed_for_remote(bytes, std::nullopt));
    } else {
        send_bytes = bytes;
    }
    // A relay batches transit frames per egress side too.
#if SEDSNET_FEATURE_BATCH_DELTA
    if (batch_wanted(admission, ty, priority, service)) {
        const PackedFrameOffer offer{ty, priority, service};
        PackedFrameOutcome outcome = batch_or_offer(admission, admission.handler, std::move(send_bytes), offer, admitted);
        SEDS_TRY(outcome.result);
        note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
        return Ok();
    }
    SEDS_TRY(batch_before_direct(admission, admission.handler, ty));
#endif
    SEDS_TRY_ASSIGN(side_transport::SideTransportFrames frames,
                    encode_side_transport_frames_known(side, admission.opts, std::move(send_bytes), false));
    PackedFrameOutcome outcome = offer_packed_side_frames(admission, admission.handler, std::move(frames),
                                                          PackedFrameOffer{ty, priority, service}, admitted);
    SEDS_TRY(outcome.result);
    note_side_tx_complete(side, ty, outcome.sent_bytes, relayed, outcome.attempts_total, started_ms);
    return Ok();
}

Result<std::optional<std::pair<Result<void>, SideReservation>>> Router::send_general_to_side(
    std::optional<RouterSideId> src, RouterSideId dst, RouterItem& data, bool ignore_local, bool called_from_queue,
    DispatchContext& context, EgressService egress_service) const {
    using Out = std::optional<std::pair<Result<void>, SideReservation>>;
    SEDS_TRY_ASSIGN(const DataType ty, item_data_type(data));
    SEDS_TRY(ensure_e2e_egress_supported(ty, data));
    if (const Packet* pkt = data.as_packet(); pkt != nullptr && !is_internal_control_type(pkt->data_type())) {
        SEDS_TRY(remember_managed_variable_packet(*pkt, !src.has_value()));
    }
    if (!ignore_local) {
        bool duplicate = false;
        if (!src) {
            SEDS_TRY_ASSIGN(duplicate, is_duplicate_local_pkt(data));
        } else {
            SEDS_TRY_ASSIGN(duplicate, is_duplicate_pkt(data));
        }
        if (duplicate) return Out();
        const bool suppress_local = is_internal_control_type(ty);
        if (!suppress_local) SEDS_TRY(dispatch_local_for_item(data, called_from_queue));
    }
    bool allowed = false;
    {
        auto st = state.lock();
        const bool route_allowed = route_allowed_locked(*st, src, ty, dst);
#if SEDSNET_FEATURE_TIMESYNC
        const bool timesync_allowed =
            !is_timesync_type(ty) || timesync_allowed_for_side_locked(*st, dst, ty, clock->now_ms());
#else
        const bool timesync_allowed = true;
#endif
        allowed = route_allowed && timesync_allowed;
    }
    if (!allowed) {
        if (ty == DataType::DISCOVERY_SCHEMA) {
            auto st = state.lock();
            RouterInner::schema_response_owner_lost(st->discovery_side_throttle,
                                                    std::make_pair(dst, get_hash(data)));
        }
        return Out();
    }
    if (context.claim && context.claim->side_retry) {
        const TxClaim claim = *context.claim;
        Result<void> send_result = [&]() -> Result<void> {
            SEDS_TRY_ASSIGN(SideTxAdmission admission, admit_side_tx(dst));
            SEDS_TRY(prepare_e2e_child_for_send(claim, dst, data));
            return send_reliable_to_admitted_side_with_service(admission, data, src.has_value(), context.admitted,
                                                               egress_service);
        }();
        return Out(std::in_place, std::move(send_result), SideReservation());
    }
    auto [send_result, reservation] =
        send_queued_to_side_with_service(dst, data, src.has_value(), context.admitted, egress_service);
    return Out(std::in_place, std::move(send_result), std::move(reservation));
}

}  // namespace sedsnet::router
