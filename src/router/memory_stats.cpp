// Port of src/router/memory_stats.rs: queue/memory counters, memory layout
// export and duplicate detection.
#include "router.hpp"

#include <algorithm>
#include <cstring>

namespace sedsnet::router {

namespace {

/// `queue.try_lock().map_or(true, |queue| !queue.is_empty())`: a busy ISR
/// guard counts as pending. The guard is released before returning.
bool isr_pending(const IsrRxQueue& queue) {
    auto guard = queue.try_lock();
    if (guard.is_err()) return true;
    return !(*guard.value()).is_empty();
}

/// The retained cost of an end-to-end owner's payload, as upstream charges
/// it (`Packed`: `size_of::<crate::SharedBytes>() + len`).
size_t pending_payload_cost(const RouterItem& data) {
    if (const Packet* packet = data.as_packet()) return packet->byte_cost();
    return rust_size::SHARED_BYTES + data.as_packed()->len();
}

uint32_t sat_u32(size_t value) { return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value); }

void append_field(std::string& out, const char* key, size_t value) {
    out += ",\"";
    out += key;
    out += "\":";
    out += std::to_string(value);
}

}  // namespace

/// Whether queued work remains. A busy ISR guard is treated as pending.
bool Router::has_queued_work() const {
    if (isr_rx_queue && isr_pending(*isr_rx_queue)) {
        return true;
    }
    auto st = state.lock();
    return !st->received_queue.is_empty() || !st->transmit_queue.is_empty();
}

bool Router::queues_empty() const {
    if (isr_rx_queue && isr_pending(*isr_rx_queue)) {
        return false;
    }
    auto st = state.lock();
    return st->received_queue.is_empty() && st->transmit_queue.is_empty();
}

/// Allocation-free queue accounting for a caller-owned diagnostic buffer.
/// Packed types remain unknown (0) so inspection never allocates/pins
/// payloads, parses bytes or drains.
std::array<uint32_t, 16> Router::queue_counters() const {
    const uint64_t now = clock->now_ms();
    auto guard = state.lock();
    const RouterInner& st = *guard;
    auto ty_of = [&](const RouterTxItem& item) -> std::optional<DataType> {
        if (const RouterItem* data = item.data()) {
            if (const Packet* packet = data->as_packet()) return packet->data_type();
            return std::nullopt;
        }
        if (item.as_reliable_replay()) return std::nullopt;
        const auto* e2e = item.as_end_to_end_replay();
        auto pending = st.end_to_end_reliable_tx.find(e2e->packet_id);
        if (pending == st.end_to_end_reliable_tx.end()) return std::nullopt;
        if (const Packet* packet = pending->second->data.as_packet()) return packet->data_type();
        return std::nullopt;
    };
    const auto& tx = st.transmit_queue.iter();
    const TxQueued* front = tx.front();
    size_t ack_count = 0;
    size_t schema_count = 0;
    size_t rx_cost = 0;
    size_t tx_cost = 0;
    std::optional<uint32_t> min_priority;
    for (const TxQueued& q : tx) {
        const auto ty = ty_of(q.item);
        if (ty && (*ty == DataType::RELIABLE_ACK || *ty == DataType::RELIABLE_PARTIAL_ACK ||
                   *ty == DataType::RELIABLE_PACKET_REQUEST)) {
            ack_count += 1;
        }
        if (ty == std::optional<DataType>(DataType::DISCOVERY_SCHEMA)) {
            schema_count += 1;
        }
        tx_cost = sat_add(tx_cost, q.byte_cost());
        const uint32_t p = static_cast<uint32_t>(q.priority);
        min_priority = min_priority ? std::min(*min_priority, p) : p;
    }
    for (const RouterRxItem& item : st.received_queue.iter()) {
        rx_cost = sat_add(rx_cost, item.byte_cost());
    }
    size_t pending_cost = 0;
    for (const auto& [id, entry] : st.end_to_end_reliable_tx) {
        (void)id;
        pending_cost = sat_add(pending_cost, pending_payload_cost(entry->data));
    }
    uint32_t front_ty = 0;
    uint32_t front_priority = 0;
    uint32_t front_wait = 0;
    uint32_t front_variant = 0;
    if (front != nullptr) {
        if (auto ty = ty_of(front->item)) front_ty = ty->as_u32();
        front_priority = front->priority;
        if (front->delivery_state == QueuedDelivery::ClaimedAnchoredLocalOrderedSide) {
            front_wait = 0;  // This tagged field is an anchor, not a retry deadline.
        } else {
            front_wait = static_cast<uint32_t>(std::min<uint64_t>(sat_sub_u64(front->retry_after_ms, now), UINT32_MAX));
        }
        if (front->item.as_broadcast()) {
            front_variant = 1;
        } else if (front->item.as_to_side()) {
            front_variant = 2;
        } else if (front->item.as_reliable_replay()) {
            front_variant = 3;
        } else {
            front_variant = 4;
        }
    }
    return {
        1,
        static_cast<uint32_t>(st.received_queue.len()),
        static_cast<uint32_t>(st.transmit_queue.len()),
        static_cast<uint32_t>(rx_cost),
        static_cast<uint32_t>(tx_cost),
        front_ty,
        front_priority,
        front_wait,
        static_cast<uint32_t>(ack_count),
        static_cast<uint32_t>(schema_count),
        min_priority.value_or(0),
        static_cast<uint32_t>(st.end_to_end_reliable_tx.size()),
        static_cast<uint32_t>(pending_cost),
        front_variant,
        static_cast<uint32_t>(now),
        static_cast<uint32_t>(now >> 32),
    };
}

