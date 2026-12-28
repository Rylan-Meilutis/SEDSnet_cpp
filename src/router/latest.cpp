// Port of src/router/latest.rs (feature `latest-value-egress`): opt-in
// replacement of never-encoded canonical egress samples.
#include "router.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS

#include <algorithm>

namespace sedsnet::router {

bool managed_turn_item(const TxQueued& queued, std::optional<RouterSideId> side, size_t max_frame_bytes) {
    const auto* to_side = queued.item.as_to_side();
    if (to_side == nullptr) {
        return false;
    }
    if (std::optional<RouterSideId>(to_side->dst) != side) {
        return false;
    }
    if (const Packet* packet = to_side->data.as_packet()) {
        if (!packet->wire_shape().has_value() && packet->wire_target_senders().empty() &&
            Router::canonical_catalog_stream(*packet, max_frame_bytes)) {
            return true;
        }
    }
    return (queued.disposable & (TX_LATEST_PENDING | TX_LATEST_TURN)) != 0;
}

DataType View::ty() const {
    if (const auto* p = std::get_if<const Packet*>(&v)) return (*p)->data_type();
    return std::get<wire_format::RoutingFrameInfo>(v).envelope.ty;
}

uint32_t View::source() const {
    if (const auto* p = std::get_if<const Packet*>(&v)) return packet::sender_address_u32((*p)->sender());
    return std::get<wire_format::RoutingFrameInfo>(v).envelope.source_address;
}

/// Source order across network time steps: the time epoch first.
std::pair<uint16_t, uint64_t> View::stamp() const {
    if (const auto* p = std::get_if<const Packet*>(&v)) return {(*p)->time_epoch(), (*p)->timestamp()};
    const auto& env = std::get<wire_format::RoutingFrameInfo>(v).envelope;
    return {env.time_epoch, env.timestamp_ms};
}

Endpoints View::endpoints() const {
    if (const auto* p = std::get_if<const Packet*>(&v)) return EndpointList::collected((*p)->endpoints());
    return std::get<wire_format::RoutingFrameInfo>(v).envelope.endpoints();
}

bool same_endpoints(Endpoints a, Endpoints b) {
    if (a.size() != b.size()) return false;
    return std::all_of(a.begin(), a.end(), [&](DataEndpoint endpoint) {
        return std::count(a.begin(), a.end(), endpoint) == std::count(b.begin(), b.end(), endpoint);
    });
}

std::optional<RouterSideId> RouterInner::latest_side() const {
    const uint8_t encoded = static_cast<uint8_t>(tx_policy_flags >> 1);
    if (encoded == 0) return std::nullopt;
    return static_cast<RouterSideId>(encoded - 1);
}

bool RouterInner::latest_data_eligible(const RouterItem& data, uint8_t priority) const {
    if (priority >= 200) {
        return false;
    }
    return with_view<bool>(data,
                           [&](const View& view) {
                               const DataType ty = view.ty();
                               if (is_internal_control_type(ty) || ty == DataType::P2P_MESSAGE ||
                                   is_managed_variable(ty.as_u32())) {
                                   return false;
                               }
                               const auto meta = config::try_get_message_meta(ty);
                               return meta.has_value() && meta->reliable == ReliableMode::None &&
                                      meta->element.message_type() == MessageClass::Data &&
                                      transport_priority(ty) < 200;
                           })
        .value_or(false);
}

bool RouterInner::latest_entry_eligible(const TxQueued& item) const {
    if (item.delivery_state != QueuedDelivery::Untracked || item.retry_after_ms != 0 || item.deferred_since_ms != 0 ||
        !item.ignore_local) {
        return false;
    }
    const auto* to_side = item.item.as_to_side();
    if (to_side == nullptr) {
        return false;
    }
    return latest_side() == std::optional<RouterSideId>(to_side->dst) &&
           latest_data_eligible(to_side->data, item.priority);
}

bool RouterInner::canonical_catalog_owner(const TxQueued& queued) const {
    const auto* to_side = queued.item.as_to_side();
    if (to_side == nullptr) return false;
    const Packet* packet = to_side->data.as_packet();
    if (packet == nullptr) return false;
    const auto& side_list = sides.get();
    if (to_side->dst >= side_list.size() || !side_list[to_side->dst].has_value()) {
        return false;
    }
    const RouterSide& side = *side_list[to_side->dst];
    return !side.opts.reliable_enabled &&
           side.opts.max_frame_bytes > side_transport::SIDE_TRANSPORT_CHUNK_OVERHEAD &&
           (side.tx_handler.as_packed() != nullptr || side.tx_handler.as_packed_with_priority() != nullptr) &&
           !packet->wire_shape().has_value() && packet->wire_target_senders().empty() &&
           Router::canonical_catalog_stream(*packet, side.opts.max_frame_bytes);
}

bool RouterInner::independently_streaming_catalog(const TxQueued& queued, uint64_t) const {
    return canonical_catalog_owner(queued);
}

void RouterInner::clear_canonical_turn_flags() {
    for (size_t i = 0; i < transmit_queue.len(); ++i) {
        transmit_queue.update_metadata(
            i, [](TxQueued& q) { q.disposable &= static_cast<uint8_t>(~(TX_CANONICAL_TURN | TX_LATEST_TURN)); });
    }
    for (auto& [side, transport] : side_transport) {
        (void)side;
        if (transport->tx_chunk_progress) {
            transport->tx_chunk_progress->clear_latest_owner();
        }
    }
}

uint8_t RouterInner::latest_dispatch_tag(const TxQueued& queued) const {
    const auto side = latest_side();
    if (!side) {
        return 0;
    }
    const auto* to_side = queued.item.as_to_side();
    if (to_side == nullptr || to_side->dst != *side) {
        return 0;
    }
    uint8_t kind = 0;
    if (latest_turn_phase == 3 && (queued.disposable & TX_CANONICAL_OWED) != 0 && canonical_catalog_owner(queued)) {
        kind = 1;
    } else if (latest_turn_phase == 4 && (queued.disposable & TX_LATEST_TURN) != 0) {
        kind = 2;
    }
    return kind == 0 ? 0 : static_cast<uint8_t>(static_cast<uint8_t>(*side) + 1);
}

bool RouterInner::canonical_cursor_available(const TxQueued& queued, uint64_t now_ms) const {
    const auto* to_side = queued.item.as_to_side();
    if (to_side == nullptr) return false;
    const Packet* packet = to_side->data.as_packet();
    if (packet == nullptr) return false;
    auto transport = side_transport.find(to_side->dst);
    if (transport == side_transport.end() || !transport->second->tx_chunk_progress) {
        return true;
    }
    const side_transport::SideTxProgress& progress = *transport->second->tx_chunk_progress;
    // Keep one of the existing cursors available for late fragmented reports
    // or protected control. Existing catalog cursors still resume.
    if (progress.available_slots(now_ms) >= 2) {
        return true;
    }
    const auto& side_list = sides.get();
    if (to_side->dst >= side_list.size() || !side_list[to_side->dst].has_value()) {
        return false;
    }
    const auto id = packet->scoped_packet_id();
    return id.is_ok() &&
           progress.has_live_key(
               side_transport::canonical_packet_progress_key(id.value(), side_list[to_side->dst]->opts.max_frame_bytes),
               now_ms);
}

std::optional<size_t> RouterInner::latest_turn_selection(bool fresh_allowed, uint64_t now_ms) {
    const auto latest = latest_side();
    if (!latest) return std::nullopt;
    const RouterSideId side = *latest;
    // Callback ownership is still outside the queue; a nested dispatcher
    // cannot transfer its reserved turn to a different owned item.
    if (latest_turn_phase >= 3) {
        return SIZE_MAX;
    }
    auto is_side = [&](const TxQueued& q) {
        const auto* to_side = q.item.as_to_side();
        return to_side != nullptr && to_side->dst == side;
    };
    auto position = [&](auto&& pred) -> std::optional<size_t> {
        size_t index = 0;
        for (const TxQueued& q : transmit_queue.iter()) {
            if (pred(q)) return index;
            ++index;
        }
        return std::nullopt;
    };
    // A report that has already entered encoding is one immutable history
    // owner, including every remaining fragment after partial admission.
    const auto owned_latest =
        position([&](const TxQueued& q) { return (q.disposable & TX_LATEST_TURN) != 0 && is_side(q); });
    bool latest_capacity_blocked = false;
    {
        auto transport = side_transport.find(side);
        if (transport != side_transport.end() && transport->second->tx_chunk_progress) {
            const auto& progress = *transport->second->tx_chunk_progress;
            latest_capacity_blocked = !progress.has_available_slot(now_ms) && !progress.has_live_latest_owner(now_ms);
        }
    }
    if (owned_latest && !latest_capacity_blocked) {
        return owned_latest;
    }
    // Retain a report waiting for its first cursor while live independent or
    // protected continuations make space available.
    const auto first = position([&](const TxQueued& q) { return is_side(q) && canonical_catalog_owner(q); });
    if (!first) {
        latest_turn_phase = 0;
        latest_turn_credit = 0;
        return std::nullopt;
    }
    if (latest_turn_credit > 0) {
        std::optional<size_t> fresh;
        size_t index = 0;
        for (const TxQueued& q : transmit_queue.iter()) {
            const auto* to_side = q.item.as_to_side();
            if (to_side != nullptr && std::optional<size_t>(index) != owned_latest && to_side->dst == side &&
                latest_data_eligible(to_side->data, q.priority) &&
                (fresh_allowed || (q.disposable & TX_HISTORY_OWNED) != 0)) {
                fresh = index;
                break;
            }
            ++index;
        }
        if (fresh) {
            return fresh;
        }
    }
    const auto first_ready = position([&](const TxQueued& q) {
        return is_side(q) && canonical_catalog_owner(q) && canonical_cursor_available(q, now_ms);
    });
    if (!first_ready) {
        // Every physical cursor belongs to other live work. Keep the new
        // owner queued; controls and non-managed continuations may proceed.
        return SIZE_MAX;
    }
    const auto owed = position([&](const TxQueued& q) {
        return is_side(q) && canonical_catalog_owner(q) && (q.disposable & TX_CANONICAL_OWED) != 0 &&
               canonical_cursor_available(q, now_ms);
    });
    size_t selected;
    if (owed) {
        selected = *owed;
    } else {
        const auto unserved = position([&](const TxQueued& q) {
            return is_side(q) && canonical_catalog_owner(q) && (q.disposable & TX_CANONICAL_SERVED) == 0 &&
                   canonical_cursor_available(q, now_ms);
        });
        if (unserved) {
            selected = *unserved;
        } else {
            for (size_t i = 0; i < transmit_queue.len(); ++i) {
                transmit_queue.update_metadata(
                    i, [](TxQueued& q) { q.disposable &= static_cast<uint8_t>(~TX_CANONICAL_SERVED); });
            }
            selected = *first_ready;
        }
    }
    transmit_queue.update_metadata(selected, [](TxQueued& q) { q.disposable |= TX_CANONICAL_OWED; });
    latest_turn_phase = 1;
    return selected;
}

// A refused/partial owner must finish before another fresh report can advance
// this side's encoding history. Controls and other sides bypass it.
std::optional<RouterSideId> RouterInner::latest_blocked_side(uint64_t now_ms) const {
    const auto latest = latest_side();
    if (!latest) return std::nullopt;
    const RouterSideId side = *latest;
    bool partial = false;
    {
        auto transport = side_transport.find(side);
        partial = transport != side_transport.end() && transport->second->tx_chunk_progress &&
                  transport->second->tx_chunk_progress->blocks_latest();
    }
    if (!partial) {
        for (const TxQueued& queued : transmit_queue.iter()) {
            const auto* to_side = queued.item.as_to_side();
            if ((queued.disposable & TX_HISTORY_OWNED) != 0 && to_side != nullptr && to_side->dst == side &&
                !independently_streaming_catalog(queued, now_ms)) {
                partial = true;
                break;
            }
        }
    }
    if (!partial) return std::nullopt;
    return side;
}

Result<bool> RouterInner::replace_latest_pending(TxQueued& incoming) {
    if (!latest_entry_eligible(incoming)) {
        return false;
    }
    const auto* incoming_side = incoming.item.as_to_side();
    if (incoming_side == nullptr) {
        return false;
    }
    const RouterSideId dst = incoming_side->dst;
    const RouterItem& new_data = incoming_side->data;
    // (index, new stamp compared with the old one: <0, 0, >0).
    std::optional<std::pair<size_t, int>> found;
    {
        size_t index = 0;
        for (const TxQueued& old : transmit_queue.iter()) {
            const size_t here = index++;
            if ((old.disposable & (TX_DISPOSABLE | TX_LATEST_PENDING)) != (TX_DISPOSABLE | TX_LATEST_PENDING) ||
                old.priority != incoming.priority || !latest_entry_eligible(old)) {
                continue;
            }
            const auto* old_side = old.item.as_to_side();
            if (old_side == nullptr || old_side->dst != dst) {
                continue;
            }
            const RouterItem& old_data = old_side->data;
            using Hit = std::optional<std::pair<size_t, int>>;
            auto outer = with_view<Hit>(new_data, [&](const View& new_view) -> Hit {
                auto inner = with_view<Hit>(old_data, [&](const View& old_view) -> Hit {
                    if (new_view.ty() == old_view.ty() && new_view.source() == old_view.source() &&
                        same_endpoints(new_view.endpoints(), old_view.endpoints())) {
                        const auto a = new_view.stamp();
                        const auto b = old_view.stamp();
                        return std::make_pair(here, a < b ? -1 : (b < a ? 1 : 0));
                    }
                    return std::nullopt;
                });
                return inner ? *inner : std::nullopt;
            });
            if (outer && *outer) {
                found = **outer;
                break;
            }
        }
    }
    if (!found) {
        return false;
    }
    const auto [index, order] = *found;
    if (order < 0) {
        return true;
    }
    // Fallible parking and both byte-budget checks precede replacement.
    // Failure preserves the old accepted sample and all control owners.
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(incoming.park_for_queue());
#endif
    const TxQueued* old_entry = transmit_queue.get(index);
    if (old_entry == nullptr) {
        return Err(TelemetryError::BadArg());
    }
    const size_t old_cost = old_entry->byte_cost();
    const size_t cost = incoming.byte_cost();
    if (sat_add(sat_sub(shared_queue_bytes_used(), old_cost), cost) > memory.max_queue_budget) {
        return Err(TelemetryError::Io("latest sample exceeds shared budget"));
    }
    SEDS_TRY(transmit_queue.update_admitted(index, cost, [&](TxQueued& old) { std::swap(old, incoming); }));
    return true;
}

Result<bool> Router::queue_latest_egress(RouterSideId side, std::optional<RouterSideId> src,
                                         const RouterItem& data) const {
    {
        auto st = state.lock();
        if (st->latest_side() != std::optional<RouterSideId>(side)) {
            return false;
        }
    }
    return enqueue_latest_egress(side, src, data);
}

Result<bool> Router::enqueue_latest_egress(RouterSideId side, std::optional<RouterSideId> src,
                                           const RouterItem& data) const {
    auto st = state.lock();
    if (st->latest_side() != std::optional<RouterSideId>(side)) {
        return false;
    }
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(data));
    if (!st->latest_data_eligible(data, priority)) {
        return false;
    }
    TxQueued queued;
    queued.disposable = TX_DISPOSABLE | TX_LATEST_PENDING;
    queued.item = RouterTxItem::ToSide{src, side, data};
    queued.ignore_local = true;
    queued.priority = priority;
    queued.delivery_state = QueuedDelivery::Untracked;
    queued.accepted_type = 0;
    queued.deferred_since_ms = 0;
    queued.retry_after_ms = 0;
    SEDS_TRY(st->push_transmit(std::move(queued)));
    return true;
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS
