// Port of src/router/state_fairness.rs: `RouterInner` codec queue owners,
// replay markers and fair bulk-victim selection. (Upstream's `#[cfg(test)]`
// cross-checks of the kept bulk summaries are test-only and not part of the
// library; its `fair_tag_test_switch` is honoured in SEDSNET_TEST_HOOKS
// builds.)
#include "small_map.hpp"
#include "router.hpp"

#include "admission_fairness.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

bool RouterInner::is_managed_variable(uint32_t ty) const {
    return local_services && local_services->managed_variable_types.contains(ty);
}

size_t RouterInner::local_cache_bytes() const {
    size_t total = 0;
    if (local_services) {
        for (const auto& [ty, entry] : local_services->managed_variable_latest) total += entry->packet.byte_cost();
    }
    return total;
}

std::pair<size_t, size_t> RouterInner::replay_counters() const {
    size_t n = 0;
    size_t bytes = 0;
    for (const TxQueued& q : transmit_queue.iter()) {
        if (q.item.replay_marker_key().has_value()) {
            n += 1;
            bytes = sat_add(bytes, q.byte_cost());
        }
    }
    return {n, bytes};
}

size_t RouterInner::local_cache_len() const {
    return local_services ? local_services->managed_variable_latest.size() : 0;
}

bool RouterInner::reclaim_codec_metadata() {
    for (auto& [side, transport] : side_transport) {
        if (transport->payload_codec.evict_for_budget(discovery::DISCOVERY_ROUTE_TTL_MS)) return true;
    }
    return false;
}

void RouterInner::prepare_codec_queue_owner(std::optional<size_t> side, RouterItem& data) {
    // Prepare required plaintext before publishing its queue owner. The state
    // lock prevents another producer taking the checked expanded byte credit.
    SharedBytes* bytes = data.as_packed();
    if (bytes == nullptr) return;
    const std::span<const uint8_t> view(*bytes);
    if (view.empty() || (view[0] & 0x11) != 1) return;
    bool capable = false;
    if (side) {
        auto it = side_transport.find(*side);
        capable = it != side_transport.end() && it->second->payload_codec.retention_can_stay_compressed();
    }
    if (capable) return;
    auto required = wire_format::decoded_frame_upper_bound(view);
    if (required.is_err()) return;
    const size_t used = shared_queue_bytes_used();
    if (required.value() > SIZE_MAX - used) return;
    const size_t with_payload = used + required.value();
    const size_t metadata = rust_size::SHARED_BYTES + sizeof(bool) + sizeof(uint8_t) + sizeof(uint64_t);
    if (metadata > SIZE_MAX - with_payload || with_payload + metadata > memory.max_queue_budget) return;
    auto raw = wire_format::payload_encoding_for_retention(view, memory.max_queue_budget);
    if (raw.is_ok() && raw.value().has_value()) {
        *bytes = shared_bytes::convert<SharedBytes>(std::move(*raw.value()));
    }
}

std::optional<std::pair<RouterSideId, uint64_t>> RouterInner::schema_response_owner(const RouterTxItem& item) {
    const auto* to_side = item.as_to_side();
    if (to_side == nullptr) return std::nullopt;
    auto ty = Router::item_data_type(to_side->data);
    if (ty.is_ok() && ty.value() == DataType::DISCOVERY_SCHEMA) {
        return std::make_pair(to_side->dst, Router::get_hash(to_side->data));
    }
    return std::nullopt;
}

void RouterInner::schema_response_owner_lost(OrdMap<RouterSideId, DiscoverySideThrottleState>& responses,
                                             std::optional<std::pair<RouterSideId, uint64_t>> owner) {
    if (!owner) return;
    auto it = responses.find(owner->first);
    if (it == responses.end()) return;
    DiscoverySideThrottleState& response = it->second;
    if (response.schema_response_active() && response.schema_response_phase == SchemaResponsePhase::Owned &&
        response.schema_response_packet_id == owner->second) {
        // The route prefix was accepted for this generation. Quota loss may
        // restart its self-describing catalog without replaying that prefix.
        response.schema_response_packet_id = 0;
        response.set_schema_response_started(false);
        response.schema_response_phase = SchemaResponsePhase::CatalogWaiting;
    }
}

void RouterInner::retain_transmit(DynFnMut<bool(const TxQueued&)> keep) {
    transmit_queue.retain_observed([&](const TxQueued& item) { return keep(item); },
                                   [&](TxQueued&& evicted) {
                                       schema_response_owner_lost(discovery_side_throttle,
                                                                  schema_response_owner(evicted.item));
                                       if (auto key = evicted.item.replay_marker_key()) {
                                           set_replay_queued(reliable_tx, end_to_end_reliable_tx, *key, false);
                                       }
                                   });
}

std::optional<size_t> RouterInner::claim_index(uint32_t token) const {
    size_t index = 0;
    for (const TxQueued& item : transmit_queue.iter()) {
        const bool claimed = item.delivery_state == QueuedDelivery::ClaimedOrdered ||
                             item.delivery_state == QueuedDelivery::ClaimedUnordered ||
                             item.delivery_state == QueuedDelivery::ClaimedLocalOrderedSide ||
                             item.delivery_state == QueuedDelivery::ClaimedAnchoredLocalOrderedSide;
        if (claimed) {
            bool matches = false;
            if ((item.disposable & TX_E2E_CHILD) != 0) {
                const auto* to_side = item.item.as_to_side();
                matches = to_side != nullptr && to_side->src.has_value() && *to_side->src == static_cast<size_t>(token);
            } else {
                matches = item.deferred_since_ms == static_cast<uint64_t>(token);
            }
            if (matches) return index;
        }
        index += 1;
    }
    return std::nullopt;
}

void RouterInner::wake_unroutable_parked() {
    // Routing state changed: make every parked unroutable original eligible
    // now, so a newly learned route or side is used immediately.
    if (!std::exchange(unroutable_parked, false)) return;
    for (size_t index = 0; index < transmit_queue.len(); ++index) {
        const TxQueued* item = transmit_queue.get(index);
        const bool parked = item != nullptr &&
                            (item->delivery_state == QueuedDelivery::DeferredOrdered ||
                             item->delivery_state == QueuedDelivery::DeferredUnordered) &&
                            item->retry_after_ms > 1;
        if (parked) {
            // Deferred rows keep a non-zero `deferred_since_ms`; a retry
            // deadline of 1 is always due and stays distinct from 0.
            transmit_queue.update_metadata(index, [](TxQueued& row) { row.retry_after_ms = 1; });
        }
    }
}

void RouterInner::refresh_retry_hint() {
    bool pending = false;
    for (const TxQueued& item : transmit_queue.iter()) {
        switch (item.delivery_state) {
            case QueuedDelivery::ClaimedOrdered:
            case QueuedDelivery::ClaimedUnordered:
            case QueuedDelivery::DeferredOrdered:
            case QueuedDelivery::ClaimedLocalOrderedSide:
            case QueuedDelivery::ClaimedAnchoredLocalOrderedSide:
            case QueuedDelivery::DeferredLocalOrderedSide:
                pending = true;
                break;
            default:
                break;
        }
        if (pending) break;
    }
    tx_policy_flags = static_cast<uint8_t>((tx_policy_flags & ~1u) | static_cast<uint8_t>(pending));
}

void RouterInner::cancel_accepted_type(uint32_t ty) {
    retain_transmit([&](const TxQueued& item) {
        return !(item.accepted_type == ty && (item.item.as_broadcast() != nullptr || local_ordered_side(item)));
    });
}

std::optional<bool> RouterInner::replay_is_queued(ReplayMarkerKey key) const {
    if (key.kind == ReplayMarkerKey::Kind::EndToEnd) {
        auto it = end_to_end_reliable_tx.find(key.packet_id);
        if (it == end_to_end_reliable_tx.end()) return std::nullopt;
        return it->second->queued;
    }
    auto it = reliable_tx.find(std::make_pair(key.side, key.ty.as_u32()));
    if (it == reliable_tx.end()) return std::nullopt;
    auto sent = it->second.sent.find(key.seq);
    if (sent == it->second.sent.end()) return std::nullopt;
    return sent->second.queued;
}

