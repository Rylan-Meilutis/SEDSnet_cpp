// Port of src/router/public_io.rs (non-template items; the `log*` member
// templates are in router/public_io.hpp).
#include "router.hpp"

#include "memory_admission.hpp"
#include "wire_bundle.hpp"
#include "wire_bundle/batch.hpp"

namespace sedsnet::router {

namespace {

SharedBytes copy_shared(std::span<const uint8_t> bytes) {
    return shared_bytes::convert<SharedBytes>(sedsnet::SharedSlice<uint8_t>::copy_from(bytes));
}

}  // namespace

Result<void> Router::tx_item(RouterTxItem item) const { return tx_item_impl(std::move(item), false, false); }

Result<void> Router::rx_packed(std::span<const uint8_t> bytes) const {
    if (side_tx_active()) {
        return rx_packed_queue(bytes);
    }
    SEDS_TRY(wire_format::verify_frame_crc(bytes));
    SEDS_TRY(memory_admission::check_receive(bytes));
    RouterItem data = RouterItem::from_packed(copy_shared(bytes));
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    const RouterRxItem item{std::nullopt, std::move(data), priority};
    return rx_item(item, false);
}

Result<void> Router::rx(const Packet& pkt) const {
    if (side_tx_active()) {
        return rx_queue(pkt);
    }
    RouterItem data = RouterItem::from_packet(pkt);
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    const RouterRxItem item{std::nullopt, std::move(data), priority};
    return rx_item(item, false);
}

Result<void> Router::rx_from_side(const Packet& pkt, RouterSideId side) const {
    if (side_tx_active()) {
        return rx_queue_from_side(pkt, side);
    }
    SEDS_TRY(ensure_side_ingress_enabled(side));
    RouterItem data = RouterItem::from_packet(pkt);
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    const RouterRxItem item{side, std::move(data), priority};
    return rx_item(item, false);
}

Result<void> Router::rx_packed_from_side(std::span<const uint8_t> bytes, RouterSideId side) const {
    return rx_packed_from_side_frame(bytes, side, false);
}

Result<void> Router::rx_packed_from_side_frame(std::span<const uint8_t> bytes, RouterSideId side,
                                               bool crc_verified) const {
    if (side_tx_active()) {
        return rx_packed_queue_from_side_frame(bytes, side, crc_verified);
    }
    SEDS_TRY(ensure_side_ingress_enabled(side));
#if SEDSNET_FEC_RX
    if (!crc_verified && fec_rx(side, bytes, false)) {
        return {};
    }
#endif
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    if (!crc_verified && wire_bundle::is_bundle(bytes)) {
        return rx_compact_bundle(bytes, side, false);
    }
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    if (!crc_verified && wire_bundle::batch::is_batch(bytes)) {
        return rx_delta_batch(bytes, side, false);
    }
#endif
    SEDS_TRY_ASSIGN(std::optional<SharedBytes> decoded, decode_side_transport_frame_inner(side, bytes, crc_verified));
    if (!decoded.has_value()) {
        return {};
    }
    RouterItem data = RouterItem::from_packed(std::move(*decoded));
#if SEDSNET_FEATURE_TIMESYNC
    timesync_note_rx(data, monotonic_now_ns());
#endif
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    const RouterRxItem item{side, std::move(data), priority};
    return rx_item(item, false);
}

void Router::stamp_origin_epoch(Packet& pkt) const {
#if SEDSNET_FEATURE_TIMESYNC
    if (!pkt.time_epoch_stated() && pkt.sender() == sender_arc().view()) {
        pkt.set_time_epoch(network_time_epoch());
    }
#endif
    stamp_reliable_origin(pkt);
}

bool Router::type_carries_origin(DataType ty) { return wire_format::type_carries_origin(ty.as_u32()); }

wire_format::ReliableOrigin Router::next_reliable_origin() const {
    const uint32_t n = origin_seq.fetch_add(1, std::memory_order_relaxed);
    return wire_format::ReliableOrigin{origin_epoch, static_cast<uint16_t>(static_cast<uint16_t>(n % 65'535) + 1)};
}

void Router::stamp_reliable_origin(Packet& pkt) const {
    if (!pkt.reliable_origin().has_value() && type_carries_origin(pkt.data_type()) &&
        pkt.sender() == sender_arc().view()) {
        pkt.set_reliable_origin(next_reliable_origin());
    }
}

std::optional<wire_format::ReliableOrigin> Router::logged_origin(DataType ty) const {
    if (type_carries_origin(ty)) {
        return next_reliable_origin();
    }
    return std::nullopt;
}

Result<sedsnet::SharedSlice<uint8_t>> Router::stamp_reliable_origin_packed(sedsnet::SharedSlice<uint8_t> bytes) const {
    SEDS_TRY_ASSIGN(wire_format::RoutingFrameInfo info, wire_format::peek_routing_frame_info_unchecked(bytes.span()));
    if (info.origin(bytes.span()).has_value() || info.ack_only() || !type_carries_origin(info.envelope.ty)
        // A sealed frame's origin field is authenticated data: it keeps the
        // one it was sealed with.
        || (!bytes.empty() && (bytes[0] & 0x10) != 0) ||
        info.envelope.source_address != packet::sender_address_u32(sender_arc().view())) {
        return bytes;
    }
    SEDS_TRY_ASSIGN(std::optional<sedsnet::SharedSlice<uint8_t>> stamped,
                    wire_format::with_reliable_origin(bytes.span(), next_reliable_origin()));
    if (stamped.has_value()) {
        return std::move(*stamped);
    }
    return bytes;
}

Result<void> Router::ensure_application_origin_allowed() const {
    if (routing_config::local_services(cfg.role)) {
        return {};
    }
    return TelemetryError::PermissionDenied();
}

Result<void> Router::tx(Packet pkt) const {
    SEDS_TRY(ensure_application_origin_allowed());
    stamp_origin_epoch(pkt);
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    if (side_tx_active()) {
        return tx_queue_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))});
    }
    return tx_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))});
}

