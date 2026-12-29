// Port of src/router/forwarded_receipts.rs: forwarded receipt replay and
// end-to-end satisfied-side filtering.
#include "small_map.hpp"
#include <algorithm>
#include "platform.hpp"
#include <cinttypes>
#include <cstdio>
#include <set>
#include <string>

#include "router.hpp"

namespace sedsnet::router {

namespace {

Result<Packet> end_to_end_ack_packet(const Router& self, uint64_t packet_id) {
    uint8_t id_bytes[8];
    for (size_t i = 0; i < 8; ++i) id_bytes[i] = static_cast<uint8_t>(packet_id >> (8 * i));
    return Packet::new_local(DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_owned(),
                             SharedStr(self.encode_end_to_end_ack_sender()), self.packet_timestamp_ms(),
                             config::StandardSmallPayload::make(std::span<const uint8_t>(id_bytes, 8)));
}

bool is_urgent_or_abort(DataType ty) { return type_is_urgent(ty) || ty.as_str().view() == "ABORT"; }

}  // namespace

/// A duplicate of a reliable frame arrived from `src` and every destination
/// owner behind this relay has already acknowledged it (the forwarded-receipt
/// cache): the receipt on its way back was lost. Send the cached receipts back
/// toward the sender, at most once per reliable retransmit interval and
/// `FORWARDED_RECEIPT_REPLAY_MAX` times per packet.
Result<void> Router::replay_forwarded_receipts(const RouterItem& data, RouterSideId src, bool called_from_queue) const {
    if (!cfg.reliable_enabled()) return Ok();
    auto ty_result = item_data_type(data);
    if (ty_result.is_err()) return Ok();
    DataType ty = ty_result.value();
    if (!is_reliable_type(ty) || is_internal_control_type(ty)) return Ok();
    uint64_t packet_id;
    std::string sender;
    if (const Packet* pkt = data.as_packet()) {
        packet_id = pkt->packet_id();
        sender = std::string(pkt->sender());
    } else {
        std::span<const uint8_t> bytes = data.as_packed()->span();
        auto id = wire_format::packet_id_from_wire_unchecked(bytes);
        if (id.is_err()) return Ok();
        auto unpacked = unpack_packet_for_role(bytes);
        if (unpacked.is_err()) return Ok();
        packet_id = id.value();
        sender = std::string(unpacked.value().sender());
    }
    auto route_info = item_route_info(data);
    if (route_info.is_err()) return Ok();
    const EndpointList& eps = route_info.value().first;
    std::vector<uint64_t> owners;
    uint64_t publisher_hash;
    {
        auto st = state.lock();
        {
            const auto& cache = st->forwarded_receipts.get();
            if (!cache) return Ok();
            auto found = cache->destinations.find(packet_id);
            if (found == cache->destinations.end() || found->second.empty()) return Ok();
            for (uint64_t owner : found->second) {
                if (owners.size() >= FORWARDED_RECEIPT_REPLAY_OWNERS) break;
                owners.push_back(owner);
            }
        }
        std::vector<RouterSideId> others;
        for (const auto& [side, route] : st->discovery_routes.get()) {
            if (side != src) others.push_back(side);
        }
        if (others.empty() ||
            !filter_end_to_end_satisfied_sides_locked(st.get(), data, std::move(others),
                                                      std::span<const DataEndpoint>(eps.begin(), eps.size()), ty)
                 .empty()) {
            return Ok();
        }
        uint64_t now = clock->now_ms();
        auto& cache_ptr = st->forwarded_receipts.get_mut();
        if (!cache_ptr) SEDSNET_PANIC("checked cache");  // expect("checked cache")
        ForwardedReceiptCache& cache = *cache_ptr;
        std::pair<uint64_t, uint8_t> last_count{0, 0};
        auto replay = cache.replays.find(packet_id);
        if (replay != cache.replays.end()) last_count = replay->second;
        auto [last, count] = last_count;
        if (count >= FORWARDED_RECEIPT_REPLAY_MAX ||
            (count > 0 && sat_sub_u64(now, last) < config::runtime_reliable_retransmit_ms())) {
            return Ok();
        }
        cache.replays[packet_id] = std::make_pair(now, static_cast<uint8_t>(count + 1));
        publisher_hash = sender_hash(canonical_sender_locked(st.get(), sender));
    }
    for (uint64_t owner : owners) {
        SEDS_TRY_ASSIGN(Packet ack_packet, end_to_end_ack_packet(*this, packet_id));
        // The owner's identity first, as in the receipt it sent; the publisher
        // second, as `build_end_to_end_ack_data` does.
        const uint64_t contract[2] = {owner, publisher_hash};
        SEDS_TRY_ASSIGN(RouterItem ack, attach_wire_contract_to_item(RouterItem::from_packet(std::move(ack_packet)),
                                                                     std::span<const uint64_t>(contract, 2)));
        SEDS_TRY(emit_internal_tx(RouterTxItem::ToSide{std::nullopt, src, std::move(ack)}, true, called_from_queue));
    }
    return Ok();
}

/// For a transport that queues frames itself (a radio or CAN driver queue):
/// `true` when `frame`, a reliable end-to-end copy this router handed to
/// `side`, no longer needs sending because every destination owner behind
/// that side has acknowledged it meanwhile. Call just before the physical
/// write and drop the frame when `true`. Frames that are not reliable
/// end-to-end copies, or cannot be parsed, return `false`.
bool Router::relayed_frame_satisfied(RouterSideId side, std::span<const uint8_t> frame) const {
    auto decoded = decode_side_transport_frame(side, frame);
    if (decoded.is_err() || !decoded.value()) return false;
    RouterItem data = RouterItem::from_packed(std::move(*decoded.value()));
    auto ty = item_data_type(data);
    if (ty.is_err()) return false;
    return is_reliable_type(ty.value()) && relayed_copy_satisfied(side, data, ty.value());
}

bool Router::relayed_copy_satisfied(RouterSideId side, const RouterItem& data, DataType ty) const {
    auto route_info = item_route_info(data);
    if (route_info.is_err()) return false;
    const EndpointList& eps = route_info.value().first;
    auto st = state.lock();
    if (!st->forwarded_receipts.get()) return false;
    return filter_end_to_end_satisfied_sides_locked(st.get(), data, std::vector<RouterSideId>{side},
                                                    std::span<const DataEndpoint>(eps.begin(), eps.size()), ty)
        .empty();
}

std::vector<RouterSideId> Router::filter_end_to_end_satisfied_sides_locked(const RouterInner& st,
                                                                          const RouterItem& data,
                                                                          std::vector<RouterSideId> sides,
                                                                          std::span<const DataEndpoint> eps,
                                                                          DataType ty) const {
    if (!is_reliable_type(ty)) return sides;
    {
        auto target = reliable_control_target_packet_id(data);
        if (target.is_ok() && target.value().has_value()) return sides;
    }
    uint64_t packet_id;
    if (const Packet* pkt = data.as_packet()) {
        packet_id = pkt->packet_id();
    } else {
        auto id = wire_format::packet_id_from_wire_unchecked(data.as_packed()->span());
        if (id.is_err()) return sides;  // including Unpack("reliable control frame")
        packet_id = id.value();
    }
    const auto& cache = st.forwarded_receipts.get();
    if (!cache) return sides;
    auto acked_it = cache->destinations.find(packet_id);
    if (acked_it == cache->destinations.end()) return sides;
    const OrdSet<uint64_t>& acked = acked_it->second;
    uint64_t now_ms = clock->now_ms();
    std::vector<RouterSideId> filtered;
    for (RouterSideId side : sides) {
        const DiscoverySideState* route = st.discovery_routes.find(side);
        if (route == nullptr) {
            filtered.push_back(side);
            continue;
        }
        bool still_pending = false;
        bool had_destination_board = false;
        for (const auto& [name, sender_state] : route->announcers) {
            if (sat_sub_u64(now_ms, sender_state->last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
            for (const discovery::TopologyBoardNode& board : *sender_state->topology_boards) {
                if (!is_end_to_end_destination_sender(board.sender_id)) continue;
                had_destination_board = true;
                uint64_t board_hash = sender_hash(board.sender_id);
                if (acked.count(board_hash) != 0) continue;
                // Endpoint overlap or not: keep forwarding while any discovered
                // destination sender for this packet remains unacked, even if
                // topology/schema metadata changed for new packets.
                still_pending = true;
                break;
            }
            if (still_pending) break;
        }
        if (still_pending || !had_destination_board) filtered.push_back(side);
    }
    (void)eps;
    return filtered;
}

void Router::reconcile_forwarded_receipts_locked(RouterInner& st) const {
    if (!st.forwarded_receipts.get()) return;
    OrdSet<uint64_t> active_senders;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        for (const auto& [name, sender_state] : route.announcers) {
            for (const discovery::TopologyBoardNode& board : *sender_state->topology_boards) {
                if (is_end_to_end_destination_sender(board.sender_id)) active_senders.insert(sender_hash(board.sender_id));
            }
        }
    }
    auto& cache_ptr = st.forwarded_receipts.get_mut();
    if (!cache_ptr) SEDSNET_PANIC("checked cache");  // expect("checked cache")
    ForwardedReceiptCache& cache = *cache_ptr;
    for (auto it = cache.destinations.begin(); it != cache.destinations.end();) {
        OrdSet<uint64_t>& acked = it->second;
        erase_if(acked, [&](uint64_t sender) { return active_senders.count(sender) == 0; });
        if (acked.empty()) {
            it = cache.destinations.erase(it);
        } else {
            ++it;
        }
    }
    erase_if(cache.replays, [&](const auto& entry) { return cache.destinations.count(entry.first) == 0; });
}

Result<bool> Router::register_end_to_end_reliable_tx(const RouterItem& data,
                                                     std::optional<OrdMap<uint64_t, RouterSideId>> destinations) const {
    uint64_t packet_id = get_hash(data);
#if SEDSNET_FEATURE_STD
    uint64_t completion_epoch = retry_birth();
#endif
    uint64_t now_ms = clock->now_ms();
    DataType ty;
    if (const Packet* pkt = data.as_packet()) {
        ty = pkt->data_type();
    } else {
        SEDS_TRY_ASSIGN(wire_format::RoutingEnvelope env,
                        wire_format::peek_routing_envelope_unchecked(data.as_packed()->span()));
        ty = env.ty;
    }
    auto st = state.lock();
    OrdMap<uint64_t, RouterSideId> pending_destinations;
    if (destinations) {
        pending_destinations = std::move(*destinations);
    } else {
        SEDS_TRY_ASSIGN(pending_destinations,
                        expected_end_to_end_destinations_locked(st.get(), data, std::nullopt, false, false));
    }
    // Callers pass the destination map used to construct this frozen
    // contract. Re-filtering the same map allocates owner scratch and
    // instantiates a second tree-extraction path on small MCUs.
    bool frozen;
    if (const Packet* pkt = data.as_packet()) {
        frozen = !pkt->wire_target_senders().empty();
    } else {
        SEDS_TRY_ASSIGN(wire_format::RoutingEnvelope env,
                        wire_format::peek_routing_envelope_unchecked(data.as_packed()->span()));
        frozen = env.target_sender_count() != 0;
    }
    filter_trackable_end_to_end_destinations_locked(st.get(), ty, pending_destinations, frozen);
    bool tracked_destinations = !pending_destinations.empty();
    {
        auto existing = st->end_to_end_reliable_tx.find(packet_id);
        if (existing != st->end_to_end_reliable_tx.end()) return !existing->second->waiting_for_predecessor;
    }
    // Never evict an unacknowledged predecessor to admit a newer message.
    if (st->end_to_end_reliable_tx.size() >= std::max<size_t>(config::runtime_reliable_max_end_to_end_pending(), 1)) {
        return Err(TelemetryError::Io("reliable window full"));
    }
#if SEDSNET_FEATURE_STD
    if (sat_add(sat_add(st->shared_queue_bytes_used(), PENDING_TYPE_METADATA_BYTES),
                static_cast<size_t>(completion_epoch != 0) * sizeof(uint64_t)) > st->memory.max_queue_budget) {
        return Err(TelemetryError::Io("memory pressure"));
    }
#endif
    std::optional<uint32_t> ordered_type;
    if (reliable_mode(ty) == ReliableMode::Ordered) ordered_type = ty.as_u32();
    bool waiting_for_predecessor = false;
    if (ordered_type) {
        for (const auto& [id, sent] : st->end_to_end_reliable_tx) {
            if (sent->ordered_type == ordered_type) {
                waiting_for_predecessor = true;
                break;
            }
        }
    }
#if SEDSNET_FEATURE_STD
    if (reliable_trace_enabled()) {
        std::string targets = "{";
        bool first = true;
        for (const auto& [owner, side] : pending_destinations) {
            if (!first) targets += ", ";
            first = false;
            targets += std::to_string(owner) + ": " + std::to_string(side);
        }
        targets += "}";
        std::fprintf(stderr, "[sedsnet-reliable] register time=%" PRIu64 " type=%" PRIu32 " id=0x%" PRIx64
                             " waiting=%s targets=%s\n",
                     now_ms, ty.as_u32(), packet_id, waiting_for_predecessor ? "true" : "false", targets.c_str());
    }
#endif
    RouterItem retained;
    if (const SharedBytes* bytes = data.as_packed()) {
        SEDS_TRY_ASSIGN(std::optional<sedsnet::SharedSlice<uint8_t>> raw,
                        wire_format::payload_encoding_for_retention(bytes->span(), st->memory.max_queue_budget));
        retained = RouterItem::from_packed(raw ? shared_bytes::convert<SharedBytes>(std::move(*raw)) : *bytes);
    } else {
        retained = data;
    }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(retained.park_for_queue());
#endif
    EndToEndReliableSent record;
#if SEDSNET_FEATURE_STD
    record.completion_epoch = completion_epoch;
    record.pending_type = ty.as_u32();
#endif
    record.ordered_type = ordered_type;
    record.waiting_for_predecessor = waiting_for_predecessor;
    record.data = std::move(retained);
    record.pending_destinations = std::move(pending_destinations);
    record.tracked_destinations = tracked_destinations;
    record.last_send_ms = now_ms;
    record.retries = 0;
    record.queued = false;
    SEDS_TRY_ASSIGN(std::unique_ptr<EndToEndReliableSent> sent, EndToEndReliableSent::try_box(std::move(record)));
    remember_end_to_end_reliable_tx_locked(st.get(), packet_id);
    st->end_to_end_reliable_tx.insert_or_assign(packet_id, std::move(sent));
    return !waiting_for_predecessor;
}

#if SEDSNET_FEATURE_STD
/// An urgent-class item (see `set_type_scheduling_class`) or any type named
/// `ABORT`.
bool Router::is_urgent_item(const RouterItem& data) {
    auto ty = item_data_type(data);
    return ty.is_ok() && is_urgent_or_abort(ty.value());
}
#endif

/// Completes one pending end-to-end reliable send this router originated when
/// the application holds other proof of delivery. Its retries stop and
/// ordered successors are released; copies already handed to a transport
/// still go out. Urgent types (ABORT) and any type named `ABORT` are never
/// completed this way: `Err(PermissionDenied)`, nothing changes. `Ok(false)`
/// when nothing was pending under that id.
Result<bool> Router::complete_reliable(uint64_t packet_id) const {
    DataType ty;
    {
        auto st = state.lock();
        auto it = st->end_to_end_reliable_tx.find(packet_id);
        if (it == st->end_to_end_reliable_tx.end()) return false;
        SEDS_TRY_ASSIGN(ty, item_data_type(it->second->data));
    }
    if (is_urgent_or_abort(ty)) return Err(TelemetryError::PermissionDenied());
    bool removed;
    {
        auto st = state.lock();
        removed = st->end_to_end_reliable_tx.erase(packet_id) != 0;
    }
    if (removed) SEDS_TRY(release_ordered_successors());
    return removed;
}

}  // namespace sedsnet::router