/// Allocation-free memory counters, version 1. Values saturate at u32::MAX.
std::array<uint32_t, 16> Router::memory_counters() const {
    auto guard = state.lock();
    const RouterInner& st = *guard;
    const size_t discovery_bytes = st.discovery_bytes_used();
    size_t templates = 0;
    size_t template_bytes = 0;
    size_t chunks = 0;
    for (const auto& [side, transport] : st.side_transport) {
        (void)side;
        templates += transport->tx_templates.size() + transport->rx_templates_by_id.size();
        for (const auto& [key, t] : transport->tx_templates) {
            (void)key;
            template_bytes += rust_size::SIDE_HEADER_TEMPLATE + t.header().size();
        }
        for (const auto& [key, t] : transport->rx_templates_by_id) {
            (void)key;
            template_bytes += rust_size::SIDE_HEADER_TEMPLATE + t.header().size();
        }
    }
    for (const auto& [side, transport] : st.side_transport) {
        (void)side;
        for (const auto& [id, assembly] : transport->rx_chunks) {
            (void)id;
            for (const auto& part : assembly.received) {
                if (part) chunks += part->len();
            }
        }
    }
    size_t type_stats = 0;
    size_t type_stats_bytes = 0;
    for (const auto& [side, stats] : st.side_runtime_stats) {
        (void)side;
        type_stats += stats->data_types.size();
        for (const auto& [ty, item] : stats->data_types) {
            (void)ty;
            type_stats_bytes += rust_size::TYPE_RUNTIME_STATS_INNER + item.heap_bytes();
        }
    }
    const size_t managed = st.local_cache_bytes();
    size_t pending = 0;
    for (const auto& [id, entry] : st.end_to_end_reliable_tx) {
        (void)id;
        pending += pending_payload_cost(entry->data);
    }
    const size_t containers = st.received_queue.capacity() * rust_size::ROUTER_RX_ITEM +
                              st.transmit_queue.capacity() * rust_size::TX_QUEUED +
                              st.recent_rx.capacity() * sizeof(uint64_t);
    return {
        sat_u32(1),
        sat_u32(st.memory.max_queue_budget),
        sat_u32(st.shared_queue_bytes_used()),
        sat_u32(st.received_queue.bytes_used()),
        sat_u32(st.transmit_queue.bytes_used()),
        sat_u32(containers),
        sat_u32(st.reliable_rx_buffered_bytes()),
        sat_u32(discovery_bytes),
        sat_u32(config::schema_bytes_used()),
        sat_u32(managed),
        sat_u32(pending),
        sat_u32(templates),
        sat_u32(template_bytes),
        sat_u32(chunks),
        sat_u32(type_stats),
        sat_u32(type_stats_bytes),
    };
}

