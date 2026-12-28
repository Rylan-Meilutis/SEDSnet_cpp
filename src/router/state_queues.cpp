// Port of src/router/state_queues.rs: `RouterInner` discovery budget, ordered
// retries and RX/TX queue admission.
#include "router.hpp"

#include "../config.hpp"
#include "admission_fairness.hpp"
#include "message_meta.hpp"

namespace sedsnet::router {

size_t RouterInner::schema_growth_budget() const {
    // Queued packets are reclaimable. Existing reachability and active
    // reliable reassembly remain protected when admitting a new schema.
    const size_t protected_bytes =
        sat_add(sat_add(sat_add(recent_rx.max_bytes(), discovery_bytes_used()), reliable_rx_buffered_bytes()),
                codec_reserved_bytes);
    return sat_sub(memory.max_queue_budget, protected_bytes);
}

void RouterInner::cancel_managed_refresh_side(RouterSideId side) {
    for (auto& [ingress, route] : discovery_routes.get_mut()) {
        for (ManagedVariableSubscription& request : route.requested_network_variables) {
            if (ingress == side || request.upstream == side) request.refresh_pending = false;
        }
    }
    if (local_services) {
        bool cache_changed = false;
        for (auto& [ty, entry] : local_services->managed_variable_latest) {
            if (entry->upstream && *entry->upstream - 1 == side) {
                entry->upstream.reset();
                cache_changed = true;
            }
        }
        if (cache_changed) local_services->note_managed_cache();
    }
}

Result<void> RouterInner::commit_discovery_route(RouterSideId side, DiscoverySideState route) {
    const DiscoverySideState* current = discovery_routes.find(side);
    const size_t previous = current != nullptr ? discovery_route_byte_cost(side, *current) : 0;
    const size_t incoming = discovery_route_byte_cost(side, route);
    const size_t growth = sat_sub(incoming, previous);
    SEDS_TRY(make_shared_queue_room(growth, 255, nullptr));
    discovery_routes.get_mut().insert_or_assign(side, std::move(route));
    return Ok();
}

void RouterInner::fit_discovery_budget() {
    while (shared_queue_bytes_used() > memory.max_queue_budget) {
        if (reclaim_codec_metadata()) continue;

        // Discovery growth must discard queued work before reachability.
        // Evicting a whole side here forgets every downstream command route.
        if (auto victim = lower_priority_shared_queue(255)) {
            if (pop_shared_queue_item(*victim)) continue;
        }
        // Live routes are protected. Growth is admitted transactionally;
        // external registry/config changes cannot justify erasing routes.
        break;
    }
}

std::optional<DataType> RouterInner::reliable_original_type(const TxQueued& item) {
    if (item.item.as_broadcast() == nullptr) return std::nullopt;
    const DataType ty(item.accepted_type);
    if (item.delivery_state != QueuedDelivery::Untracked) return ty;
    return std::nullopt;
}

std::optional<DataType> RouterInner::ordered_original_type(const TxQueued& item) {
    if (local_ordered_side(item)) return DataType(item.accepted_type);
    if (item.item.as_broadcast() == nullptr) return std::nullopt;
    switch (item.delivery_state) {
        case QueuedDelivery::Ordered:
        case QueuedDelivery::OrderedTail:
        case QueuedDelivery::DeferredOrdered:
        case QueuedDelivery::ClaimedOrdered:
            return DataType(item.accepted_type);
        default:
            return std::nullopt;
    }
}

std::optional<std::tuple<RouterSideId, uint32_t, uint32_t>> RouterInner::ordered_side_retry(const TxQueued& item) {
    const RouterTxItem::ToSide* to_side = item.item.as_to_side();
    if (to_side != nullptr && !to_side->src.has_value() && (item.disposable & TX_E2E_CHILD) == 0 &&
        item.delivery_state == QueuedDelivery::Untracked && item.deferred_since_ms != 0) {
        return std::make_tuple(to_side->dst, item.accepted_type, static_cast<uint32_t>(item.deferred_since_ms));
    }
    return std::nullopt;
}

bool RouterInner::ordered_side_retry_waits(const VecDeque<TxQueued>& queue, const TxQueued& item) {
    const auto retry = ordered_side_retry(item);
    if (!retry) return false;
    const auto [side, ty, order] = *retry;
    for (const TxQueued& queued : queue) {
        if (const auto other = ordered_side_retry(queued)) {
            const auto [s, t, o] = *other;
            if (s == side && t == ty && static_cast<int32_t>(o - order) < 0) return true;
        }
    }
    return false;
}

bool RouterInner::ordered_side_retry_queued(RouterSideId side, uint32_t ty) const {
    for (const TxQueued& queued : transmit_queue.iter()) {
        if (const auto retry = ordered_side_retry(queued)) {
            if (std::get<0>(*retry) == side && std::get<1>(*retry) == ty) return true;
        }
    }
    return false;
}

std::optional<RouterRxItem> RouterInner::pop_received_fair() {
    return received_queue.pop_front_bulk_fair(rx_priority_burst, MAX_PRIORITY_BURST,
                                              [](const RouterRxItem& item) { return item.priority; });
}

Result<void> RouterInner::push_received(RouterRxItem item) {
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
    // A full queue must pick a victim for this admission: classify each
    // queued item once (kept in its tag lane) instead of re-parsing every
    // queued frame for every admission while the queue stays full.
    const uint32_t generation = config::schema_generation();
    if (received_queue.needs_victim_for(item.byte_cost())) {
        (void)received_queue.tag_items(generation, true, [](const RouterRxItem& queued) { return rx_fair_tag(queued); });
    }
    // During a saturation episode the item is classified once, here: the
    // class serves this admission's victim choice and becomes its tag.
    std::optional<std::pair<uint32_t, queue::ItemTag>> hint;
    if (received_queue.tagging()) hint = std::make_pair(generation, rx_fair_tag(item));
    std::optional<std::optional<uint32_t>> hint_owner;
    if (hint) hint_owner = hint->second.owner();
    SEDS_TRY(make_shared_queue_room_classified(item.byte_cost(), item.priority, &item.data, hint_owner));
    if (hint) received_queue.set_tag_hint(hint->first, hint->second);
    std::optional<uint32_t> fair_victim;
    Result<void> result = received_queue.push_back_prioritized_select(
        std::move(item), [](const RouterRxItem& queued) { return queued.priority; },
        [&](const BoundedDeque<RouterRxItem>& queue, const RouterRxItem& incoming) -> std::optional<size_t> {
            if (hint) {
                if (auto tags = queue.current_tags(generation)) {
                    return admission_fairness::queue_victim_tagged(*tags, hint->second, fair_victim);
                }
            }
            return admission_fairness::queue_victim(
                queue, incoming, [](const RouterRxItem& i) { return fair_bulk_owner(i.data, i.priority); },
                [](const RouterRxItem& i) { return i.priority; },
                [](const RouterRxItem& i) { return bulk_stream(i.data); }, fair_victim);
        },
        [](RouterRxItem&&) {});
    received_queue.clear_tag_hint();
    return result;
#else
    SEDS_TRY(make_shared_queue_room(item.byte_cost(), item.priority, &item.data));
    return received_queue.push_back_prioritized(std::move(item), [](const RouterRxItem& queued) { return queued.priority; });
#endif
}

Result<void> RouterInner::push_transmit(TxQueued item) { return push_transmit_classified(std::move(item), std::nullopt); }

Result<void> RouterInner::push_transmit_classified(TxQueued item, std::optional<bool> disposable) {
    const bool child = (item.disposable & TX_E2E_CHILD) != 0;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    uint8_t turn_flags = 0;
    if (!child && item.delivery_state == QueuedDelivery::Untracked && canonical_catalog_owner(item)) {
        turn_flags = item.disposable & TX_CANONICAL_TURN;
    } else if (!child && item.delivery_state == QueuedDelivery::Untracked) {
        const auto* to_side = item.item.as_to_side();
        if (to_side != nullptr && latest_side() == std::optional<RouterSideId>(to_side->dst)) {
            turn_flags = item.disposable & TX_LATEST_TURN;
        }
    }
#endif
#if SEDSNET_FEATURE_STD
    const uint8_t retry_origin = item.disposable & TX_E2E_RETRY;
#endif
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if ((item.disposable & TX_LATEST_PENDING) != 0 && !latest_entry_eligible(item)) {
        item.disposable &= static_cast<uint8_t>(~TX_LATEST_PENDING);
    }
#endif
    if (auto* broadcast = item.item.as_broadcast()) {
        prepare_codec_queue_owner(std::nullopt, broadcast->data);
    } else if (auto* to_side = item.item.as_to_side()) {
        prepare_codec_queue_owner(to_side->dst, to_side->data);
    }
    const RouterItem* type_source = nullptr;
    if (const auto* broadcast = item.item.as_broadcast()) {
        type_source = &broadcast->data;
    }
#if SEDSNET_FEATURE_STD
    // This cache does not grant application acceptance: ToSide stays
    // Untracked. Preserve explicit validated producer metadata (ACKs).
    else if (const auto* to_side = item.item.as_to_side(); to_side != nullptr && item.accepted_type == 0) {
        type_source = &to_side->data;
    }
#endif
    if (type_source != nullptr) {
        if (const Packet* packet = type_source->as_packet()) {
            item.accepted_type = packet->data_type().as_u32();
        } else {
            auto ty = shared_bytes::with_slice(*type_source->as_packed(), [](std::span<const uint8_t> view) {
                return wire_format::scheduling_type(view);
            });
            item.accepted_type = (ty.is_ok() && ty.value().has_value()) ? ty.value()->as_u32() : 0;
        }
    }
    if (item.delivery_state == QueuedDelivery::Untracked && item.item.as_broadcast() != nullptr) {
        switch (reliable_mode(DataType(item.accepted_type))) {
            case ReliableMode::Ordered:
                item.delivery_state = QueuedDelivery::Ordered;
                break;
            case ReliableMode::Unordered:
                item.delivery_state = QueuedDelivery::Unordered;
                break;
            case ReliableMode::None:
                item.delivery_state = QueuedDelivery::Untracked;
                break;
        }
    }
    // A partial schema merge may raise priority while an Ordered stream is
    // queued. Preserve its original service band until its tail drains.
    if (item.delivery_state == QueuedDelivery::Ordered || item.delivery_state == QueuedDelivery::DeferredOrdered) {
        for (const TxQueued& queued : transmit_queue.iter()) {
            if (ordered_original_type(queued).has_value() && queued.accepted_type == item.accepted_type) {
                item.priority = queued.priority;
                item.delivery_state = QueuedDelivery::OrderedTail;
                break;
            }
        }
    }
#if !SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (item.delivery_state != QueuedDelivery::Untracked) {
        item.disposable = 0;
    } else {
        item.disposable = static_cast<uint8_t>(disposable ? *disposable : classify_transmit_disposable(item));
    }
#else
    {
        const auto* to_side = item.item.as_to_side();
        const bool history_owned =
            (item.disposable & TX_HISTORY_OWNED) != 0 ||
            (item.retry_after_ms != 0 && to_side != nullptr &&
             latest_side() == std::optional<RouterSideId>(to_side->dst));
        if (history_owned) {
            item.disposable = TX_HISTORY_OWNED;
        } else if (item.delivery_state != QueuedDelivery::Untracked) {
            item.disposable = 0;
        } else {
            item.disposable =
                static_cast<uint8_t>(static_cast<uint8_t>(disposable ? *disposable : classify_transmit_disposable(item)) |
                                     (item.disposable & TX_LATEST_PENDING));
        }
        item.disposable |= turn_flags;
        if ((item.disposable & TX_LATEST_PENDING) != 0) {
            SEDS_TRY_ASSIGN(const bool replaced, replace_latest_pending(item));
            if (replaced) return Ok();
        }
    }
#endif
    if (child) {
        item.disposable = static_cast<uint8_t>((item.disposable & ~TX_DISPOSABLE) | TX_E2E_CHILD);
#if SEDSNET_FEATURE_STD
        item.disposable |= retry_origin;
#endif
    }
    const bool ordered_retry =
        ordered_original_type(item).has_value() && item.delivery_state == QueuedDelivery::DeferredOrdered;
    const std::optional<ReplayMarkerKey> replay = item.item.replay_marker_key();
    // Admission, eviction and the reservation change share this state lock.
    // An acknowledged/orphan marker has no payload left to retransmit.
    if (replay) {
        const std::optional<bool> queued = replay_is_queued(*replay);
        if (!queued || *queued) return Ok();
    }
    if (const auto* to_side = item.item.as_to_side()) {
        const RouterSideId dst = to_side->dst;
        // A new timestamp for the same catalog must not replace the queued
        // packet: a chunked side may already have sent its prefix.
        if (const Packet* incoming = to_side->data.as_packet()) {
            for (const TxQueued& queued : transmit_queue.iter()) {
                const auto* queued_side = queued.item.as_to_side();
                if (queued_side == nullptr || queued_side->dst != dst) continue;
                const Packet* existing = queued_side->data.as_packet();
                if (existing != nullptr && discovery::same_schema_snapshot(*existing, *incoming)) return Ok();
            }
        }
        std::optional<std::pair<DataType, std::string>> incoming;
        if (const Packet* pkt = to_side->data.as_packet(); pkt != nullptr && discovery::is_discovery_type(pkt->data_type())) {
            incoming = std::make_pair(pkt->data_type(), std::string(pkt->sender()));
        }
        if (incoming) {
            const DataType incoming_ty = incoming->first;
            const std::string& incoming_sender = incoming->second;
            retain_transmit([&](const TxQueued& queued) -> bool {
                const auto* queued_side = queued.item.as_to_side();
                if (queued_side == nullptr) return true;
                bool same_snapshot = false;
                if (const Packet* pkt = queued_side->data.as_packet()) {
                    same_snapshot = pkt->data_type() == incoming_ty && pkt->sender() == incoming_sender;
                }
                return queued_side->dst != dst || !same_snapshot;
            });
        }
    }
    SEDS_TRY(make_shared_queue_room(item.byte_cost(), item.priority, item.item.data()));
    Result<void> result = Ok();
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
    // A full queue must pick a victim: classify each queued item once (kept
    // in its tag lane) instead of re-parsing every queued frame for every
    // admission while the queue stays full.
    const uint32_t generation = config::schema_generation();
    std::optional<queue::ItemTag> incoming_tag;
    if (transmit_queue.needs_victim_for(item.byte_cost()) &&
        transmit_queue.tag_items(generation, true, [](const TxQueued& queued) { return tx_fair_tag(queued); })) {
        const queue::ItemTag tag = tx_fair_tag(item);
        transmit_queue.set_tag_hint(generation, tag);
        incoming_tag = tag;
    }
    {
        std::optional<uint32_t> fair_victim;
        result = transmit_queue.push_back_prioritized_select(
            std::move(item), [](const TxQueued& queued) { return queued.priority; },
            [&](const BoundedDeque<TxQueued>& queue, const TxQueued& incoming) -> std::optional<size_t> {
                if (tx_bulk_owner(incoming).has_value()) {
                    if (incoming_tag) {
                        if (auto tags = queue.current_tags(generation)) {
                            return admission_fairness::queue_victim_tagged(*tags, *incoming_tag, fair_victim);
                        }
                    }
                    return admission_fairness::queue_victim(
                        queue, incoming, [](const TxQueued& i) { return tx_bulk_owner(i); },
                        [](const TxQueued& i) { return i.priority; },
                        [](const TxQueued& i) { return tx_bulk_stream(i); }, fair_victim);
                }
                return transmit_eviction_candidate(queue);
            },
            [&](TxQueued&& evicted) {
                schema_response_owner_lost(discovery_side_throttle, schema_response_owner(evicted.item));
                if (auto key = evicted.item.replay_marker_key()) {
                    set_replay_queued(reliable_tx, end_to_end_reliable_tx, *key, false);
                }
            });
    }
    if (incoming_tag) transmit_queue.clear_tag_hint();
#else
    result = transmit_queue.push_back_prioritized_select(
        std::move(item), [](const TxQueued& queued) { return queued.priority; },
        [](const BoundedDeque<TxQueued>& queue, const TxQueued&) { return transmit_eviction_candidate(queue); },
        [&](TxQueued&& evicted) {
            schema_response_owner_lost(discovery_side_throttle, schema_response_owner(evicted.item));
            if (auto key = evicted.item.replay_marker_key()) {
                set_replay_queued(reliable_tx, end_to_end_reliable_tx, *key, false);
            }
        });
#endif
    if (result.is_ok() && ordered_retry) tx_policy_flags |= 1;
    if (result.is_ok() && replay) set_replay_queued(reliable_tx, end_to_end_reliable_tx, *replay, true);
    return result;
}

