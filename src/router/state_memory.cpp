// Port of src/router/state_memory.rs: `RouterInner` memory accounting (byte
// costs, side chunks and shared queue room). Every charge uses the Rust
// layout sizes of router/rust_sizes.hpp.
#include "router.hpp"

#include "../config.hpp"
#include "message_meta.hpp"

namespace sedsnet::router {

size_t RouterInner::topology_board_byte_cost(const discovery::TopologyBoardNode& board) {
    size_t timesync = 0;
    for (const std::string& s : board.reachable_timesync_sources) timesync += s.size();
    size_t connections = 0;
    for (const std::string& s : board.connections) connections += s.size();
    return sat_add(sat_add(sat_add(board.sender_id.size(), board.reachable_endpoints.size() * rust_size::DATA_ENDPOINT),
                           timesync),
                   connections);
}

size_t RouterInner::discovery_sender_byte_cost(std::string_view sender, const DiscoverySenderState& state) {
    size_t timesync = 0;
    for (const std::string& s : state.reachable_timesync_sources) timesync += s.size();
    size_t advertised_timesync = 0;
    for (const std::string& s : state.advertised_reachable_timesync_sources) advertised_timesync += s.size();
    size_t boards = 0;
    for (const discovery::TopologyBoardNode& board : *state.topology_boards) boards += topology_board_byte_cost(board);
    size_t cost = sender.size();
    cost = sat_add(cost, state.reachable.size() * rust_size::DATA_ENDPOINT);
    cost = sat_add(cost, state.advertised_reachable.size() * rust_size::DATA_ENDPOINT);
    cost = sat_add(cost, state.reachable_network_variables.size() * rust_size::DATA_TYPE);
    cost = sat_add(cost, timesync);
    cost = sat_add(cost, advertised_timesync);
    cost = sat_add(cost, boards);
    return sat_add(cost, rust_size::allocation_bytes(rust_size::DISCOVERY_SENDER_STATE));
}

size_t RouterInner::discovery_route_byte_cost(RouterSideId side, const DiscoverySideState& route) {
    size_t timesync = 0;
    for (const std::string& s : route.reachable_timesync_sources) timesync += s.size();
    size_t announcers = 0;
    for (const auto& [sender, state] : route.announcers) announcers += discovery_sender_byte_cost(sender, *state);
    size_t cost = rust_size::USIZE;
    cost = sat_add(cost, rust_size::DISCOVERY_SIDE_STATE);
    cost = sat_add(cost, route.reachable.size() * rust_size::DATA_ENDPOINT);
    cost = sat_add(cost, route.reachable_network_variables.size() * rust_size::DATA_TYPE);
    cost = sat_add(cost, route.requested_network_variables.size() * rust_size::MANAGED_VARIABLE_SUBSCRIPTION);
    cost = sat_add(cost, timesync);
    cost = sat_add(cost, announcers);
    return sat_add(cost, sat_sub(side, side));
}

size_t RouterInner::discovery_bytes_used() const { return discovery_routes.byte_cost(); }

size_t RouterInner::reliable_rx_buffered_bytes() const {
    size_t total = 0;
    for (const auto& [key, state] : reliable_rx) {
        size_t bytes = 0;
        for (const auto& [seq, buffered] : state.buffered) bytes += rust_size::SHARED_BYTES + buffered.len();
        // Charge the added tag/token on every RX row, including ordinary
        // traffic, plus the finite reserved Schema protocol row.
        const bool reserved_row =
            is_bound_network_control(DataType(key.second)) && state.control_mode != ControlRxMode::HopWindow;
        total += sat_add(sat_add(bytes, CONTROL_RX_TAG_LOGICAL_BYTES),
                         sat_mul(static_cast<size_t>(reserved_row), CONTROL_RX_ROW_LOGICAL_BYTES));
    }
    return total;
}

size_t RouterInner::reliable_rx_buffer_len() const {
    size_t total = 0;
    for (const auto& [key, state] : reliable_rx) total += state.buffered.size();
    return total;
}

size_t RouterInner::side_chunk_bytes_used() const {
    size_t total = 0;
    for (const auto& [side, transport] : side_transport) total += transport->rx_chunk_bytes;
    return total;
}

bool RouterInner::discard_side_chunk(RouterSideId side, uint32_t id) {
    auto it = side_transport.find(side);
    return it != side_transport.end() && it->second->take_chunk(id, true).has_value();
}

bool RouterInner::reclaim_oldest_side_chunk(std::optional<std::pair<RouterSideId, uint32_t>> keep) {
    std::optional<std::pair<RouterSideId, uint32_t>> victim;
    uint64_t time = UINT64_MAX;
    for (const auto& [side, state] : side_transport) {
        std::optional<uint32_t> preserved;
        if (keep && keep->first == side) preserved = keep->second;
        if (auto oldest = side_transport::SideChunkAssembly::oldest(state->rx_chunks, preserved)) {
            const auto [id, seen] = *oldest;
            if (!victim || seen < time) {
                time = seen;
                victim = std::make_pair(side, id);
            }
        }
    }
    if (!victim) return false;
    return discard_side_chunk(victim->first, victim->second);
}

bool RouterInner::reclaim_unannounced_incomplete_chunk() {
    // A known peer's active catalog stays protected. Unknown-peer partial
    // transfers are retryable and must yield before accepted transit is
    // evicted merely to publish required network metadata.
    std::optional<std::tuple<uint64_t, RouterSideId, uint32_t>> victim;
    for (const auto& [side, state] : side_transport) {
        const DiscoverySideState* route = discovery_routes.find(side);
        if (route != nullptr && !route->announcers.empty()) continue;
        for (const auto& [id, assembly] : state->rx_chunks) {
            if (assembly.total == 0 || assembly.received_count == 0 || assembly.received_count >= assembly.total) {
                continue;
            }
            const auto candidate = std::make_tuple(assembly.last_seen_ms, side, id);
            if (!victim || candidate < *victim) victim = candidate;
        }
    }
    if (!victim) return false;
    return discard_side_chunk(std::get<1>(*victim), std::get<2>(*victim));
}

size_t RouterInner::side_chunk_admission_budget(size_t protected_bytes) const {
    // Incomplete ingress shares headroom with inline queue admission,
    // reusing the initial queue allowance without changing memory or
    // priorities.
    const size_t inline_credit = sat_add(
        sat_add(sat_add(rust_size::TX_QUEUED, config::STACK_PAYLOAD_SIZE), local_address.hostname.len()),
        rust_size::DATA_ENDPOINT);
    // Do not reserve most of an already metadata-constrained budget.
    const size_t spendable = sat_sub(memory.max_queue_budget, protected_bytes);
    const size_t local_credit =
        inline_credit <= spendable / 2 ? std::min(inline_credit, memory.starting_queue_size) : 0;
    return sat_sub(memory.max_queue_budget, local_credit);
}

Result<void> RouterInner::make_side_chunk_room(RouterSideId side, uint32_t id, uint16_t index, uint16_t total,
                                               size_t payload_len) {
    const size_t protected_bytes = protected_metadata_bytes_used();
    const size_t admission_budget = side_chunk_admission_budget(protected_bytes);
    const size_t budget = sat_sub(admission_budget, protected_bytes);
    auto st_it = side_transport.find(side);
    if (st_it == side_transport.end()) return Err(TelemetryError::BadArg());
    SideTransportState& state = *st_it->second;
    std::optional<uint16_t> existing;
    if (auto it = state.rx_chunks.find(id); it != state.rx_chunks.end()) existing = it->second.total;
    if (existing && *existing != 0 && *existing != total) {
        (void)state.take_chunk(id, true);
        return Err(TelemetryError::Unpack("side chunk total mismatch"));
    }
    const size_t before = state.rx_chunks.size();
    auto room = side_transport::SideChunkAssembly::make_room(state.rx_chunks, state.rx_chunk_bytes, id, index, total,
                                                             payload_len, budget);
    if (before != state.rx_chunks.size()) {
        const uint64_t reclaimed = static_cast<uint64_t>(before - state.rx_chunks.size());
        const uint64_t sum = static_cast<uint64_t>(state.rx_chunk_reclaims) + static_cast<uint32_t>(reclaimed);
        state.rx_chunk_reclaims = sum > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(sum);
    }
    if (room.is_err()) return Err(std::move(room).error());
    const size_t cost = room.value();
    if (cost == 0) return Ok();
    if (!existing && state.rx_chunks.size() >= 4) {
        if (auto oldest = side_transport::SideChunkAssembly::oldest(state.rx_chunks, std::nullopt)) {
            (void)state.take_chunk(oldest->first, true);
        }
    }
    while (sat_add(shared_queue_bytes_used(), cost) > admission_budget) {
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
        if (auto owner = bulk_loads(199).queue_victim(std::nullopt)) {
            if (reclaim_bulk_from(*owner, 199, std::nullopt)) continue;
        }
#endif
        if (reclaim_oldest_side_chunk(std::make_pair(side, id))) continue;
        // The sender retries this fragment, not the earlier accepted ones.
        // Keep the bounded partial assembly while protected queues drain.
        return Err(TelemetryError::Io("memory pressure"));
    }
    return Ok();
}

size_t RouterInner::first_offer_bytes_used() const {
    size_t total = 0;
    for (const auto& [key, stream] : reliable_tx) {
        for (const auto& [seq, sent] : stream.sent) {
            if (first_hop_offer_pending(sent.first_offer)) {
                total = sat_add(sat_add(total, sent.bytes.len()), rust_size::RELIABLE_SENT + 3 * rust_size::USIZE);
            }
        }
    }
    return total;
}

#if SEDSNET_FEATURE_STD
size_t RouterInner::protected_metadata_bytes_used() const {
    auto schema = []() { return config::schema_bytes_used(); };
    return protected_metadata_bytes_with_schema(schema);
}

size_t RouterInner::protected_metadata_bytes_with_schema(DynFnMut<size_t()> schema_bytes) const {
    size_t codec_bytes = 0;
    for (const auto& [side, transport] : side_transport) codec_bytes += transport->payload_codec.heap_bytes();
    size_t completion_bytes = 0;
    for (const auto& [id, sent] : end_to_end_reliable_tx) {
        completion_bytes +=
            PENDING_TYPE_METADATA_BYTES + static_cast<size_t>(sent->completion_epoch != 0) * sizeof(uint64_t);
    }
    const size_t return_route_growth =
        sat_mul(reliable_return_routes.size(), RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES);
    const size_t metadata =
        sat_add(sat_add(sat_add(recent_rx.max_bytes(), reliable_rx_buffered_bytes()), schema_bytes()),
                discovery_bytes_used());
    return sat_add(sat_add(sat_add(sat_add(codec_bytes, first_offer_bytes_used()), completion_bytes),
                           return_route_growth),
                   metadata);
}
#else
size_t RouterInner::protected_metadata_bytes_used() const {
    size_t codec_bytes = 0;
    for (const auto& [side, transport] : side_transport) codec_bytes += transport->payload_codec.heap_bytes();
    const size_t completion_bytes = 0;
    const size_t return_route_growth =
        sat_mul(reliable_return_routes.size(), RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES);
    const size_t metadata =
        sat_add(sat_add(sat_add(recent_rx.max_bytes(), reliable_rx_buffered_bytes()), config::schema_bytes_used()),
                discovery_bytes_used());
    return sat_add(sat_add(sat_add(sat_add(codec_bytes, first_offer_bytes_used()), completion_bytes),
                           return_route_growth),
                   metadata);
}
#endif

size_t RouterInner::shared_queue_bytes_used() const {
    return sat_add(sat_add(sat_add(sat_add(received_queue.bytes_used(), transmit_queue.bytes_used()),
                                   side_chunk_bytes_used()),
                           protected_metadata_bytes_used()),
                   codec_reserved_bytes);
}

bool RouterInner::classify_transmit_disposable(const TxQueued& item) {
    // A reliable original can be its payload's only owner before its first
    // dispatch. Only replay markers have a separately retained retry record.
    const RouterItem* data = item.item.data();
    if (data == nullptr) return true;
    if (const Packet* pkt = data->as_packet()) {
        return is_internal_control_type(pkt->data_type()) ||
               (!is_reliable_type(pkt->data_type()) && pkt->wire_target_senders().empty());
    }
    auto verdict = shared_bytes::with_slice(*data->as_packed(), [](std::span<const uint8_t> view) {
        auto frame = wire_format::peek_routing_frame_info_unchecked(view);
        if (frame.is_err()) return true;
        const DataType ty = frame->envelope.ty;
        return is_internal_control_type(ty) ||
               (!is_reliable_type(ty) && !frame->reliable.has_value() && frame->envelope.target_senders().empty());
    });
    return verdict.is_ok() ? verdict.value() : false;
}

std::optional<size_t> RouterInner::transmit_eviction_candidate(const BoundedDeque<TxQueued>& queue) {
    // min_by_key((priority, Reverse(index))): the lowest priority, and the
    // newest such item.
    std::optional<size_t> best;
    uint8_t best_priority = 0;
    size_t index = 0;
    for (const TxQueued& queued : queue.iter()) {
        if ((queued.disposable & TX_DISPOSABLE) != 0) {
            if (!best || queued.priority < best_priority || (queued.priority == best_priority && index > *best)) {
                best = index;
                best_priority = queued.priority;
            }
        }
        index += 1;
    }
    return best;
}

bool RouterInner::pop_shared_queue_item(RouterQueueKind preferred) {
    switch (preferred) {
        case RouterQueueKind::Received:
            // RX and TX queues are stored in descending priority order. When
            // the shared byte budget is exhausted, evict from the tail.
            return received_queue.pop_lowest_priority().has_value();
        case RouterQueueKind::Transmit: {
            const std::optional<size_t> index = transmit_eviction_candidate(transmit_queue);
            if (!index) return false;
            std::optional<TxQueued> item = transmit_queue.remove_pos(*index);
            if (!item) return false;
            schema_response_owner_lost(discovery_side_throttle, schema_response_owner(item->item));
            if (auto key = item->item.replay_marker_key()) {
                set_replay_queued(reliable_tx, end_to_end_reliable_tx, *key, false);
            }
            return true;
        }
    }
    return false;
}

std::optional<RouterQueueKind> RouterInner::lower_priority_shared_queue(uint8_t incoming_priority) const {
    std::optional<std::pair<RouterQueueKind, uint8_t>> received;
    if (auto p = received_queue.lowest_priority([](const RouterRxItem& queued) { return queued.priority; })) {
        received = std::make_pair(RouterQueueKind::Received, *p);
    }
    std::optional<std::pair<RouterQueueKind, uint8_t>> transmit;
    for (const TxQueued& queued : transmit_queue.iter()) {
        if ((queued.disposable & TX_DISPOSABLE) == 0) continue;
        if (!transmit || queued.priority < transmit->second) {
            transmit = std::make_pair(RouterQueueKind::Transmit, queued.priority);
        }
    }
    std::optional<std::pair<RouterQueueKind, uint8_t>> best;
    for (const auto& candidate : {received, transmit}) {
        if (!candidate) continue;
        const uint8_t priority = candidate->second;
        if (!(priority < incoming_priority || (incoming_priority != 254 && priority == incoming_priority))) continue;
        const int rank = candidate->first == RouterQueueKind::Received ? 0 : 1;
        if (!best || priority < best->second ||
            (priority == best->second && rank < (best->first == RouterQueueKind::Received ? 0 : 1))) {
            best = candidate;
        }
    }
    if (!best) return std::nullopt;
    return best->first;
}

Result<void> RouterInner::make_shared_queue_room(size_t incoming_cost, uint8_t incoming_priority,
                                                 const RouterItem* _incoming) {
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
    return make_shared_queue_room_classified(incoming_cost, incoming_priority, _incoming, std::nullopt);
#else
    return make_shared_queue_room_inner(incoming_cost, incoming_priority, _incoming);
#endif
}

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
Result<void> RouterInner::make_shared_queue_room_classified(size_t incoming_cost, uint8_t incoming_priority,
                                                            const RouterItem* _incoming,
                                                            std::optional<std::optional<uint32_t>> incoming_owner) {
    return make_shared_queue_room_inner(incoming_cost, incoming_priority, _incoming, incoming_owner);
}
#endif

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
Result<void> RouterInner::make_shared_queue_room_inner(size_t incoming_cost, uint8_t incoming_priority,
                                                       const RouterItem* _incoming,
                                                       std::optional<std::optional<uint32_t>> incoming_owner) {
#else
Result<void> RouterInner::make_shared_queue_room_inner(size_t incoming_cost, uint8_t incoming_priority,
                                                       const RouterItem* _incoming) {
#endif
    if (incoming_cost > memory.max_queue_budget) {
        return Err(TelemetryError::PacketTooLarge("Item exceeds maximum shared queue budget"));
    }

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
    std::optional<std::optional<uint32_t>> fair_victim;
    std::optional<std::optional<uint32_t>> incoming_class;
#endif
    while (sat_add(shared_queue_bytes_used(), incoming_cost) > memory.max_queue_budget) {
        if (reclaim_codec_metadata()) continue;

        // Only a positively known network-maintenance packet gets this
        // preference; generic P2P payloads and opaque/metadata-only callers
        // keep the original admission policy.
        if (incoming_priority >= 200 && _incoming != nullptr) {
            const Packet* packet = _incoming->as_packet();
            const bool maintenance = packet != nullptr && is_internal_control_type(packet->data_type()) &&
                                     packet->data_type() != DataType::P2P_MESSAGE;
            if (maintenance && reclaim_unannounced_incomplete_chunk()) continue;
        }
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
        {
            // The incoming item's class cannot change during this call.
            if (!incoming_class) {
                if (incoming_owner) {
                    incoming_class = *incoming_owner;
                } else {
                    incoming_class = _incoming != nullptr ? fair_bulk_owner(*_incoming, incoming_priority)
                                                          : std::optional<uint32_t>();
                }
            }
            const std::optional<uint32_t> incoming = *incoming_class;
            std::optional<QueueSummaries> scan;
            if (!fair_victim) {
                auto [victim, single] =
                    bulk_scan_victim(incoming_priority < 199 ? incoming_priority : uint8_t{199}, incoming);
                scan = single;
                fair_victim = victim;
            }
            const std::optional<uint32_t> victim = *fair_victim;
            std::optional<uint32_t> incoming_stream;
            if (incoming == victim && victim.has_value() && _incoming != nullptr) {
                incoming_stream = bulk_stream(*_incoming);
            }
            // The summaries describe the unchanged queues: with one owner's
            // bulk per queue they already name the victim.
            std::optional<std::optional<std::pair<RouterQueueKind, size_t>>> scanned;
            if (scan && victim) {
                const BulkVictimScan summary_scan = summary_victim_scan(*victim, *scan);
                if (auto stream = single_owner_stream(summary_scan, incoming_stream)) {
                    if (auto positions = summary_scan.positions(*stream)) {
                        scanned = pick_bulk_victim((*positions)[0], (*positions)[1]);
                    }
                }
            }
            bool reclaimed = false;
            if (victim && scanned) {
                reclaimed = remove_bulk_victim(*scanned);
            } else if (victim) {
                reclaimed = reclaim_bulk_from(*victim, incoming_priority < 199 ? incoming_priority : uint8_t{199},
                                              incoming_stream);
            }
            if (reclaimed) continue;
            if (incoming.has_value()) return Err(TelemetryError::Io("shared priority queue saturated"));
        }
#endif
        const std::optional<RouterQueueKind> victim = lower_priority_shared_queue(incoming_priority);
        if (!victim) {
            if (incoming_priority >= 200 && reclaim_oldest_side_chunk(std::nullopt)) continue;
            return Err(TelemetryError::Io("shared priority queue saturated"));
        }
        if (!pop_shared_queue_item(*victim)) {
            return Err(TelemetryError::PacketTooLarge("Item exceeds maximum shared queue budget"));
        }
    }

    return Ok();
}

}  // namespace sedsnet::router