/// Export current router memory usage/layout as JSON for profiling.
std::string Router::export_memory_layout_json() const {
    std::pair<size_t, size_t> isr_rx{0, 0};
    if (isr_rx_queue) {
        if (auto snap = isr_rx_queue->snapshot()) isr_rx = *snap;
    }
    auto guard = state.lock();
    const RouterInner& st = *guard;
    const size_t discovery_bytes = st.discovery_bytes_used();
    const size_t schema_bytes = config::schema_bytes_used();
    const size_t network_variable_cache_bytes = st.local_cache_bytes();
    const bool local = routing_config::local_services(cfg.role);
    std::pair<size_t, size_t> replay{0, 0};
    if (!local) {
        replay = st.replay_counters();
    }
    const auto [replay_len, replay_bytes] = replay;
    const size_t budget = st.memory.max_queue_budget;
    std::string out;
    out += "{\"kind\":\"";
    out += local ? "router" : "relay";
    out += "\"";
    append_field(out, "shared_queue_bytes_used", st.shared_queue_bytes_used());
    append_field(out, "shared_queue_bytes_allocated", budget);
    append_field(out, "rx_queue_bytes_used", st.received_queue.bytes_used());
    append_field(out, "rx_queue_bytes_allocated", st.received_queue.max_bytes());
    append_field(out, "rx_queue_len", st.received_queue.len());
    append_field(out, "isr_rx_queue_bytes_used", isr_rx.second);
    append_field(out, "isr_rx_queue_bytes_allocated", budget);
    append_field(out, "isr_rx_queue_len", isr_rx.first);
    append_field(out, "tx_queue_bytes_used", sat_sub(st.transmit_queue.bytes_used(), replay_bytes));
    append_field(out, "tx_queue_bytes_allocated", st.transmit_queue.max_bytes());
    append_field(out, "tx_queue_len", sat_sub(st.transmit_queue.len(), replay_len));
    append_field(out, "replay_queue_bytes_used", replay_bytes);
    append_field(out, "replay_queue_bytes_allocated", budget);
    append_field(out, "replay_queue_len", replay_len);
    append_field(out, "recent_rx_bytes_used", st.recent_rx.bytes_used());
    append_field(out, "recent_rx_bytes_allocated", st.recent_rx.max_bytes());
    append_field(out, "recent_rx_len", st.recent_rx.len());
    append_field(out, "reliable_rx_buffer_bytes_used", st.reliable_rx_buffered_bytes());
    append_field(out, "reliable_rx_buffer_bytes_allocated", budget);
    append_field(out, "reliable_rx_buffer_len", st.reliable_rx_buffer_len());
    append_field(out, "discovery_bytes_used", discovery_bytes);
    append_field(out, "discovery_bytes_allocated", budget);
    append_field(out, "schema_bytes_used", schema_bytes);
    append_field(out, "schema_bytes_allocated", budget);
    append_field(out, "network_variable_cache_bytes_used", network_variable_cache_bytes);
    append_field(out, "network_variable_cache_bytes_allocated", budget);
    append_field(out, "network_variable_cache_len", st.local_cache_len());
    out += "}";
    return out;
}

/// Compute a de-dupe hash for a RouterItem: the packet ID, read from packed
/// bytes when possible, else a hash of the raw bytes.
uint64_t Router::get_hash(const RouterItem& item) {
    if (const Packet* pkt = item.as_packet()) return pkt->packet_id();
    const std::span<const uint8_t> bytes(*item.as_packed());
    auto id = wire_format::packet_id_from_wire_unchecked(bytes);
    if (id.is_ok()) return id.value();
    // Fallback: if bytes are malformed, hash raw bytes so we can still
    // dedupe identical network duplicates.
    const uint64_t h = 0x9E37'79B9'7F4A'7C15ULL;
    return packet::hash_bytes_u64(h, bytes);
}

