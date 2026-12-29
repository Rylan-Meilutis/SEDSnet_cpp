// Port of src/router/stats.rs: client, reliable and runtime statistics
// export and queued-TX tracking.
#include "router.hpp"
#include "platform.hpp"

#include <algorithm>
#include <cstdlib>

#include "small_sort.hpp"

namespace sedsnet::router {

namespace {

template <class T>
void sort_dedup(std::vector<T>& values) {
    small_sort::sort(std::span<T>(values));
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

size_t opt_side_key(const std::optional<RouterSideId>& side) { return side.value_or(SIZE_MAX); }

}  // namespace

std::optional<discovery::ClientStatsSnapshot> Router::client_stats(std::string_view sender_id) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    std::vector<size_t> side_ids;
    std::vector<std::string> side_names;
    std::optional<uint64_t> last_seen_ms;
    std::vector<DataEndpoint> reachable_endpoints;
    std::vector<std::string> reachable_timesync_sources;
    uint64_t packets_sent = 0;
    uint64_t packets_received = 0;
    uint64_t bytes_sent = 0;
    uint64_t bytes_received = 0;

    for (const auto& [side_id, route] : st->discovery_routes.get()) {
        auto found = route.announcers.find(sender_id);
        if (found == route.announcers.end()) {
            continue;
        }
        const DiscoverySenderState& sender_state = *found->second;
        side_ids.push_back(side_id);
        const auto& sides = st->sides.get();
        if (side_id < sides.size() && sides[side_id].has_value()) {
            side_names.push_back(sides[side_id]->name.to_string());
        }
        last_seen_ms = std::max(last_seen_ms.value_or(0), sender_state.last_seen_ms);
        reachable_endpoints.insert(reachable_endpoints.end(), sender_state.reachable.begin(),
                                   sender_state.reachable.end());
        reachable_timesync_sources.insert(reachable_timesync_sources.end(),
                                          sender_state.reachable_timesync_sources.begin(),
                                          sender_state.reachable_timesync_sources.end());
        auto stats = st->side_runtime_stats.find(side_id);
        if (stats != st->side_runtime_stats.end()) {
            packets_sent = sat_add_u64(packets_sent, stats->second->tx_packets);
            packets_received = sat_add_u64(packets_received, stats->second->rx_packets);
            bytes_sent = sat_add_u64(bytes_sent, stats->second->tx_bytes);
            bytes_received = sat_add_u64(bytes_received, stats->second->rx_bytes);
        }
    }