Result<void> Router::tx_packed(sedsnet::SharedSlice<uint8_t> pkt) const {
    SEDS_TRY(ensure_application_origin_allowed());
    SEDS_TRY(wire_format::verify_frame_crc(pkt.span()));
    SEDS_TRY_ASSIGN(sedsnet::SharedSlice<uint8_t> stamped, stamp_reliable_origin_packed(std::move(pkt)));
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    if (side_tx_active()) {
        return tx_queue_item(
            RouterTxItem::Broadcast{RouterItem::from_packed(shared_bytes::convert<SharedBytes>(std::move(stamped)))});
    }
    return tx_item(RouterTxItem::Broadcast{RouterItem::from_packed(shared_bytes::convert<SharedBytes>(std::move(stamped)))});
}

Result<void> Router::tx_queue(Packet pkt) const {
    SEDS_TRY(ensure_application_origin_allowed());
    stamp_origin_epoch(pkt);
    return tx_queue_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))});
}

#if SEDSNET_FEATURE_STD
Result<void> Router::try_tx_queue(Packet pkt) const {
    SEDS_TRY(ensure_application_origin_allowed());
    stamp_origin_epoch(pkt);
    RouterItem data = RouterItem::from_packet(std::move(pkt));
    SEDS_TRY_ASSIGN(auto type_priority, item_type_priority(data));
    const DataType ty = type_priority.first;
    auto locked = this->state.try_lock();
    if (!locked.has_value()) {
        return TelemetryError::Io("router core busy");
    }
    RouterInner& state = **locked;
    const uint8_t priority = state.is_managed_variable(ty.as_u32())
                                 ? transport_priority(DataType::MANAGED_VARIABLE_VALUE)
                                 : type_priority.second;
    TxQueued row;
    row.disposable = TX_DISPOSABLE;
    row.item = RouterTxItem::Broadcast{std::move(data)};
    row.ignore_local = false;
    row.priority = priority;
    row.delivery_state = QueuedDelivery::Untracked;
    row.accepted_type = 0;
    row.deferred_since_ms = 0;
    row.retry_after_ms = 0;
    return state.push_transmit(std::move(row));
}
#endif

Result<void> Router::tx_packed_queue(sedsnet::SharedSlice<uint8_t> data) const {
    SEDS_TRY(ensure_application_origin_allowed());
    SEDS_TRY(wire_format::verify_frame_crc(data.span()));
    SEDS_TRY_ASSIGN(sedsnet::SharedSlice<uint8_t> stamped, stamp_reliable_origin_packed(std::move(data)));
    return tx_queue_item(
        RouterTxItem::Broadcast{RouterItem::from_packed(shared_bytes::convert<SharedBytes>(std::move(stamped)))});
}

}  // namespace sedsnet::router