void RouterInner::forget_rx_id(uint64_t id) {
    recent_rx.remove_value(id);
    size_t i = 0;
    while (i < e2e_rx_seen.len()) {
        if (e2e_rx_seen[i].first == id) {
            (void)e2e_rx_seen.remove(i);
        } else {
            i += 1;
        }
    }
    for (auto& [ty, ids] : ordered_rx_last) {
        for (uint64_t& slot : ids) {
            if (slot == id) slot = 0;
        }
    }
}

Result<void> RouterInner::push_recent_rx(uint64_t id) {
    while (recent_rx.len() >= memory.max_recent_rx_ids) (void)recent_rx.pop_front();
    SEDS_TRY(make_shared_queue_room(0, 0, nullptr));
    return recent_rx.push_back(id);
}

Result<void> RouterInner::buffer_reliable_rx(RouterSideId side, DataType ty, uint32_t seq, SharedBytes bytes) {
    const auto key = Router::reliable_key(side, ty);
    if (auto it = reliable_rx.find(key); it != reliable_rx.end() && it->second.buffered.count(seq) != 0) {
        return Ok();
    }
    const size_t cost = rust_size::SHARED_BYTES + bytes.len();
    SEDS_TRY(make_shared_queue_room(cost, transport_priority(ty), nullptr));
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(bytes.park_for_queue());
#endif
    auto [it, inserted] = reliable_rx.try_emplace(key);
    ReliableRxState& rx_state = it->second;
    if (inserted) {
        rx_state.expected_seq = 1;
        rx_state.control_mode = ControlRxMode::HopWindow;
        rx_state.control_token = 0;
    }
    if (rx_state.buffered.size() >= config::runtime_reliable_max_pending()) {
        if (!rx_state.buffered.empty()) rx_state.buffered.erase(rx_state.buffered.begin());
    }
    rx_state.buffered.insert_or_assign(seq, std::move(bytes));
    return Ok();
}

}  // namespace sedsnet::router