/// Remove a hash from the ring buffer of recent RX IDs.
void Router::remove_pkt_id(const RouterItem& item) const {
    const auto remote = item_remote_origin(item);
    auto st = state.lock();
    if (remote && remote->source == st->own_source) {
        // An own frame with an origin was never recorded (see
        // `is_duplicate_local_pkt`).
        if (remote->origin.epoch != origin_epoch) {
            st->forget_rx_id(get_hash(item));
        }
    } else if (remote) {
        st->rx_replay.forget(remote->source, remote->origin);
        st->forget_rx_id(get_hash(item));
    } else {
        st->forget_rx_id(get_hash(item));
    }
}

/// The source address, origin and timestamp of an application frame
/// (`None` for frames without an origin).
std::optional<RemoteOrigin> Router::item_remote_origin(const RouterItem& item) const {
    if (const Packet* pkt = item.as_packet()) {
        const auto origin = pkt->reliable_origin();
        if (!origin) return std::nullopt;
        RemoteOrigin out;
        out.origin = *origin;
        out.source = packet::sender_address_u32(pkt->sender());
        out.timestamp_ms = pkt->timestamp();
        return out;
    }
    auto info = wire_format::peek_routing_frame_info_unchecked(std::span<const uint8_t>(*item.as_packed()));
    if (info.is_err()) return std::nullopt;
    return RemoteOrigin::of_frame(info.value());
}

/// Compute a de-dupe ID for a RouterItem and record it. Returns true if this
/// item was seen recently (and should be skipped).
Result<bool> Router::is_duplicate_pkt(const RouterItem& item) const {
    const auto origin = item_remote_origin(item);
    SEDS_TRY_ASSIGN(const ReplayVerdict verdict, rx_dedupe_with_origin(item, origin));
    return verdict != ReplayVerdict::New;
}

/// `is_duplicate_pkt` for a frame this router is originating: a frame with
/// this router's origin is new by construction and is not recorded.
Result<bool> Router::is_duplicate_local_pkt(const RouterItem& item) const {
    bool own = false;
    if (const Packet* pkt = item.as_packet()) {
        const auto origin = pkt->reliable_origin();
        own = origin.has_value() && origin->epoch == origin_epoch;
    } else {
        const std::span<const uint8_t> bytes(*item.as_packed());
        auto info = wire_format::peek_routing_frame_info_unchecked(bytes);
        if (info.is_ok()) {
            const auto origin = info.value().origin(bytes);
            own = origin.has_value() && origin->epoch == origin_epoch;
        }
    }
    if (own) {
        return false;
    }
    SEDS_TRY_ASSIGN(const ReplayVerdict verdict, rx_dedupe_with_origin(item, std::nullopt));
    return verdict != ReplayVerdict::New;
}

