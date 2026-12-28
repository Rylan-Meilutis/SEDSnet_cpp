// Port of src/router/prepared_queue.rs: caller-owned queued Packet
// preparation with atomic pending-type admission. Preparation may
// wait/allocate. Commit only tries SDK locks; no clock, provider or
// application/transport callback runs here. This is not realtime.
// Upstream module gate: `#[cfg(feature = "std")]`.

#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_STD

/// Recover the exact original Packet if it has not been admitted.
std::optional<Packet> PreparedQueuedPacket::into_packet() && { return std::move(packet); }

/// Nonwaiting conservative ownership inspection. Busy is not clear. A
/// momentary proof only: use the atomic queue API for queue admission.
Expected<bool, TryPendingTypeError> Router::try_has_pending_reliable_tx_type(DataType ty) const {
    auto st = state.try_lock();
    if (!st.has_value()) return Expected<bool, TryPendingTypeError>::err(TryPendingTypeError::CoreBusy);
    return Expected<bool, TryPendingTypeError>::ok(pending_reliable_tx_type_locked(**st, ty));
}

/// Prepare outside application admission guards. No queue, transport,
/// reliable sequence, clock or P2P session effects. Errors return the Packet.
Expected<PreparedQueuedPacket, PrepareQueuedPacketFailure> Router::prepare_tx_queue(Packet packet) const {
    using Out = Expected<PreparedQueuedPacket, PrepareQueuedPacketFailure>;
    if (auto allowed = ensure_application_origin_allowed(); allowed.is_err()) {
        return Out::err(PrepareQueuedPacketFailure{std::move(allowed).error(), std::move(packet)});
    }
    const DataType ty = packet.data_type();
    const std::optional<MessageMeta> found = config::try_get_message_meta(ty);
    if (!found.has_value()) return Out::err(PrepareQueuedPacketFailure{TelemetryError::BadArg(), std::move(packet)});
    const MessageMeta& meta = *found;
    // Derive priority directly from the captured schema. Calling the public
    // schema helpers here could mix snapshots during schema change.
    uint8_t priority = 0;
    if (ty == DataType::RELIABLE_ACK || ty == DataType::RELIABLE_PARTIAL_ACK ||
        ty == DataType::RELIABLE_PACKET_REQUEST || ty == DataType::DISCOVERY_ANNOUNCE ||
        ty == DataType::DISCOVERY_TIMESYNC_SOURCES || ty == DataType::DISCOVERY_TOPOLOGY ||
        ty == DataType::DISCOVERY_TOPOLOGY_REQUEST || ty == DataType::DISCOVERY_LEAVE ||
        ty == DataType::DISCOVERY_LINK_CAPABILITIES || ty == DataType::DISCOVERY_ADDRESS) {
        priority = 255;
    } else if (ty == DataType::DISCOVERY_SCHEMA || ty == DataType::DISCOVERY_SCHEMA_REQUEST ||
               ty == DataType::MANAGED_VARIABLE_REQUEST || ty == DataType::MANAGED_VARIABLE_VALUE ||
               ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
               ty == DataType::TIME_SYNC_RESPONSE) {
        priority = NETWORK_CONTROL_PRIORITY;
    } else if (type_is_urgent(ty)) {
        priority = 255;
    } else {
        priority = std::min<uint8_t>(meta.priority, 253);
    }
    auto small_u8 = [](const MessageElement& e) {
        return e.kind == MessageElement::Kind::Static && e.count <= 16 && e.data_type() == MessageDataType::UInt8;
    };
    const size_t targets = packet.wire_target_senders().size();
    const std::optional<MessageElement> shape = packet.wire_shape();
    const bool small_control = packet.payload().size() <= 16 && packet.endpoints().size() <= 3 && targets >= 1 &&
                               targets <= 3 && small_u8(meta.element) && (!shape.has_value() || small_u8(*shape));
    if (small_control) priority = std::max<uint8_t>(priority, 254);
    const bool untracked_disposable =
        is_internal_control_type(ty) ||
        (meta.reliable == ReliableMode::None && packet.wire_target_senders().empty());
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    if (auto parked = packet.park_for_queue(); parked.is_err()) {
        return Out::err(PrepareQueuedPacketFailure{std::move(parked).error(), std::move(packet)});
    }
#endif
    // Match TxQueued::byte_cost, saturating every component conservatively.
    const size_t cost = sat_add(sat_add(sat_add(packet.queue_byte_cost_saturated(), sizeof(bool)), sizeof(uint8_t)),
                                sat_mul(2, sizeof(uint64_t)));
    PreparedQueuedPacket out;
    out.router = this;
    out.packet = std::move(packet);
    out.meta = meta;
    out.ty = ty;
    out.priority = priority;
    out.cost = cost;
    out.untracked_disposable = untracked_disposable;
    return Out::ok(std::move(out));
}