void RouterInner::set_replay_queued(OrdMap<std::pair<RouterSideId, uint32_t>, ReliableTxState>& hop,
                                    OrdMap<uint64_t, std::unique_ptr<EndToEndReliableSent>>& end,
                                    ReplayMarkerKey key, bool queued) {
    if (key.kind == ReplayMarkerKey::Kind::EndToEnd) {
        auto it = end.find(key.packet_id);
        if (it != end.end()) it->second->queued = queued;
        return;
    }
    auto it = hop.find(std::make_pair(key.side, key.ty.as_u32()));
    if (it == hop.end()) return;
    auto sent = it->second.sent.find(key.seq);
    if (sent != it->second.sent.end()) sent->second.queued = queued;
}

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
std::optional<uint32_t> RouterInner::fair_bulk_owner(const RouterItem& data, uint8_t priority) {
    if (const Packet* packet = data.as_packet()) return admission_fairness::packet_owner(*packet, priority);
    auto owner = shared_bytes::with_slice(*data.as_packed(), [&](std::span<const uint8_t> view) {
        return admission_fairness::packed_owner(view, priority);
    });
    return owner.is_ok() ? owner.value() : std::nullopt;
}

std::optional<uint32_t> RouterInner::tx_bulk_owner(const TxQueued& item) {
    if ((item.disposable & TX_E2E_CHILD) != 0) return std::nullopt;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if ((item.disposable & TX_HISTORY_OWNED) != 0) return std::nullopt;
#endif
    if (const RouterItem* data = item.item.data()) return fair_bulk_owner(*data, item.priority);
    return std::nullopt;
}

std::optional<uint32_t> RouterInner::bulk_stream(const RouterItem& data) {
    if (const Packet* packet = data.as_packet()) return packet->data_type().as_u32();
    auto stream = shared_bytes::with_slice(*data.as_packed(), [](std::span<const uint8_t> view) {
        const std::optional<DataType> ty = wire_format::scheduling_type(view);
        return ty ? std::optional<uint32_t>(ty->as_u32()) : std::nullopt;
    });
    return stream.is_ok() ? stream.value() : std::nullopt;
}

std::optional<uint32_t> RouterInner::tx_bulk_stream(const TxQueued& item) {
    if (const RouterItem* data = item.item.data()) return bulk_stream(*data);
    return std::nullopt;
}

queue::ItemTag RouterInner::rx_fair_tag(const RouterRxItem& item) {
    const std::optional<uint32_t> owner = fair_bulk_owner(item.data, item.priority);
    return queue::ItemTag::make(owner, owner ? bulk_stream(item.data) : std::nullopt, item.priority, item.byte_cost());
}

queue::ItemTag RouterInner::tx_fair_tag(const TxQueued& item) {
    const std::optional<uint32_t> owner = tx_bulk_owner(item);
    return queue::ItemTag::make(owner, owner ? tx_bulk_stream(item) : std::nullopt, item.priority, item.byte_cost());
}

bool RouterInner::tag_fair_queues(bool allocate) {
    // Classify both queues' items for victim selection, each item once per
    // schema generation. `false`: a tag lane is unavailable and callers
    // classify directly.
    const uint32_t generation = config::schema_generation();
    return received_queue.tag_items(generation, allocate, [](const RouterRxItem& item) { return rx_fair_tag(item); }) &&
           transmit_queue.tag_items(generation, allocate, [](const TxQueued& item) { return tx_fair_tag(item); });
}

admission_fairness::Loads RouterInner::bulk_loads(uint8_t priority) { return bulk_loads_with(priority, true); }

admission_fairness::Loads RouterInner::bulk_loads_with(uint8_t priority, bool allocate) {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (fair_tag_test_switch::disabled()) return bulk_loads_untagged(priority);
#endif
    if (!tag_fair_queues(allocate)) return bulk_loads_untagged(priority);
    admission_fairness::Loads loads;
    const auto [rx_front, rx_back] = received_queue.tags();
    const auto [tx_front, tx_back] = transmit_queue.tags();
    for (const auto run : {rx_front, rx_back, tx_front, tx_back}) {
        for (const queue::ItemTag& tag : run) {
            if (tag.priority() <= priority) {
                if (auto owner = tag.owner()) loads.record(*owner, tag.cost());
            }
        }
    }
    return loads;
}

std::pair<std::optional<uint32_t>, std::optional<QueueSummaries>> RouterInner::bulk_scan_victim(
    uint8_t priority, std::optional<uint32_t> incoming) {
    admission_fairness::Loads loads;
    std::optional<QueueSummaries> summaries = bulk_loads_scan(priority, loads);
    return {loads.queue_victim(incoming), summaries};
}