    if (side_ids.empty()) {
        return std::nullopt;
    }
    std::erase_if(reachable_endpoints, [](DataEndpoint ep) { return discovery::is_router_control_endpoint(ep); });
    sort_dedup(reachable_endpoints);
    sort_dedup(reachable_timesync_sources);
    sort_dedup(side_ids);
    sort_dedup(side_names);
    std::optional<uint64_t> age_ms;
    if (last_seen_ms) age_ms = sat_sub_u64(now_ms, *last_seen_ms);
    discovery::ClientStatsSnapshot out;
    out.sender_id = std::string(sender_id);
    out.connected = age_ms.has_value() && *age_ms <= discovery::DISCOVERY_ROUTE_TTL_MS;
    out.side_ids = std::move(side_ids);
    out.side_names = std::move(side_names);
    out.last_seen_ms = last_seen_ms;
    out.age_ms = age_ms;
    out.reachable_endpoints = std::move(reachable_endpoints);
    out.reachable_timesync_sources = std::move(reachable_timesync_sources);
    out.packets_sent = packets_sent;
    out.packets_received = packets_received;
    out.bytes_sent = bytes_sent;
    out.bytes_received = bytes_received;
    return out;
}

/// Copy bounded metadata into caller storage without allocating. Returns the
/// total pending count across all pages. Copy begins at `first`; rows outside
/// the pending range and unused owner slots are zeroed.
size_t Router::copy_reliable_pending_stats(size_t first, std::span<diagnostics::ReliablePendingRow> rows) const {
    std::fill(rows.begin(), rows.end(), diagnostics::ReliablePendingRow{});
    auto st = state.lock();
    auto it = st->end_to_end_reliable_tx.begin();
    for (size_t skip = 0; skip < first && it != st->end_to_end_reliable_tx.end(); ++skip) ++it;
    for (size_t i = 0; i < rows.size() && it != st->end_to_end_reliable_tx.end(); ++i, ++it) {
        diagnostics::ReliablePendingRow& row = rows[i];
        const uint64_t id = it->first;
        const EndToEndReliableSent& sent = *it->second;
        row.packet_id = id;
        row.last_send_ms = sent.last_send_ms;
        const auto ty = item_data_type(sent.data);
        row.data_type = ty.is_ok() ? ty.value().as_u32() : 0;
        row.pending_count = static_cast<uint32_t>(std::min<size_t>(sent.pending_destinations.size(), UINT32_MAX));
        row.retries = sent.retries;
        auto route = st->reliable_return_routes.find(id);
        const bool contract = route != st->reliable_return_routes.end() && route->second.upstream_contract.has_value();
        row.flags = static_cast<uint32_t>(sent.queued) | (static_cast<uint32_t>(sent.waiting_for_predecessor) << 1) |
                    (static_cast<uint32_t>(contract) << 2) | (static_cast<uint32_t>(sent.tracked_destinations) << 3);
        auto owner = sent.pending_destinations.begin();
        for (size_t o = 0; o < row.pending_owners.size() && owner != sent.pending_destinations.end(); ++o, ++owner) {
            row.pending_owners[o] = owner->first;
        }
    }
    return st->end_to_end_reliable_tx.size();
}

/// Snapshot outstanding reliable deliveries for diagnostics. Allocates
/// metadata bounded by the existing pending window; never clones payloads or
/// changes retry timing.
std::vector<diagnostics::ReliablePendingStats> Router::export_reliable_pending_stats() const {
    auto st = state.lock();
    std::vector<diagnostics::ReliablePendingStats> out;
    for (const auto& [packet_id, sent_box] : st->end_to_end_reliable_tx) {
        const EndToEndReliableSent& sent = *sent_box;
        DataType data_type;
#if SEDSNET_FEATURE_STD
        if (sent.pending_type != 0) {
            data_type = DataType(sent.pending_type);
        } else {
            auto ty = item_data_type(sent.data);
            if (ty.is_err()) continue;
            data_type = ty.value();
        }
#else
        {
            auto ty = item_data_type(sent.data);
            if (ty.is_err()) continue;
            data_type = ty.value();
        }
#endif
        diagnostics::ReliablePendingStats row;
        row.packet_id = packet_id;
        row.data_type = data_type;
        row.pending_destinations.reserve(sent.pending_destinations.size());
        for (const auto& [dest, side] : sent.pending_destinations) {
            (void)side;
            row.pending_destinations.push_back(dest);
        }
        row.retries = sent.retries;
        row.queued = sent.queued;
        row.waiting_for_predecessor = sent.waiting_for_predecessor;
        row.last_send_ms = sent.last_send_ms;
        out.push_back(std::move(row));
    }
    return out;
}

diagnostics::RuntimeStatsSnapshot Router::export_runtime_stats() const {
    const uint64_t now_ms = clock->now_ms();
#if SEDSNET_FEATURE_TIMESYNC
    const uint64_t timesync_sub_minimum_rejects_value = timesync_sub_minimum_rejects();
#else
    const uint64_t timesync_sub_minimum_rejects_value = 0;
#endif
    std::pair<size_t, size_t> isr_rx{0, 0};
    if (isr_rx_queue) {
        if (auto snap = isr_rx_queue->snapshot()) isr_rx = *snap;
    }
    auto st = state.lock();

    std::pair<size_t, size_t> replay{0, 0};
    if (!routing_config::local_services(cfg.role)) {
        replay = st->replay_counters();
    }
    const auto [replay_len, replay_bytes] = replay;

    std::vector<diagnostics::RuntimeSideStats> sides;
    const auto& side_list = st->sides.get();
    for (size_t side_id = 0; side_id < side_list.size(); ++side_id) {
        if (!side_list[side_id].has_value()) continue;
        const RouterSide& side = *side_list[side_id];
        const SideRuntimeStatsInner empty_stats{};
        auto found_stats = st->side_runtime_stats.find(side_id);
        const SideRuntimeStatsInner& stats =
            found_stats != st->side_runtime_stats.end() ? *found_stats->second : empty_stats;
        auto found_adaptive = st->adaptive_route_stats.find(side_id);
        const AdaptiveRouteStats adaptive_model =
            found_adaptive != st->adaptive_route_stats.end() ? found_adaptive->second : AdaptiveRouteStats{};
        const diagnostics::AdaptiveLinkStats adaptive = adaptive_model.snapshot(now_ms, true);
        auto transport = st->side_transport.find(side_id);
        const SideTransportState* transport_state =
            transport != st->side_transport.end() ? transport->second.get() : nullptr;
        const size_t tx_template_count = transport_state ? transport_state->tx_template_count() : 0;
        const size_t rx_template_count = transport_state ? transport_state->rx_template_count() : 0;

        std::vector<diagnostics::RuntimeTypeStats> data_types;
        data_types.reserve(stats.data_types.size());
        for (const auto& [ty, item_stats] : stats.data_types) {
            const auto item = item_stats.counters();
            diagnostics::RuntimeTypeStats row;
            row.data_type = DataType(ty);
            row.tx_packets = item.tx_packets;
            row.tx_bytes = item.tx_bytes;
            row.rx_packets = item.rx_packets;
            row.rx_bytes = item.rx_bytes;
            row.relayed_tx_packets = item.relayed_tx_packets;
            row.relayed_tx_bytes = item.relayed_tx_bytes;
            row.relayed_rx_packets = item.relayed_rx_packets;
            row.relayed_rx_bytes = item.relayed_rx_bytes;
            row.tx_retries = item.tx_retries;
            row.handler_failures = item.handler_failures;
            data_types.push_back(row);
        }
        // Keys are unique (a map), so unstable sorting is deterministic.
        std::sort(data_types.begin(), data_types.end(),
                  [](const auto& a, const auto& b) { return a.data_type.as_u32() < b.data_type.as_u32(); });

        diagnostics::RuntimeSideStats row;
        row.side_id = side_id;
        row.side_name = side.name.to_string();
        row.reliable_enabled = side.opts.reliable_enabled;
        row.link_local_enabled = side.opts.link_local_enabled;
        row.header_template_enabled = side.opts.header_template_enabled;
        row.max_frame_bytes = side.opts.max_frame_bytes;
        row.compact_header_target_bytes = side.opts.compact_header_target_bytes;
        row.side_transport_profile = side_transport_profile_as_str(side.opts.effective_transport_profile());
        row.ingress_enabled = side.opts.ingress_enabled;
        row.egress_enabled = side.opts.egress_enabled;
        row.tx_packets = stats.tx_packets;
        row.tx_bytes = stats.tx_bytes;
        row.rx_packets = stats.rx_packets;
        row.rx_bytes = stats.rx_bytes;
        row.relayed_tx_packets = stats.relayed_tx_packets;
        row.relayed_tx_bytes = stats.relayed_tx_bytes;
        row.relayed_rx_packets = stats.relayed_rx_packets;
        row.relayed_rx_bytes = stats.relayed_rx_bytes;
        row.local_delivery_packets = stats.local_delivery_packets;
        row.tx_retries = stats.tx_retries;
        row.tx_handler_failures = stats.tx_handler_failures;
        row.local_handler_failures = stats.local_handler_failures;
        row.total_handler_retries = stats.total_handler_retries;
        row.side_transport_full_frames = stats.side_transport_full_frames;
        row.side_transport_compact_frames = stats.side_transport_compact_frames;
        row.side_transport_compact_delta_frames = stats.side_transport_compact_delta_frames;
        row.side_transport_compact_omitted_timestamp_frames = stats.side_transport_compact_omitted_timestamp_frames;
        row.side_transport_chunk_frames = stats.side_transport_chunk_frames;
        row.side_transport_chunk_reclaims =
            transport_state ? static_cast<uint64_t>(transport_state->rx_chunk_reclaims) : 0;
        row.side_transport_raw_bytes = stats.side_transport_raw_bytes;
        row.side_transport_wire_bytes = stats.side_transport_wire_bytes;
        row.side_transport_bytes_saved = stats.side_transport_bytes_saved;
        row.side_transport_min_compact_overhead_bytes = stats.side_transport_min_compact_overhead_bytes;
        row.side_transport_max_compact_overhead_bytes = stats.side_transport_max_compact_overhead_bytes;
        row.side_transport_compact_target_misses = stats.side_transport_compact_target_misses;
        row.side_transport_template_evictions = stats.side_transport_template_evictions;
        row.side_transport_tx_template_count = tx_template_count;
        row.side_transport_rx_template_count = rx_template_count;
        row.max_side_transport_templates = side.opts.max_side_transport_templates;
        row.adaptive = adaptive;
        row.data_types = std::move(data_types);
        sides.push_back(std::move(row));
    }

    std::vector<diagnostics::RouteModeStats> route_modes;
    for (const auto& [src, cursor] : st->route_selection_cursors) {
        diagnostics::RouteModeStats mode;
        mode.src_side_id = src;
        auto found = st->source_route_modes.find(src);
        if (found != st->source_route_modes.end()) mode.selection_mode = found->second;
        mode.cursor = cursor;
        route_modes.push_back(mode);
    }
    for (const auto& [src, selection] : st->source_route_modes) {
        const bool present = std::any_of(route_modes.begin(), route_modes.end(),
                                         [&](const auto& mode) { return mode.src_side_id == src; });
        if (!present) {
            diagnostics::RouteModeStats mode;
            mode.src_side_id = src;
            mode.selection_mode = selection;
            mode.cursor = 0;
            route_modes.push_back(mode);
        }
    }
    std::sort(route_modes.begin(), route_modes.end(), [](const auto& a, const auto& b) {
        return opt_side_key(a.src_side_id) < opt_side_key(b.src_side_id);
    });

    std::vector<diagnostics::RouteOverrideStats> route_overrides;
    for (const auto& [key, enabled] : st->route_overrides.get()) {
        diagnostics::RouteOverrideStats item;
        item.src_side_id = key.first;
        item.dst_side_id = key.second;
        item.enabled = enabled;
        route_overrides.push_back(item);
    }
    std::sort(route_overrides.begin(), route_overrides.end(), [](const auto& a, const auto& b) {
        return std::make_pair(opt_side_key(a.src_side_id), a.dst_side_id) <
               std::make_pair(opt_side_key(b.src_side_id), b.dst_side_id);
    });

    std::vector<diagnostics::TypedRouteOverrideStats> typed_route_overrides;
    for (const auto& [key, enabled] : st->typed_route_overrides.get()) {
        diagnostics::TypedRouteOverrideStats item;
        item.src_side_id = std::get<0>(key);
        item.data_type = DataType(std::get<1>(key));
        item.dst_side_id = std::get<2>(key);
        item.enabled = enabled;
        typed_route_overrides.push_back(item);
    }
    std::sort(typed_route_overrides.begin(), typed_route_overrides.end(), [](const auto& a, const auto& b) {
        return std::make_tuple(opt_side_key(a.src_side_id), a.data_type.as_u32(), a.dst_side_id) <
               std::make_tuple(opt_side_key(b.src_side_id), b.data_type.as_u32(), b.dst_side_id);
    });

    std::vector<diagnostics::RouteWeightStats> route_weights;
    for (const auto& [key, weight] : st->route_weights) {
        diagnostics::RouteWeightStats item;
        item.src_side_id = key.first;
        item.dst_side_id = key.second;
        item.weight = weight;
        route_weights.push_back(item);
    }
    std::sort(route_weights.begin(), route_weights.end(), [](const auto& a, const auto& b) {
        return std::make_pair(opt_side_key(a.src_side_id), a.dst_side_id) <
               std::make_pair(opt_side_key(b.src_side_id), b.dst_side_id);
    });

    std::vector<diagnostics::RoutePriorityStats> route_priorities;
    for (const auto& [key, priority] : st->route_priorities) {
        diagnostics::RoutePriorityStats item;
        item.src_side_id = key.first;
        item.dst_side_id = key.second;
        item.priority = priority;
        route_priorities.push_back(item);
    }
    std::sort(route_priorities.begin(), route_priorities.end(), [](const auto& a, const auto& b) {
        return std::make_pair(opt_side_key(a.src_side_id), a.dst_side_id) <
               std::make_pair(opt_side_key(b.src_side_id), b.dst_side_id);
    });

    diagnostics::DiscoveryRuntimeStats discovery_stats;
    discovery_stats.route_count = st->discovery_routes.get().size();
    size_t announcers = 0;
    for (const auto& [side, route] : st->discovery_routes.get()) {
        (void)side;
        announcers += route.announcers.size();
    }
    discovery_stats.announcer_count = announcers;
    discovery_stats.current_announce_interval_ms = st->discovery_cadence.current_interval_ms;
    discovery_stats.next_announce_ms = st->discovery_cadence.next_announce_ms;

    diagnostics::RuntimeStatsSnapshot out;
    out.sides = std::move(sides);
    out.route_modes = std::move(route_modes);
    out.route_overrides = std::move(route_overrides);
    out.typed_route_overrides = std::move(typed_route_overrides);
    out.route_weights = std::move(route_weights);
    out.route_priorities = std::move(route_priorities);

    out.queues.rx_len = sat_add(isr_rx.first, st->received_queue.len());
    out.queues.rx_bytes = sat_add(isr_rx.second, st->received_queue.bytes_used());
    out.queues.tx_len = sat_sub(st->transmit_queue.len(), replay_len);
    out.queues.tx_bytes = sat_sub(st->transmit_queue.bytes_used(), replay_bytes);
    out.queues.replay_len = replay_len;
    out.queues.replay_bytes = replay_bytes;
    out.queues.recent_rx_len = st->recent_rx.len();
    out.queues.recent_rx_bytes = st->recent_rx.bytes_used();
    out.queues.reliable_rx_buffered_len = st->reliable_rx_buffer_len();
    out.queues.reliable_rx_buffered_bytes = st->reliable_rx_buffered_bytes();
    out.queues.shared_queue_bytes_used = st->shared_queue_bytes_used();

    out.reliable.reliable_return_route_count = st->reliable_return_routes.size();
    out.reliable.end_to_end_pending_count = st->end_to_end_reliable_tx.size();
    size_t pending_destinations = 0;
    for (const auto& [id, sent] : st->end_to_end_reliable_tx) {
        (void)id;
        pending_destinations += sent->pending_destinations.size();
    }
    out.reliable.end_to_end_pending_destination_count = pending_destinations;
    const auto& forwarded = st->forwarded_receipts.get();
    out.reliable.end_to_end_acked_cache_count = forwarded ? forwarded->destinations.size() : 0;
    out.reliable.exhausted = st->reliable_exhausted;
    out.reliable.anti_replay = st->rx_replay.stats;
    out.reliable.anti_replay.origin_epoch = origin_epoch;

    out.discovery = discovery_stats;
    out.total_handler_failures = st->total_handler_failures;
    out.total_handler_retries = st->total_handler_retries;
    out.timesync_sub_minimum_rejects = timesync_sub_minimum_rejects_value;
    return out;
}

#if SEDSNET_FEATURE_STD
/// Whether SDK delivery ownership remains for a reliable type submitted
/// through `tx_queue`/`tx_packed_queue` (see upstream for the contract).
bool Router::has_pending_reliable_tx_type(DataType ty) const {
    auto st = state.lock();
    return pending_reliable_tx_type_locked(*st, ty);
}

bool Router::pending_reliable_tx_type_locked(const RouterInner& st, DataType ty) const {
    const uint64_t total = static_cast<uint64_t>(active_queued_tx.load(std::memory_order_acquire));
    std::optional<uint64_t> known = uint64_t{0};
    for (const auto& [kind, count] : st.active_queued_types) {
        if (kind == 0 && count != 0) {
            known.reset();
            break;
        }
        const uint64_t add = static_cast<uint64_t>(count);
        if (add > UINT64_MAX - *known) {
            known.reset();
            break;
        }
        *known += add;
    }
    // Unknown provenance, exhausted slots, overflow or inconsistent counts
    // remain conservative. No payload is parsed or pinned by inspection.
    if (known != std::optional<uint64_t>(total) ||
        std::any_of(st.active_queued_types.begin(), st.active_queued_types.end(),
                    [&](const auto& slot) { return slot.second != 0 && slot.first == ty.as_u32(); })) {
        return true;
    }
    auto matches_data = [&](const RouterItem& data) {
        if (const Packet* packet = data.as_packet()) return packet->data_type() == ty;
        return true;
    };
    auto matches_owner = [&](const EndToEndReliableSent& owner) {
        return owner.pending_type == 0 || owner.pending_type == ty.as_u32();
    };
    for (const TxQueued& queued : st.transmit_queue.iter()) {
        bool hit;
        if (queued.accepted_type != 0) {
            hit = queued.accepted_type == ty.as_u32();
        } else if (const RouterItem* data = queued.item.data()) {
            hit = matches_data(*data);
        } else if (const auto* replay = queued.item.as_reliable_replay()) {
            hit = replay->ty == ty;
        } else {
            const auto* e2e = queued.item.as_end_to_end_replay();
            auto owner = st.end_to_end_reliable_tx.find(e2e->packet_id);
            hit = owner != st.end_to_end_reliable_tx.end() && matches_owner(*owner->second);
        }
        if (hit) return true;
    }
    for (const auto& [id, owner] : st.end_to_end_reliable_tx) {
        (void)id;
        if (matches_owner(*owner)) return true;
    }
    for (const auto& [key, owner] : st.reliable_tx) {
        if (key.second == ty.as_u32() && !owner.sent.empty()) return true;
    }
    return false;
}

// Called only while the same state lock that pops the work is still held.
// Thus inspection cannot observe a popped retry before this count exists.
std::optional<std::pair<TxWork, QueuedTxActivityGuard>> Router::track_queued_tx(RouterInner& st,
                                                                                std::optional<TxWork> work) const {
    if (!work) return std::nullopt;
    const size_t total = active_queued_tx.load(std::memory_order_acquire);
    // All three callers check before removing queue ownership. Both
    // registration and release hold state, so this cannot race Drop.
    if (total == SIZE_MAX) SEDSNET_PANIC("active queued TX overflow");  // "active queued TX overflow"
    const size_t next = total + 1;
    std::optional<uint32_t> kind;
    if (work->queued.accepted_type != 0) {
        kind = work->queued.accepted_type;
    } else {
        const RouterTxItem& item = work->queued.item;
        if (const RouterItem* data = item.data()) {
            if (const Packet* packet = data->as_packet()) kind = packet->data_type().as_u32();
        } else if (const auto* replay = item.as_reliable_replay()) {
            kind = replay->ty.as_u32();
        } else if (const auto* e2e = item.as_end_to_end_replay()) {
            auto owner = st.end_to_end_reliable_tx.find(e2e->packet_id);
            if (owner != st.end_to_end_reliable_tx.end()) kind = owner->second->pending_type;
        }
    }
    if (kind && *kind == 0) kind.reset();
    std::optional<ActiveQueuedTypeKey> key;
    if (kind) {
        std::optional<size_t> index;
        for (size_t i = 0; i < st.active_queued_types.size(); ++i) {
            if (st.active_queued_types[i].first == *kind) {
                index = i;
                break;
            }
        }
        if (!index) {
            for (size_t i = 0; i < st.active_queued_types.size(); ++i) {
                if (st.active_queued_types[i].second == 0) {
                    index = i;
                    break;
                }
            }
        }
        if (index) {
            auto& slot = st.active_queued_types[*index];
            if (slot.second != UINT32_MAX) {
                slot = {*kind, slot.second + 1};
                key = ActiveQueuedTypeKey{static_cast<uint8_t>(*index + 1), *kind};
            }
        }
    }
    active_queued_tx.store(next, std::memory_order_release);
    return std::optional<std::pair<TxWork, QueuedTxActivityGuard>>(
        std::in_place, std::piecewise_construct, std::forward_as_tuple(std::move(*work)),
        std::forward_as_tuple(this, key));
}
#endif

}  // namespace sedsnet::router