/// Whether `item` is new, a duplicate, or to be dropped without a receipt
/// (`Stale`). Frames with an origin are judged by their source's
/// anti-replay window; others (and `Deferred`) by the packet-ID caches.
Result<ReplayVerdict> Router::rx_dedupe_with_origin(const RouterItem& item, std::optional<RemoteOrigin> remote) const {
    auto verdict = [](bool duplicate) { return duplicate ? ReplayVerdict::Duplicate : ReplayVerdict::New; };
    std::optional<DataType> reliable_ty;
    {
        auto ty = item_data_type(item);
        if (ty.is_ok() && is_reliable_type(ty.value()) && !is_internal_control_type(ty.value())) {
            reliable_ty = ty.value();
        }
    }
    if (remote) {
        const uint64_t now = clock->now_ms();
        auto st = state.lock();
        if (remote->source == st->own_source) {
            if (remote->origin.epoch == origin_epoch) {
                // This router's own frame come back (a loop or a
                // reflection): it was delivered locally when sent.
                st->rx_replay.stats.echoes += 1;
                return ReplayVerdict::Duplicate;
            }
        } else {
            const ReplayVerdict checked = st->rx_replay.check(*remote, now);
            switch (checked) {
                case ReplayVerdict::New:
                    // Reliable receipts look delivered IDs up here.
                    if (reliable_ty) {
                        SEDS_TRY(st->push_recent_rx(get_hash(item)));
                    }
                    return ReplayVerdict::New;
                case ReplayVerdict::Deferred:
                    // No window free: fall back to the packet-ID caches below.
                    break;
                default:
                    return checked;
            }
        }
    }
    // No origin, an echo of an earlier boot of this router, or no free
    // window: by packet ID (a reliable frame also over the senders' re-send
    // window).
    const uint64_t id = get_hash(item);
    if (!reliable_ty) {
        SEDS_TRY_ASSIGN(const bool duplicate, is_duplicate_packet_id_windowed(id, false));
        return verdict(duplicate);
    }
    const uint32_t key = reliable_ty->as_u32();
    auto seen = [&](const RouterInner& st) {
        // 0 marks an empty or forgotten slot, never a match.
        if (id == 0) return false;
        for (const auto& [t, ids] : st.ordered_rx_last) {
            if (t == key && std::find(ids.begin(), ids.end(), id) != ids.end()) return true;
        }
        return false;
    };
    {
        auto st = state.lock();
        if (seen(*st)) {
            return ReplayVerdict::Duplicate;
        }
    }
    SEDS_TRY_ASSIGN(const bool duplicate, is_duplicate_packet_id_windowed(id, true));
    if (!duplicate) {
        auto st = state.lock();
        auto& last = st->ordered_rx_last;
        auto found = std::find_if(last.begin(), last.end(), [&](const auto& row) { return row.first == key; });
        if (found != last.end()) {
            auto& ids = found->second;
            std::memmove(ids.data() + 1, ids.data(), (config::ORDERED_RX_HISTORY - 1) * sizeof(uint64_t));
            ids[0] = id;
        } else {
            // The longest-known stream is forgotten first.
            if (last.size() >= config::ORDERED_RX_STREAMS) {
                last.erase(last.begin());
            }
            std::array<uint64_t, config::ORDERED_RX_HISTORY> ids{};
            ids[0] = id;
            last.emplace_back(key, ids);
        }
    }
    return verdict(duplicate);
}

Result<bool> Router::is_duplicate_packet_id(uint64_t id) const { return is_duplicate_packet_id_windowed(id, false); }

/// The senders' whole re-send window (every retry plus a second of margin),
/// over which a reliable end-to-end duplicate is recognised.
uint64_t Router::e2e_rx_window_ms() {
    // The sender's retry tuning is not known here: cover this node's own and
    // at least E2E_RX_WINDOW_MIN_MS.
    const uint64_t retries = sat_add_u64(static_cast<uint64_t>(config::runtime_reliable_max_retries()), 1);
    return std::max(sat_add_u64(sat_mul_u64(config::runtime_reliable_retransmit_ms(), retries), 1'000),
                    config::E2E_RX_WINDOW_MIN_MS);
}

/// `windowed`: a reliable end-to-end packet, also remembered for the
/// senders' re-send window in `E2E_RX_SEEN_SLOTS` entries.
Result<bool> Router::is_duplicate_packet_id_windowed(uint64_t id, bool windowed) const {
    const uint64_t now = clock->now_ms();
    const uint64_t window = e2e_rx_window_ms();
    auto st = state.lock();
    if (windowed) {
        while (const auto* front = st->e2e_rx_seen.front()) {
            if (sat_sub_u64(now, front->second) <= window) break;
            st->e2e_rx_seen.pop_front();
        }
    }
    bool duplicate = st->recent_rx.contains_id(id);
    if (!duplicate) {
        auto route = st->reliable_return_routes.find(id);
        duplicate = route != st->reliable_return_routes.end() && route->second.delivery_completed;
    }
    if (!duplicate && windowed) {
        for (const auto& [seen, at] : st->e2e_rx_seen) {
            (void)at;
            if (seen == id) {
                duplicate = true;
                break;
            }
        }
    }
    if (duplicate) {
        return true;
    }
    SEDS_TRY(st->push_recent_rx(id));
    if (windowed) {
        if (st->e2e_rx_seen.len() >= config::E2E_RX_SEEN_SLOTS) {
            st->e2e_rx_seen.pop_front();
        }
        st->e2e_rx_seen.push_back({id, now});
    }
    return false;
}

}  // namespace sedsnet::router
