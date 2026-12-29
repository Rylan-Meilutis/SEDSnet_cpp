// Port of src/router/rx_queue.rs.
#include "router.hpp"
#include "platform.hpp"
#include "router/test_hooks.hpp"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "diag_text.hpp"
#include "memory_admission.hpp"
#include "small_sort.hpp"
#include "wire_bundle.hpp"
#include "wire_bundle/batch.hpp"

namespace sedsnet::router {

namespace {

SharedBytes copy_shared(std::span<const uint8_t> bytes) {
    return shared_bytes::convert<SharedBytes>(sedsnet::SharedSlice<uint8_t>::copy_from(bytes));
}

/// `small_sort::sort` + `Vec::dedup` + optional `retain(|ep| ep != failed)`.
void sort_dedup_without(std::vector<DataEndpoint>& recipients, std::optional<DataEndpoint> failed) {
    small_sort::sort(std::span<DataEndpoint>(recipients));
    recipients.erase(std::unique(recipients.begin(), recipients.end()), recipients.end());
    if (failed.has_value()) {
        recipients.erase(std::remove(recipients.begin(), recipients.end(), *failed), recipients.end());
    }
}

}  // namespace

#if SEDSNET_FEATURE_STD
std::optional<lock::ActiveSideTxGuard> Router::try_enter_side_tx_gate(size_t side,
                                                                      std::shared_ptr<lock::ReentryGate> gate) const {
    (void)side;
    std::optional<lock::ActiveSideTxGuard> result = side_tx_activity.try_enter(std::move(gate));
#if SEDSNET_TEST_HOOKS
    managed_order_side_gate_causal::observe(*this, "side_gate");
#endif
    return result;
}
#endif

#if !SEDSNET_FEATURE_STD
std::optional<lock::ReentryGate::Guard> Router::try_enter_side_tx(size_t _side) const {
    (void)_side;
    return side_tx_gate.try_enter();
}
#endif

bool Router::side_tx_active() const {
#if SEDSNET_FEATURE_STD
    return side_tx_activity.is_active();
#else
    return side_tx_gate.is_active();
#endif
}

Result<void> Router::process_rx_queue() const { return process_rx_queue_with_timeout(0); }

Result<void> Router::rx_packed_queue(std::span<const uint8_t> bytes) const {
    SEDS_TRY(wire_format::verify_frame_crc(bytes));
    SEDS_TRY(memory_admission::check_receive(bytes));
    RouterItem data = RouterItem::from_packed(copy_shared(bytes));
    SEDS_TRY_ASSIGN(const uint8_t priority, item_service_priority(data));
    auto st = this->state.lock();
    SEDS_TRY(st->push_received(RouterRxItem{std::nullopt, std::move(data), priority}));
    return {};
}

Result<void> Router::rx_packed_queue_isr(std::span<const uint8_t> bytes) const {
    SEDS_TRY(wire_format::verify_frame_crc(bytes));
    SEDS_TRY(memory_admission::check_receive(bytes));
    RouterItem data = RouterItem::from_packed(copy_shared(bytes));
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    if (!isr_rx_queue) {
        return TelemetryError::PermissionDenied();
    }
    return isr_rx_queue->push_back_prioritized(RouterRxItem{std::nullopt, std::move(data), priority});
}

Result<void> Router::rx_queue(Packet pkt) const {
    SEDS_TRY(pkt.validate());
    RouterItem data = RouterItem::from_packet(std::move(pkt));
    SEDS_TRY_ASSIGN(const uint8_t priority, item_service_priority(data));
    auto st = this->state.lock();
    SEDS_TRY(st->push_received(RouterRxItem{std::nullopt, std::move(data), priority}));
    return {};
}

Result<void> Router::rx_queue_isr(Packet pkt) const {
    SEDS_TRY(pkt.validate());
    RouterItem data = RouterItem::from_packet(std::move(pkt));
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    if (!isr_rx_queue) {
        return TelemetryError::PermissionDenied();
    }
    return isr_rx_queue->push_back_prioritized(RouterRxItem{std::nullopt, std::move(data), priority});
}

Result<void> Router::rx_queue_from_side(Packet pkt, RouterSideId side) const {
    SEDS_TRY(ensure_side_ingress_enabled(side));
    SEDS_TRY(pkt.validate());
    RouterItem data = RouterItem::from_packet(std::move(pkt));
    SEDS_TRY_ASSIGN(const uint8_t priority, item_service_priority(data));
    auto st = this->state.lock();
    SEDS_TRY(st->push_received(RouterRxItem{side, std::move(data), priority}));
    return {};
}

Result<void> Router::rx_queue_from_side_isr(Packet pkt, RouterSideId side) const {
    SEDS_TRY(ensure_side_ingress_enabled(side));
    SEDS_TRY(pkt.validate());
    RouterItem data = RouterItem::from_packet(std::move(pkt));
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    if (!isr_rx_queue) {
        return TelemetryError::PermissionDenied();
    }
    return isr_rx_queue->push_back_prioritized(RouterRxItem{side, std::move(data), priority});
}

#if SEDSNET_FEATURE_COMPACT_BUNDLE
Result<void> Router::rx_compact_bundle(std::span<const uint8_t> bytes, RouterSideId side, bool queued) const {
    // Each canonical frame is rebuilt, with a fresh CRC, from the verified
    // bundle; it needs no second check.
    auto each = [&](std::span<const uint8_t> frame) -> Result<void> {
        Result<void> ignored = queued ? rx_packed_queue_from_side_frame(frame, side, true)
                                      : rx_packed_from_side_frame(frame, side, true);
        (void)ignored;
        return {};
    };
    SEDS_TRY(wire_bundle::unpack_bundle(bytes, each));
    return {};
}
#endif

#if SEDSNET_FEATURE_BATCH_DELTA
Result<void> Router::rx_delta_batch(std::span<const uint8_t> bytes, RouterSideId side, bool queued) const {
    // No router writes group-check batches, and delivering the intact groups
    // of a damaged one would buffer rebuilt frames: refuse them.
    if (bytes.size() > 1 && (bytes[1] & wire_bundle::batch::BATCH_GROUP_CRC) != 0) {
        return TelemetryError::Unpack("group-check batch");
    }
    auto each = [&](std::span<const uint8_t> frame) -> Result<void> {
        Result<void> ignored = queued ? rx_packed_queue_from_side_frame(frame, side, true)
                                      : rx_packed_from_side_frame(frame, side, true);
        (void)ignored;
        return {};
    };
    SEDS_TRY(wire_bundle::batch::unpack_batch(bytes, each));
    return {};
}
#endif

Result<void> Router::rx_packed_queue_from_side(std::span<const uint8_t> bytes, RouterSideId side) const {
    return rx_packed_queue_from_side_frame(bytes, side, false);
}

Result<void> Router::rx_packed_queue_from_side_frame(std::span<const uint8_t> bytes, RouterSideId side,
                                                     bool crc_verified) const {
#if SEDSNET_FEC_RX
    if (!crc_verified && fec_rx(side, bytes, true)) {
        return {};
    }
#endif
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    if (!crc_verified && wire_bundle::is_bundle(bytes)) {
        SEDS_TRY(ensure_side_ingress_enabled(side));
        return rx_compact_bundle(bytes, side, true);
    }
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    if (!crc_verified && wire_bundle::batch::is_batch(bytes)) {
        SEDS_TRY(ensure_side_ingress_enabled(side));
        return rx_delta_batch(bytes, side, true);
    }
#endif
    // The ingress check rides on the decoder's first lock.
    SEDS_TRY_ASSIGN(std::optional<SharedBytes> decoded, decode_side_transport_frame_with(side, bytes, crc_verified, true));
    if (!decoded.has_value()) {
        return {};
    }
    RouterItem data = RouterItem::from_packed(std::move(*decoded));
    SEDS_TRY_ASSIGN(const uint8_t priority, item_service_priority(data));
#if SEDSNET_FEATURE_TIMESYNC
    timesync_note_rx(data, monotonic_now_ns());
#endif
    auto st = this->state.lock();
    SEDS_TRY(st->push_received(RouterRxItem{side, std::move(data), priority}));
    return {};
}

Result<void> Router::rx_packed_queue_from_side_isr(std::span<const uint8_t> bytes, RouterSideId side) const {
    SEDS_TRY(ensure_side_ingress_enabled(side));
    SEDS_TRY(wire_format::verify_frame_crc(bytes));
    SEDS_TRY(memory_admission::check_receive(bytes));
    RouterItem data = RouterItem::from_packed(copy_shared(bytes));
#if !SEDSNET_FEC_RX
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
#else
    // FEC repairs are not canonical frames: queue them last (after the
    // block's frames) and leave all FEC work to the task-context drain.
    uint8_t priority = 0;
    {
        auto computed = router_item_priority(data);
        if (computed.is_ok()) {
            priority = *computed;
        } else if (fec::is_repair(bytes)) {
            priority = 0;
        } else {
            return std::move(computed).error();
        }
    }
#endif
    if (!isr_rx_queue) {
        return TelemetryError::PermissionDenied();
    }
    return isr_rx_queue->push_back_prioritized(RouterRxItem{side, std::move(data), priority});
}

Expected<size_t, std::pair<TelemetryError, size_t>> Router::retry_with_attempts(size_t times,
                                                                                DynFnMut<Result<void>()> f) const {
    using Out = Expected<size_t, std::pair<TelemetryError, size_t>>;
    const size_t effective = routing_config::local_services(cfg.role) ? times : std::min<size_t>(times, 1);
    std::optional<std::pair<TelemetryError, size_t>> last_err;
    for (size_t attempt = 0; attempt < effective; ++attempt) {
        Result<void> result = f();
        if (result.is_ok()) {
            return Out::ok(attempt + 1);
        }
        // Transport or allocator pressure needs another service pass;
        // repeating the same callback synchronously cannot clear it.
        if (is_transient_tx_error(result.error())) {
            return Out::err(std::make_pair(std::move(result).error(), attempt + 1));
        }
        last_err = std::make_pair(std::move(result).error(), attempt + 1);
    }
    if (!last_err.has_value()) SEDSNET_PANIC("times > 0");  // expect("times > 0")
    return Out::err(std::move(*last_err));
}

bool Router::endpoint_has_packet_handler(DataEndpoint ep) const {
    for (const EndpointHandler& h : cfg.handlers()) {
        if (h.endpoint == ep && h.handler.as_packet() != nullptr) return true;
    }
    return false;
}

bool Router::endpoint_has_packed_handler(DataEndpoint ep) const {
    for (const EndpointHandler& h : cfg.handlers()) {
        if (h.endpoint == ep && h.handler.as_packed() != nullptr) return true;
    }
    return false;
}

bool Router::packet_has_local_handler(const Packet& pkt) const {
    for (DataEndpoint ep : pkt.endpoints()) {
        if (endpoint_has_packet_handler(ep) || endpoint_has_packed_handler(ep)) return true;
    }
    return false;
}

bool Router::packet_has_local_delivery(const Packet& pkt) const {
    return packet_has_local_handler(pkt) || is_managed_variable_type(pkt.data_type());
}

Result<void> Router::call_handler_with_retries(DataEndpoint dest, const EndpointHandler& handler,
                                               std::optional<std::span<const uint8_t>> data,
                                               const Packet* pkt_for_ctx,
                                               const wire_format::TelemetryEnvelope* env_for_ctx,
                                               bool called_from_queue) const {
    std::optional<RouterItem> owned_tmp;
    if (data.has_value()) {
        owned_tmp = RouterItem::from_packed(copy_shared(*data));
    } else if (pkt_for_ctx != nullptr) {
        owned_tmp = RouterItem::from_packet(*pkt_for_ctx);
    } else {
        // debug_assert!: "call_handler_with_retries called without data or
        // packet context".
        return {};
    }
    const RouterItem& item_for_ctx = *owned_tmp;

    if (const PacketHandlerFn* f = handler.handler.as_packet()) {
        if (pkt_for_ctx == nullptr) SEDSNET_PANIC("Packet handler requires Packet context");  // expect("Packet handler requires Packet context")
        const Packet& pkt = *pkt_for_ctx;
        auto run = [&]() { return (*f)(pkt); };
        return with_retries(*this, dest, item_for_ctx, pkt_for_ctx, env_for_ctx, called_from_queue, run);
    }
    const PackedHandlerFn* f = handler.handler.as_packed();
    if (data.has_value()) {
        const std::span<const uint8_t> bytes = *data;
        auto run = [&]() { return (*f)(bytes); };
        return with_retries(*this, dest, item_for_ctx, pkt_for_ctx, env_for_ctx, called_from_queue, run);
    }
    return {};
}

Result<void> Router::handle_callback_error_from_env(const wire_format::TelemetryEnvelope& env,
                                                    std::optional<DataEndpoint> dest, TelemetryError e,
                                                    bool called_from_queue) const {
    if (!routing_config::local_services(cfg.role)) {
        return e;
    }

    // Allocator refusal is backpressure, not a diagnostic packet. Even
    // formatting an error string can exhaust the remaining small blocks.
    if (e.is(TelemetryError::Kind::Io, "memory pressure")) {
        return e;
    }

    std::vector<DataEndpoint> recipients;
    for (DataEndpoint ep : env.endpoints.span()) {
        if (cfg.is_local_endpoint(ep)) recipients.push_back(ep);
    }
    sort_dedup_without(recipients, dest);

    const SharedStr device = sender_arc();
    const std::string error_msg = diag_text::handler_failed(dest, true, device.view(), e);

    if (recipients.empty() && !dest.has_value()) {
        fallback_stdout(error_msg);
        return {};
    }

    if (recipients.empty()) {
        recipients.assign(env.endpoints.span().begin(), env.endpoints.span().end());
        sort_dedup_without(recipients, dest);
    }

    if (recipients.empty()) {
        fallback_stdout(error_msg);
        return {};
    }

    const SharedBytes payload = make_error_payload(error_msg);

    SEDS_TRY_ASSIGN(Packet error_pkt,
                    Packet::make(DataType::TELEMETRY_ERROR, recipients, env.sender.view(), env.timestamp_ms,
                                 shared_bytes::convert<sedsnet::SharedSlice<uint8_t>>(payload)));
    return emit_internal_tx(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(error_pkt))}, false,
                            called_from_queue);
}

}  // namespace sedsnet::router
