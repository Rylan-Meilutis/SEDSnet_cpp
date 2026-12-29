// Port of src/router/prepared_managed.rs: STD-only caller-owned
// preparation. Commit is a try-lock-only cache/queue transaction. Retire the
// preparation only after releasing application guards.
//
// Packet IDs and source timestamps are immutable. The initial cache age
// anchor survives preparation/rebase/commit; later ordinary dispatch or
// duplicate receipt retains legacy local-observation age semantics and may
// refresh cache `cached_at_ms`. Cache observation age is not source
// freshness, application authorization or a renewed caller deadline.
// Upstream module gate: `#[cfg(feature = "std")]`.

#include "small_map.hpp"
#include <cstdlib>
#include "platform.hpp"
#include <tuple>

#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_STD

namespace {

// Rust `str::parse::<u32>()`: an optional leading '+', then one or more
// ASCII digits, no overflow.
std::optional<uint32_t> rust_parse_u32(std::string_view s) {
    if (!s.empty() && s.front() == '+') s.remove_prefix(1);
    if (s.empty()) return std::nullopt;
    uint64_t out = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        out = out * 10 + static_cast<uint64_t>(c - '0');
        if (out > UINT32_MAX) return std::nullopt;
    }
    return static_cast<uint32_t>(out);
}

}  // namespace

std::optional<std::vector<Packet>> PreparedManagedBatch::into_packets() && {
    if (admitted) return std::nullopt;
    std::vector<Packet> out;
    out.reserve(items.size());
    for (auto& item : items) {
        if (!item.packet.has_value()) SEDSNET_PANIC("unadmitted original");  // expect("unadmitted original")
        out.push_back(std::move(*item.packet));
    }
    return out;
}

Expected<PreparedManagedBatch, PrepareManagedBatchFailure> Router::prepare_network_variable_batch(
    std::vector<Packet> originals, ManagedBatchPreparationLimits limits) const {
    using Out = Expected<PreparedManagedBatch, PrepareManagedBatchFailure>;
    auto fail = [](TryManagedBatchError error, std::vector<Packet>&& packets) {
        return Out::err(PrepareManagedBatchFailure{error, std::move(packets)});
    };
    if (!routing_config::local_services(cfg.role)) return fail(TryManagedBatchError::OriginNotAllowed, std::move(originals));
    if (originals.empty()) return fail(TryManagedBatchError::EmptyBatch, std::move(originals));
    bool over = originals.size() > limits.max_batch_packets;
    if (!over) {
        size_t total = 0;
        for (const auto& p : originals) {
            const size_t n = p.payload().size();
            if (n > SIZE_MAX - total) {
                over = true;
                break;
            }
            total += n;
        }
        if (!over && total > limits.max_original_payload_bytes) over = true;
    }
    if (over) return fail(TryManagedBatchError::PreparationLimit, std::move(originals));
    for (size_t i = 0; i < originals.size(); ++i) {
        const Packet& packet = originals[i];
        if (is_internal_control_type(packet.data_type()) || packet.validate().is_err()) {
            return fail(TryManagedBatchError::InvalidPacket, std::move(originals));
        }
        for (size_t j = 0; j < i; ++j) {
            if (originals[j].data_type() == packet.data_type()) {
                return fail(TryManagedBatchError::DuplicateType, std::move(originals));
            }
        }
    }
    using Descriptor = std::tuple<MessageMeta, std::vector<config::OwnedEndpointDefinition>, uint32_t, size_t>;
    std::vector<Descriptor> descriptors;
    descriptors.reserve(originals.size());
    for (auto& packet : originals) {
        stamp_origin_epoch(packet);
        std::optional<MessageMeta> meta = config::try_get_message_meta(packet.data_type());
        if (!meta.has_value()) return fail(TryManagedBatchError::InvalidPacket, std::move(originals));
        const std::optional<MessageElement> shape = packet.wire_shape();
        if (packet.endpoints().empty() || packet.payload().size() != packet.data_size() ||
            Packet::validate_payload_against_element(shape.value_or(meta->element), packet.payload()).is_err()) {
            return fail(TryManagedBatchError::InvalidPacket, std::move(originals));
        }
        std::vector<config::OwnedEndpointDefinition> endpoints;
        endpoints.reserve(packet.endpoints().size());
        bool all_known = true;
        for (DataEndpoint ep : packet.endpoints()) {
            auto def = config::endpoint_definition(ep);
            if (!def.has_value()) {
                all_known = false;
                break;
            }
            endpoints.push_back(std::move(*def));
        }
        if (!all_known) return fail(TryManagedBatchError::InvalidPacket, std::move(originals));
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        if (packet.park_for_queue().is_err()) return fail(TryManagedBatchError::Capacity, std::move(originals));
#endif
        constexpr std::string_view PREFIX = "@addr:";
        std::optional<uint32_t> parsed;
        if (packet.sender().starts_with(PREFIX)) parsed = rust_parse_u32(packet.sender().substr(PREFIX.size()));
        const uint32_t sender_address = parsed.has_value() ? *parsed : packet::sender_address_u32(packet.sender());
        const size_t cost = sat_add(
            sat_add(sat_add(packet.queue_byte_cost_saturated(), sizeof(bool)), sizeof(uint8_t)),
            sat_mul(2, sizeof(uint64_t)));
        descriptors.emplace_back(std::move(*meta), std::move(endpoints), sender_address, cost);
    }
    // Provider invocation is outside Core and all application guards.
    const uint64_t age_anchor_ms = clock->now_ms();
    std::vector<ManagedItem> items;
    items.reserve(originals.size());
    for (size_t i = 0; i < originals.size(); ++i) {
        auto& [meta, endpoints, sender_address, cost] = descriptors[i];
        const bool untracked_disposable = originals[i].wire_target_senders().empty();
        items.push_back(ManagedItem{std::move(originals[i]), std::move(meta), std::move(endpoints), sender_address,
                                    cost, 254, untracked_disposable});
    }
    std::vector<size_t> costs;
    costs.reserve(items.size());
    for (const auto& item : items) costs.push_back(item.cost);
    size_t total_cost = 0;
    for (size_t c : costs) total_cost = sat_add(total_cost, c);
    PreparedManagedBatch prepared;
    prepared.router = this;
    prepared.items = std::move(items);
    prepared.costs = std::move(costs);
    prepared.total_cost = total_cost;
    prepared.limits = limits;
    prepared.age_anchor_ms = age_anchor_ms;
    prepared.registration_epoch = 0;
    prepared.cache_epoch = 0;
    prepared.adds_registration = false;
    prepared.admitted = false;
    if (auto refreshed = refresh_managed_snapshot(prepared, true); refreshed.is_err()) {
        auto packets = std::move(prepared).into_packets();
        if (!packets.has_value()) SEDSNET_PANIC("unadmitted");  // expect("unadmitted")
        return Out::err(PrepareManagedBatchFailure{refreshed.error(), std::move(*packets)});
    }
    return Out::ok(std::move(prepared));
}