std::optional<QueueSummaries> RouterInner::bulk_loads_scan(uint8_t priority, admission_fairness::Loads& loads) {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (fair_tag_test_switch::disabled()) {
        bulk_loads_untagged_into(priority, loads);
        return std::nullopt;
    }
#endif
    if (!tag_fair_queues(true)) {
        bulk_loads_untagged_into(priority, loads);
        return std::nullopt;
    }
    if (auto rx = received_queue.summary(priority)) {
        if (auto tx = transmit_queue.summary(priority)) {
            const QueueSummaries summaries = {*rx, *tx};
            summary_loads(summaries, loads);
            return summaries;
        }
    }
    const auto [rx_front, rx_back] = received_queue.tags();
    const auto [tx_front, tx_back] = transmit_queue.tags();
    auto scanned = scan_bulk_loads({rx_front, rx_back, tx_front, tx_back}, priority, loads);
    std::optional<queue::BulkSummary> rx = scanned[0];
    std::optional<queue::BulkSummary> tx = scanned[1];
    received_queue.set_summary(rx);
    transmit_queue.set_summary(tx);
    if (rx && tx) {
        const std::span<const queue::ItemTag> none;
        auto rx_found = rx->best(none);
        auto tx_found = tx->best(none);
        const std::optional<std::pair<size_t, uint8_t>> rx_best = rx_found ? *rx_found : std::nullopt;
        const std::optional<std::pair<size_t, uint8_t>> tx_best = tx_found ? *tx_found : std::nullopt;
        return QueueSummaries{std::make_pair(*rx, rx_best), std::make_pair(*tx, tx_best)};
    }
    return std::nullopt;
}

std::optional<std::optional<uint32_t>> RouterInner::single_owner_stream(const BulkVictimScan& scan,
                                                                        std::optional<uint32_t> incoming_stream) {
    if (!scan.one_stream) return std::nullopt;
    const std::optional<uint32_t> first = scan.first_stream ? *scan.first_stream : std::nullopt;
    // `Loads::queue_victim`: a repeated stream, else the incoming one.
    if (first && (scan.count > 1 || incoming_stream == first)) return std::optional<std::optional<uint32_t>>(first);
    return std::optional<std::optional<uint32_t>>(std::optional<uint32_t>());
}

bool RouterInner::remove_bulk_victim(std::optional<std::pair<RouterQueueKind, size_t>> selected) {
    if (!selected) return false;
    if (selected->first == RouterQueueKind::Received) return received_queue.remove_pos(selected->second).has_value();
    return transmit_queue.remove_pos(selected->second).has_value();
}

admission_fairness::Loads RouterInner::bulk_loads_untagged(uint8_t priority) const {
    admission_fairness::Loads loads;
    bulk_loads_untagged_into(priority, loads);
    return loads;
}

void RouterInner::bulk_loads_untagged_into(uint8_t priority, admission_fairness::Loads& loads) const {
    for (const RouterRxItem& item : received_queue.iter()) {
        if (item.priority <= priority) {
            if (auto owner = fair_bulk_owner(item.data, item.priority)) loads.record(*owner, item.byte_cost());
        }
    }
    for (const TxQueued& item : transmit_queue.iter()) {
        if (item.priority <= priority) {
            if (auto owner = tx_bulk_owner(item)) loads.record(*owner, item.byte_cost());
        }
    }
}

std::optional<uint32_t> RouterInner::competing_bulk_owner(uint32_t incoming, uint8_t priority) {
    // Heap-pressure reclamation: see `tag_fair_queues`.
    return bulk_loads_with(priority, false).dominant_other(incoming);
}

bool RouterInner::reclaim_bulk_from(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream) {
    return reclaim_bulk_from_with(owner, priority, incoming_stream, true);
}

bool RouterInner::reclaim_bulk_from_with(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream,
                                         bool allocate) {
    const auto selected = bulk_victim_with(owner, priority, incoming_stream, allocate);
    return remove_bulk_victim(selected);
}

std::optional<std::pair<RouterQueueKind, size_t>> RouterInner::bulk_victim(uint32_t owner, uint8_t priority,
                                                                           std::optional<uint32_t> incoming_stream) {
    return bulk_victim_with(owner, priority, incoming_stream, true);
}

std::optional<std::pair<RouterQueueKind, size_t>> RouterInner::bulk_victim_with(
    uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream, bool allocate) {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (fair_tag_test_switch::disabled()) return bulk_victim_untagged(owner, priority, incoming_stream);
#endif
    if (!tag_fair_queues(allocate)) return bulk_victim_untagged(owner, priority, incoming_stream);
    return bulk_victim_tagged(owner, priority, incoming_stream);
}