/// Atomically inspect existing reliable-type ownership and queue one Packet.
/// No SDK mutex waits, clock/provider calls or callbacks. No growth/eviction.
/// Refusals preserve the unadmitted original Packet and every existing owner.
/// Ok transfers local SDK ownership once; it is not peer delivery/completion.
Expected<void, TryQueuedPacketError> Router::try_tx_queue_unless_pending_reliable_type(
    PreparedQueuedPacket& prepared, DataType blocked) const {
    using Out = Expected<void, TryQueuedPacketError>;
    if (!prepared.packet.has_value()) return Out::err(TryQueuedPacketError::AlreadyAdmitted);
    if (!routing_config::local_services(cfg.role)) return Out::err(TryQueuedPacketError::OriginNotAllowed);
    if (this != prepared.router) return Out::err(TryQueuedPacketError::StalePreparation);
    auto guard = state.try_lock();
    if (!guard.has_value()) return Out::err(TryQueuedPacketError::CoreBusy);
    RouterInner& st = **guard;
    if (pending_reliable_tx_type_locked(st, blocked)) return Out::err(TryQueuedPacketError::BlockedPendingReliableType);
    auto schema = config::try_prepared_schema_guard();
    if (!schema.has_value()) return Out::err(TryQueuedPacketError::SchemaBusy);
    if (!schema->matches(prepared.ty, prepared.meta)) return Out::err(TryQueuedPacketError::StalePreparation);
    const size_t used = st.queued_packet_budget_used(*schema);
    const size_t cost = prepared.cost;
    if (used == SIZE_MAX || cost == SIZE_MAX || cost > SIZE_MAX - used || used + cost > st.memory.max_queue_budget ||
        !st.transmit_queue.fits_prepared_batch(std::span<const size_t>(&cost, 1))) {
        return Out::err(TryQueuedPacketError::Capacity);
    }
    uint8_t priority = st.is_managed_variable(prepared.ty.as_u32()) ? 254 : prepared.priority;
    QueuedDelivery delivery = QueuedDelivery::Untracked;
    switch (prepared.meta.reliable) {
        case ReliableMode::Ordered:
            delivery = QueuedDelivery::Ordered;
            break;
        case ReliableMode::Unordered:
            delivery = QueuedDelivery::Unordered;
            break;
        case ReliableMode::None:
            delivery = QueuedDelivery::Untracked;
            break;
    }
    if (delivery == QueuedDelivery::Ordered) {
        for (const TxQueued& q : st.transmit_queue.iter()) {
            if (RouterInner::ordered_original_type(q).has_value() && q.accepted_type == prepared.ty.as_u32()) {
                priority = q.priority;
                delivery = QueuedDelivery::OrderedTail;
                break;
            }
        }
    }
    TxQueued item;
    item.disposable = delivery != QueuedDelivery::Untracked ? 0 : static_cast<uint8_t>(prepared.untracked_disposable);
    item.item = RouterTxItem(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(*prepared.packet))});
    prepared.packet.reset();
    item.ignore_local = false;
    item.priority = priority;
    item.delivery_state = delivery;
    item.accepted_type = prepared.ty.as_u32();
    item.deferred_since_ms = 0;
    item.retry_after_ms = 0;
    st.transmit_queue.push_prepared_batch_item(std::move(item), cost, priority,
                                               [](const TxQueued& q) { return q.priority; });
    return Out::ok();
}

#endif  // SEDSNET_FEATURE_STD

}  // namespace sedsnet::router