/// May allocate/wait; caller must run OUTSIDE every application guard.
/// Preserves original packets, source time, initial age anchor and registry
/// authority through commit. It cannot rebind a revoked/restored
/// registration or a caller deadline.
Expected<void, TryManagedBatchError> Router::refresh_network_variable_batch_cache_snapshot(
    PreparedManagedBatch& prepared) const {
    return refresh_managed_snapshot(prepared, false);
}

Expected<void, TryManagedBatchError> Router::refresh_managed_snapshot(PreparedManagedBatch& prepared,
                                                                      bool initial) const {
    using Out = Expected<void, TryManagedBatchError>;
    if (prepared.admitted) return Out::err(TryManagedBatchError::AlreadyAdmitted);
    if (this != prepared.router) return Out::err(TryManagedBatchError::WrongRouter);
    uint64_t registration_epoch = 0;
    uint64_t cache_epoch = 0;
    OrdSet<uint32_t> types;
    OrdMap<uint32_t, Box<ManagedVariableCacheEntry>> latest;
    {
        auto st = state.lock();
        if (!st->local_services) return Out::err(TryManagedBatchError::OriginNotAllowed);
        const LocalServicesState& local = *st->local_services;
        if (local.managed_registration_epoch == UINT64_MAX || local.managed_cache_epoch == UINT64_MAX) {
            return Out::err(TryManagedBatchError::EpochExhausted);
        }
        if (!initial && local.managed_registration_epoch != prepared.registration_epoch) {
            return Out::err(TryManagedBatchError::RegistrationChanged);
        }
        if (sat_add(local.managed_variable_types.len(), prepared.items.size()) > prepared.limits.max_snapshot_types ||
            sat_add(local.managed_variable_latest.size(), prepared.items.size()) >
                prepared.limits.max_snapshot_entries) {
            return Out::err(TryManagedBatchError::PreparationLimit);
        }
        size_t existing_bytes = 0;
        for (const auto& [key, entry] : local.managed_variable_latest) {
            (void)key;
            existing_bytes = sat_add(existing_bytes, entry->packet.queue_byte_cost_saturated());
        }
        if (sat_add(existing_bytes, prepared.total_cost) > prepared.limits.max_snapshot_logical_bytes) {
            return Out::err(TryManagedBatchError::PreparationLimit);
        }
        for (const auto& item : prepared.items) {
            if (!item.packet.has_value()) SEDSNET_PANIC("called `Option::unwrap()` on a `None` value");  // unwrap()
            if (!managed_variable_permissions_locked(*st, item.packet->data_type()).write) {
                return Out::err(TryManagedBatchError::OriginNotAllowed);
            }
        }
        registration_epoch = local.managed_registration_epoch;
        cache_epoch = local.managed_cache_epoch;
        types = local.managed_variable_types.snapshot();
        latest = local.managed_variable_latest;
    }
    bool adds_registration = false;
    for (const auto& item : prepared.items) {
        if (!item.packet.has_value()) SEDSNET_PANIC("unadmitted");  // expect("unadmitted")
        const Packet& packet = *item.packet;
        const uint32_t key = packet.data_type().as_u32();
        auto old = latest.find(key);
        const ManagedVariableCacheEntry* old_entry = old == latest.end() ? nullptr : old->second.get();
        if (old_entry != nullptr && old_entry->sender_address == item.sender_address &&
            managed_stamp_is_older(packet, old_entry->packet)) {
            return Out::err(TryManagedBatchError::OriginalValueObsolete);
        }
        std::optional<size_t> upstream;
        if (old_entry != nullptr && old_entry->packet.packet_id() == packet.packet_id()) upstream = old_entry->upstream;
        // A batch is this router's own write.
        ManagedVariableCacheEntry entry;
        entry.packet = packet;
        entry.sender_address = item.sender_address;
        entry.packet_is_own = true;
        entry.own = nullptr;
        entry.cached_at_ms = prepared.age_anchor_ms;
        entry.upstream = upstream;
        latest.insert_or_assign(key, Box<ManagedVariableCacheEntry>(std::move(entry)));
        adds_registration |= types.insert(key).second;
    }
    prepared.replacement_types = std::move(types);
    prepared.replacement_latest = std::move(latest);
    prepared.registration_epoch = registration_epoch;
    prepared.cache_epoch = cache_epoch;
    prepared.adds_registration = adds_registration;
    return Out::ok();
}