std::optional<std::pair<RouterQueueKind, size_t>> RouterInner::bulk_victim_tagged(
    uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream) const {
    // One pass records each stream's load and, per queue, the position of
    // its lowest-priority, oldest item (and the same over all streams for
    // when no stream yields).
    admission_fairness::Loads streams;
    BulkVictimScan best;
    const std::array<queue::BoundedDeque<RouterRxItem>::TagRuns, 2> lanes = {received_queue.tags(),
                                                                             transmit_queue.tags()};
    for (size_t q = 0; q < lanes.size(); ++q) {
        size_t index = 0;
        for (const auto run : {lanes[q].first, lanes[q].second}) {
            for (const queue::ItemTag& tag : run) {
                if (!(tag.priority() > priority || tag.owner() != std::optional<uint32_t>(owner))) {
                    const std::optional<uint32_t> stream = tag.stream();
                    if (stream) streams.record(*stream, tag.cost());
                    best.note(q, stream, tag.priority(), index);
                }
                index += 1;
            }
        }
    }
    const std::optional<uint32_t> stream = streams.queue_victim(incoming_stream);
    std::array<std::optional<std::pair<size_t, uint8_t>>, 2> found{};
    if (auto positions = best.positions(stream)) {
        found = *positions;
    } else {
        // Several streams: a second pass over the selected one.
        for (size_t q = 0; q < lanes.size(); ++q) {
            size_t index = 0;
            for (const auto run : {lanes[q].first, lanes[q].second}) {
                for (const queue::ItemTag& tag : run) {
                    if (tag.priority() <= priority && tag.owner() == std::optional<uint32_t>(owner) &&
                        (!stream || tag.stream() == stream)) {
                        BulkVictimScan::better(found[q], index, tag.priority());
                    }
                    index += 1;
                }
            }
        }
    }
    return pick_bulk_victim(found[0], found[1]);
}

std::optional<std::pair<RouterQueueKind, size_t>> RouterInner::pick_bulk_victim(
    std::optional<std::pair<size_t, uint8_t>> rx, std::optional<std::pair<size_t, uint8_t>> tx) {
    if (rx && tx && rx->second <= tx->second) return std::make_pair(RouterQueueKind::Received, rx->first);
    if (rx && !tx) return std::make_pair(RouterQueueKind::Received, rx->first);
    if (tx) return std::make_pair(RouterQueueKind::Transmit, tx->first);
    return std::nullopt;
}

std::optional<std::pair<RouterQueueKind, size_t>> RouterInner::bulk_victim_untagged(
    uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream) const {
    admission_fairness::Loads streams;
    for (const RouterRxItem& item : received_queue.iter()) {
        if (item.priority <= priority && fair_bulk_owner(item.data, item.priority) == std::optional<uint32_t>(owner)) {
            if (auto ty = bulk_stream(item.data)) streams.record(*ty, item.byte_cost());
        }
    }
    for (const TxQueued& item : transmit_queue.iter()) {
        if (item.priority <= priority && tx_bulk_owner(item) == std::optional<uint32_t>(owner)) {
            if (auto ty = tx_bulk_stream(item)) streams.record(*ty, item.byte_cost());
        }
    }
    const std::optional<uint32_t> stream = streams.queue_victim(incoming_stream);
    // min_by_key((priority, index)): the lowest priority, then the oldest.
    std::optional<std::pair<size_t, uint8_t>> rx;
    size_t index = 0;
    for (const RouterRxItem& item : received_queue.iter()) {
        if (item.priority <= priority && fair_bulk_owner(item.data, item.priority) == std::optional<uint32_t>(owner) &&
            (!stream || bulk_stream(item.data) == stream)) {
            if (!rx || item.priority < rx->second) rx = std::make_pair(index, item.priority);
        }
        index += 1;
    }
    std::optional<std::pair<size_t, uint8_t>> tx;
    index = 0;
    for (const TxQueued& item : transmit_queue.iter()) {
        if (item.priority <= priority && tx_bulk_owner(item) == std::optional<uint32_t>(owner) &&
            (!stream || tx_bulk_stream(item) == stream)) {
            if (!tx || item.priority < tx->second) tx = std::make_pair(index, item.priority);
        }
        index += 1;
    }
    return pick_bulk_victim(rx, tx);
}
#endif  // SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION

}  // namespace sedsnet::router