/// Tries only Core/Schema. Atomic all-cache + all-queued ownership, no
/// first-value allocation, callbacks, providers, clock reads or old drops.
/// Refusal has no effects; all originals remain caller-owned. Drop/retire
/// `prepared` only AFTER releasing application admission guards.
Expected<ManagedBatchAccepted, TryManagedBatchError> Router::try_commit_network_variable_batch_unless_pending_type(
    PreparedManagedBatch& prepared, DataType blocked) const {
    using Out = Expected<ManagedBatchAccepted, TryManagedBatchError>;
    if (prepared.admitted) return Out::err(TryManagedBatchError::AlreadyAdmitted);
    if (this != prepared.router) return Out::err(TryManagedBatchError::WrongRouter);
    if (!routing_config::local_services(cfg.role)) return Out::err(TryManagedBatchError::OriginNotAllowed);
    auto guard = state.try_lock();
    if (!guard.has_value()) return Out::err(TryManagedBatchError::CoreBusy);
    RouterInner& st = **guard;
    if (pending_reliable_tx_type_locked(st, blocked)) return Out::err(TryManagedBatchError::BlockedPendingReliableType);
    auto schema = config::try_prepared_schema_guard();
    if (!schema.has_value()) return Out::err(TryManagedBatchError::SchemaBusy);
    if (!st.local_services) return Out::err(TryManagedBatchError::OriginNotAllowed);
    {
        const LocalServicesState& local = *st.local_services;
        if (local.managed_registration_epoch == UINT64_MAX || local.managed_cache_epoch == UINT64_MAX) {
            return Out::err(TryManagedBatchError::EpochExhausted);
        }
        if (local.managed_registration_epoch != prepared.registration_epoch) {
            return Out::err(TryManagedBatchError::RegistrationChanged);
        }
        if (local.managed_cache_epoch != prepared.cache_epoch) {
            return Out::err(TryManagedBatchError::CacheSnapshotChanged);
        }
    }
    const LocalServicesState& local = *st.local_services;
    // checked_add(1).filter(|n| *n != u64::MAX)
    if (local.managed_cache_epoch + 1 == UINT64_MAX) return Out::err(TryManagedBatchError::EpochExhausted);
    const uint64_t next_cache = local.managed_cache_epoch + 1;
    uint64_t next_registration = local.managed_registration_epoch;
    if (prepared.adds_registration) {
        if (local.managed_registration_epoch + 1 == UINT64_MAX) return Out::err(TryManagedBatchError::EpochExhausted);
        next_registration = local.managed_registration_epoch + 1;
    }
    uint64_t next_p2p = st.p2p_revision;
    if (prepared.adds_registration) {
        // checked_add(2).filter(|n| *n < u64::MAX) - 1
        if (st.p2p_revision > UINT64_MAX - 2 || st.p2p_revision + 2 == UINT64_MAX) {
            return Out::err(TryManagedBatchError::EpochExhausted);
        }
        next_p2p = st.p2p_revision + 2 - 1;
    }
    for (const auto& item : prepared.items) {
        if (!item.packet.has_value()) SEDSNET_PANIC("unadmitted");  // expect("unadmitted")
        const Packet& packet = *item.packet;
        bool endpoints_match = true;
        for (const auto& ep : item.endpoints) {
            if (!schema->matches_managed_endpoint(ep)) {
                endpoints_match = false;
                break;
            }
        }
        if (!schema->matches(packet.data_type(), item.meta) || !endpoints_match) {
            return Out::err(TryManagedBatchError::SchemaChanged);
        }
        if (!managed_variable_permissions_locked(st, packet.data_type()).write) {
            return Out::err(TryManagedBatchError::RegistrationChanged);
        }
    }
    const size_t used = st.queued_packet_budget_used(*schema);
    if (used == SIZE_MAX || prepared.total_cost == SIZE_MAX || prepared.total_cost > SIZE_MAX - used ||
        used + prepared.total_cost > st.memory.max_queue_budget ||
        !st.transmit_queue.fits_prepared_batch(prepared.costs)) {
        return Out::err(TryManagedBatchError::Capacity);
    }
    // No fallible work after this boundary. Priority inheritance observes the
    // current queue under the same owner; batch types are distinct.
    for (auto& item : prepared.items) {
        const DataType ty = item.packet->data_type();
        uint8_t priority = 254;
        if (item.meta.reliable == ReliableMode::Ordered) {
            for (const TxQueued& q : st.transmit_queue.iter()) {
                if (RouterInner::ordered_original_type(q).has_value() && q.accepted_type == ty.as_u32()) {
                    priority = q.priority;
                    break;
                }
            }
        }
        item.priority = priority;
    }
    LocalServicesState& live = *st.local_services;
    live.managed_variable_types.swap_set(prepared.replacement_types);
    std::swap(live.managed_variable_latest, prepared.replacement_latest);
    live.managed_cache_epoch = next_cache;
    live.managed_registration_epoch = next_registration;
    if (prepared.adds_registration) {
        live.managed_registration_dirty = true;
        st.p2p_revision = next_p2p;
    }
    for (auto& item : prepared.items) {
        if (!item.packet.has_value()) SEDSNET_PANIC("checked original owner");  // expect("checked original owner")
        Packet packet = std::move(*item.packet);
        item.packet.reset();
        const DataType ty = packet.data_type();
        QueuedDelivery delivery = QueuedDelivery::Untracked;
        switch (item.meta.reliable) {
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
                if (RouterInner::ordered_original_type(q).has_value() && q.accepted_type == ty.as_u32()) {
                    delivery = QueuedDelivery::OrderedTail;
                    break;
                }
            }
        }
        TxQueued queued;
        queued.disposable = static_cast<uint8_t>(delivery == QueuedDelivery::Untracked && item.untracked_disposable);
        queued.item = RouterTxItem(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(packet))});
        queued.ignore_local = false;
        queued.priority = item.priority;
        queued.delivery_state = delivery;
        queued.accepted_type = ty.as_u32();
        queued.deferred_since_ms = 0;
        queued.retry_after_ms = 0;
        st.transmit_queue.push_prepared_batch_item(std::move(queued), item.cost, item.priority,
                                                   [](const TxQueued& q) { return q.priority; });
    }
    prepared.admitted = true;
    return Out::ok(ManagedBatchAccepted{prepared.items.size()});
}

#endif  // SEDSNET_FEATURE_STD

}  // namespace sedsnet::router
