// Port of src/router/ingress.rs.
#include "router.hpp"

#include <algorithm>

#include "admission_fairness.hpp"
#include "memory_admission.hpp"

namespace sedsnet::router {

namespace {

bool is_memory_pressure(const Result<void>& result) {
    return result.is_err() && result.error().is(TelemetryError::Kind::Io, "memory pressure");
}

/// `peer.advertised_address == Some(address) || sender_address_u32(name) == address`.
bool peer_matches_address(const std::string& name, const DiscoverySenderState& peer, uint32_t address) {
    return peer.advertised_address == std::optional<uint32_t>(address) || packet::sender_address_u32(name) == address;
}

}  // namespace

std::optional<wire_format::RoutingFrameInfo> Router::refresh_ingress_peer_liveness(RouterSideId side,
                                                                                    std::span<const uint8_t> bytes) const {
    auto parsed = wire_format::peek_routing_frame_info_unchecked(bytes);
    if (parsed.is_err()) {
        return std::nullopt;
    }
    wire_format::RoutingFrameInfo frame = std::move(parsed).value();
    refresh_peer_liveness(side, frame.envelope.source_address);
    if (frame.envelope.ty == DataType::DISCOVERY_ADDRESS) {
        auto payload = wire_format::peek_plain_discovery_payload_unchecked(bytes, DataType::DISCOVERY_ADDRESS);
        if (payload.is_ok() && payload->has_value()) {
            note_payload_codec_address(side, (*payload)->second, false);
        }
    }
    return frame;
}

void Router::refresh_peer_liveness(RouterSideId side, uint32_t address) const {
    const uint64_t now = clock->now_ms();
    auto st = this->state.lock();
    refresh_peer_liveness_locked(*st, side, address, now);
}

void Router::refresh_peer_liveness_locked(RouterInner& st, RouterSideId side, uint32_t address, uint64_t now) {
    auto transport = st.side_transport.find(side);
    if (transport != st.side_transport.end()) {
        transport->second->payload_codec.observe(address, now, discovery::DISCOVERY_ROUTE_TTL_MS);
    }
    // A refresh that revives an expired peer or route (or moves a stamp
    // backwards) changes which routes count as live: retire cached plans.
    auto changes_liveness = [now](uint64_t last_seen_ms) {
        return now < last_seen_ms || now - last_seen_ms > discovery::DISCOVERY_ROUTE_TTL_MS;
    };
    const std::optional<bool> revived = st.discovery_routes.touch(side, [&](DiscoverySideState& route) -> bool {
        DiscoverySenderState* found = nullptr;
        for (auto& [name, peer] : route.announcers) {
            if (peer_matches_address(name, *peer, address)) {
                // Ambiguous numeric identities must be resolved by discovery.
                if (found != nullptr) {
                    return false;
                }
                found = peer.get();
            }
        }
        if (found == nullptr) {
            return false;
        }
        const bool revived_now =
            changes_liveness(found->last_seen_ms) || (route.last_seen_ms < now && changes_liveness(route.last_seen_ms));
        found->last_seen_ms = now;
        route.last_seen_ms = std::max(route.last_seen_ms, now);
        return revived_now;
    });
    if (revived == std::optional<bool>(true)) {
        st.discovery_routes.note_revival();
    }
#if SEDSNET_FEATURE_PATH_ESTIMATION
    if (revived.has_value()) {
        auto stats = st.adaptive_route_stats.find(side);
        if (stats != st.adaptive_route_stats.end()) {
            stats->second.note_rx(now);
        }
    }
#endif
}

Result<bool> Router::consume_known_packed_topology(RouterSideId side, std::span<const uint8_t> bytes) const {
    SEDS_TRY_ASSIGN(auto peeked, wire_format::peek_plain_discovery_payload_unchecked(bytes, DataType::DISCOVERY_TOPOLOGY));
    if (!peeked.has_value()) {
        return false;
    }
    const uint32_t address = peeked->first;
    const std::span<const uint8_t> payload = peeked->second;
    const uint64_t now = clock->now_ms();
    auto st = this->state.lock();
    // `discovery_routes.get_mut(&side)` goes through `DerefMut`.
    auto& routes = st->discovery_routes.get_mut();
    auto route_it = routes.find(side);
    if (route_it == routes.end()) {
        return false;
    }
    DiscoverySideState& route = route_it->second;
    DiscoverySenderState* found = nullptr;
    for (auto& [name, peer] : route.announcers) {
        if (peer_matches_address(name, *peer, address)) {
            if (found != nullptr) {
                return false;
            }
            found = peer.get();
        }
    }
    if (found == nullptr) {
        return false;
    }
    const std::optional<bool> full = discovery::topology_payload_matches_retained(payload, *found->topology_boards);
    if (!full.has_value()) {
        return false;
    }
    found->has_full_topology = found->has_full_topology || *full;
    found->observe_hop_local(now);
    found->last_seen_ms = now;
    route.last_seen_ms = std::max(route.last_seen_ms, now);
    return true;
}

#if !SEDSNET_FEATURE_STD
Result<bool> Router::consume_known_packed_schema(RouterSideId side, std::span<const uint8_t> bytes) const {
    SEDS_TRY_ASSIGN(auto peeked, wire_format::peek_plain_discovery_payload_unchecked(bytes, DataType::DISCOVERY_SCHEMA));
    if (!peeked.has_value()) {
        return false;
    }
    const uint32_t address = peeked->first;
    const std::span<const uint8_t> payload = peeked->second;
    refresh_peer_liveness(side, address);
    SEDS_TRY(merge_schema_changes(payload));
    auto st = this->state.lock();
    auto& routes = st->discovery_routes.get_mut();
    auto route_it = routes.find(side);
    if (route_it != routes.end()) {
        for (auto& [name, peer] : route_it->second.announcers) {
            if (peer_matches_address(name, *peer, address)) {
                peer->has_schema = true;
                break;
            }
        }
    }
    return true;
}

Result<void> Router::merge_schema_changes(std::span<const uint8_t> payload) const {
    // Validate the entire catalog, then materialize only changed entries.
    // Packed and already-decoded ingress share one atomic budgeted merge.
    auto decode = [&]() { return discovery::decode_schema_changes(payload); };
    SEDS_TRY_ASSIGN(config::OwnedRuntimeSchemaSnapshot snapshot,
                    decode_required_schema<config::OwnedRuntimeSchemaSnapshot>(decode));
    auto st = this->state.lock();
    const size_t budget = st->schema_growth_budget();
    SEDS_TRY_ASSIGN(auto report, config::merge_owned_schema_snapshot_with_budget(std::move(snapshot), budget));
    if (report.changed()) {
        st->fit_discovery_budget();
    }
    return {};
}
#endif

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_INGRESS_TARGET_FILTER
bool Router::targets_only_ingress(RouterSideId side, const wire_format::RoutingFrameInfo& frame) const {
    const DataType ty = frame.envelope.ty;
    // Most packets are untargeted bulk data: do not add a schema lookup or
    // registry lock to that existing hot path.
    if (is_internal_control_type(ty) || frame.envelope.target_sender_count() == 0 ||
        (frame.reliable.has_value() &&
         (frame.reliable->flags != wire_format::RELIABLE_FLAG_UNSEQUENCED || frame.reliable->seq != 0 ||
          frame.reliable->ack != 0))) {
        return false;
    }
    const std::optional<MessageMeta> meta = config::try_get_message_meta(ty);
    if (!meta.has_value()) {
        return false;
    }
    if (frame.envelope.wire_shape.has_value() && *frame.envelope.wire_shape != meta->element) {
        return false;
    }
    const uint64_t local_hash = sender_hash(sender_arc().view());
    auto st = this->state.lock();
    if (st->is_managed_variable(ty.as_u32()) || has_explicit_route_policy_locked(*st, side, ty)) {
        return false;
    }
    const uint64_t now = clock->now_ms();
    for (uint64_t target : frame.envelope.target_senders()) {
        const uint64_t one[1] = {target};
        const auto target_set = wire_format::TargetSenderSet::Hashes(std::span<const uint64_t>(one, 1));
        if (target == local_hash || target == static_cast<uint64_t>(st->local_address.address) ||
            !side_matches_target_senders_locked(*st, side, target_set, now)) {
            return false;
        }
        const auto& sides = st->sides.get();
        for (size_t other = 0; other < sides.size(); ++other) {
            if (other != side && sides[other].has_value() && sides[other]->opts.egress_enabled &&
                side_matches_target_senders_locked(*st, other, target_set, now)) {
                return false;
            }
        }
    }
    return true;
}
#endif

Result<bool> Router::cached_transit_ready(RouterSideId side, std::span<const uint8_t> bytes,
                                          const wire_format::RoutingFrameInfo* view) const {
    // Compressed payloads stay opaque on this fully warmed packed-only path.
    // No decompression workspace is needed unless the current schema, route
    // or local/managed role changes (all rechecked below). Encrypted frames
    // retain their independent conservative admission.
    if (bytes.size() > 128 || bytes.empty() || (bytes[0] & 0x10) != 0) {
        return false;
    }
    std::optional<wire_format::RoutingFrameInfo> parsed;
    const wire_format::RoutingFrameInfo* frame = view;
    if (frame == nullptr) {
        SEDS_TRY_ASSIGN(wire_format::RoutingFrameInfo info, wire_format::peek_routing_frame_info_unchecked(bytes));
        parsed = std::move(info);
        frame = &*parsed;
    }
    const DataType ty = frame->envelope.ty;
    const EndpointList endpoints = frame->envelope.endpoints();
    const size_t endpoint_count = std::min<size_t>(endpoints.size(), 4);
    if (is_internal_control_type(ty) || frame->envelope.is_reliable || frame->reliable.has_value() ||
        frame->envelope.target_sender_count() != 0
        // A matching inline schema is immutable metadata on the existing
        // shared frame. It needs no owned decoder state. Unknown or changed
        // shapes still require full admission and payload decoding.
        || (frame->envelope.wire_shape.has_value() && *frame->envelope.wire_shape != message_meta(ty).element) ||
        !(endpoint_count >= 1 && endpoint_count <= 3)) {
        return false;
    }
    if (is_managed_variable_type(ty)) {
        return false;
    }
    for (DataEndpoint ep : endpoints) {
        if (endpoint_has_packet_handler(ep) || endpoint_has_packed_handler(ep)) {
            return false;
        }
    }

    const uint32_t source_address = frame->envelope.source_address;
    auto ingress_peer_known = [&](const RouterInner& st) {
        const DiscoverySideState* route = st.discovery_routes.find(side);
        if (route == nullptr) return false;
        for (const auto& [name, peer] : route->announcers) {
            if (peer_matches_address(name, *peer, source_address)) return true;
        }
        return false;
    };

    // A known peer's bounded canonical frame needs no optional dictionary
    // entry. Avoid parsing/hashing that header merely to rediscover this
    // fallback. Recheck peer/route state below before granting admission.
    bool canonical_possible = false;
    {
        auto st = this->state.lock();
        canonical_possible = ingress_peer_known(*st);
        if (canonical_possible) {
            for (const auto& entry : st->sides.get()) {
                if (entry.has_value() && !(entry->opts.max_frame_bytes == 0 || bytes.size() <= entry->opts.max_frame_bytes)) {
                    canonical_possible = false;
                    break;
                }
            }
        }
    }
    std::optional<uint64_t> template_hash;
    if (!canonical_possible) {
        auto parts = side_transport::extract_side_header_template_view(bytes);
        if (parts.is_ok()) {
            template_hash = parts->template_.hash;
        }
    }
    auto st = this->state.lock();
    const auto& sides = st->sides.get();
    size_t active = 0;
    for (const auto& entry : sides) {
        if (entry.has_value()) active += 1;
    }
    if (active != 2) {
        return false;
    }
    for (size_t id = 0; id < sides.size(); ++id) {
        if (!sides[id].has_value()) continue;
        const RouterSide& entry = *sides[id];
        bool known_type = false;
        {
            auto stats = st->side_runtime_stats.find(id);
            known_type = stats != st->side_runtime_stats.end() &&
                         stats->second->data_types.find(ty.as_u32()) != stats->second->data_types.end();
        }
        if (entry.opts.reliable_enabled ||
            !(entry.tx_handler.as_packed() != nullptr || entry.tx_handler.as_packed_with_priority() != nullptr) ||
            !known_type) {
            return false;
        }
        if (id == side) {
            continue;
        }
        bool route_ok = false;
        if (const DiscoverySideState* route = st->discovery_routes.find(id)) {
            if (sat_sub_u64(clock->now_ms(), route->last_seen_ms) <= discovery::DISCOVERY_ROUTE_TTL_MS) {
                for (DataEndpoint ep : endpoints) {
                    if (std::find(route->reachable.begin(), route->reachable.end(), ep) != route->reachable.end()) {
                        route_ok = true;
                        break;
                    }
                }
            }
        }
        if (!route_ok) {
            return false;
        }
        if (entry.opts.header_template_enabled && entry.opts.max_frame_bytes != 0 &&
            entry.opts.max_side_transport_templates != 0 &&
            !side_has_multiple_announcers_locked(*st, id, clock->now_ms())) {
            bool template_warm = false;
            if (template_hash.has_value()) {
                auto transport = st->side_transport.find(id);
                template_warm = transport != st->side_transport.end() &&
                                transport->second->tx_template_ids.count(*template_hash) != 0 &&
                                transport->second->tx_templates.count(*template_hash) != 0;
            }
            if (!template_warm) {
                // An optional compression entry may have been evicted while
                // routing/statistics remain warm. Canonical forwarding needs
                // no replacement entry, but must fit the transport and belong
                // to an already discovered ingress peer.
                if ((entry.opts.max_frame_bytes == 0 || bytes.size() <= entry.opts.max_frame_bytes) &&
                    ingress_peer_known(*st)) {
                    continue;
                }
                return false;
            }
        }
    }
    return true;
}

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
bool Router::reclaim_for_receive(std::span<const uint8_t> bytes,
                                 std::optional<std::pair<uint32_t, uint8_t>>& victim) const {
    const auto incoming = admission_fairness::incoming(bytes);
    if (!incoming.has_value()) {
        return false;
    }
    return reclaim_for_incoming(incoming->first, incoming->second, victim);
}

bool Router::reclaim_for_incoming(uint32_t incoming, uint8_t priority,
                                  std::optional<std::pair<uint32_t, uint8_t>>& victim) const {
    auto st = this->state.lock();
    uint32_t owner = 0;
    uint8_t selected_priority = 0;
    if (victim.has_value()) {
        owner = victim->first;
        selected_priority = victim->second;
    } else {
        const std::optional<uint32_t> competing = st->competing_bulk_owner(incoming, priority);
        if (!competing.has_value()) {
            return false;
        }
        victim = std::make_pair(*competing, priority);
        owner = *competing;
        selected_priority = priority;
    }
    return st->reclaim_bulk_from_with(owner, selected_priority, std::nullopt, false);
}
#endif

Result<void> Router::admit_received_frame(RouterSideId side, std::span<const uint8_t> bytes) const {
    return admit_received_frame_with_view(side, bytes, nullptr);
}

Result<void> Router::admit_received_frame_with_view(RouterSideId side, std::span<const uint8_t> bytes,
                                                    const wire_format::RoutingFrameInfo* view) const {
    if (!memory_admission::has_probe()) {
        return {};
    }
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
    std::optional<std::pair<uint32_t, uint8_t>> fair_victim;
#endif
    bool cached = false;
    if (memory_admission::supports_work_kinds()) {
        SEDS_TRY_ASSIGN(cached, cached_transit_ready(side, bytes, view));
    }
    if (cached) {
        Result<void> result = memory_admission::check_cached_transit(bytes.size());
        while (is_memory_pressure(result) && this->state.lock()->reclaim_codec_metadata()) {
            result = memory_admission::check_cached_transit(bytes.size());
        }
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
        while (is_memory_pressure(result)) {
            if (!reclaim_for_receive(bytes, fair_victim)) {
                break;
            }
            result = memory_admission::check_cached_transit(bytes.size());
        }
#endif
        return result;
    }
    const std::optional<DataType> scheduled = wire_format::scheduling_type(bytes);
    const bool managed = scheduled.has_value() && is_managed_variable_type(*scheduled);
    std::optional<bool> protected_bytes;
    for (;;) {
        Result<void> result = memory_admission::check_receive_with_role(bytes, managed);
        if (!is_memory_pressure(result)) {
            return result;
        }
        if (this->state.lock()->reclaim_codec_metadata()) {
            continue;
        }
        if (!protected_bytes.has_value()) {
            auto frame = wire_format::peek_routing_frame_info_unchecked(bytes);
            protected_bytes = frame.is_ok() && (managed || message_priority(frame->envelope.ty) >= 200 ||
                                                small_frozen_control(frame->envelope.ty,
                                                                     frame->envelope.target_sender_count(),
                                                                     frame->envelope.wire_shape));
        }
        if (!*protected_bytes) {
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
            if (reclaim_for_receive(bytes, fair_victim)) {
                continue;
            }
#endif
            return TelemetryError::Io("memory pressure");
        }
        // Queue priority cannot help before the wire copy is admitted.
        // Reclaim bulk payloads, preserving control traffic and every
        // learned route/schema.
        auto st = this->state.lock();
        const std::optional<RouterQueueKind> queue = st->lower_priority_shared_queue(199);
        const bool reclaimed = queue.has_value() && st->pop_shared_queue_item(*queue);
        if (!reclaimed) {
            return TelemetryError::Io("memory pressure");
        }
    }
}

Result<bool> Router::consume_known_packed_discovery(RouterSideId side, std::span<const uint8_t> bytes) const {
    // Ordinary telemetry pays one bounded type peek, not a parse for each
    // discovery subtype. Side ingress verified the CRC; the selected consumer
    // checks shape.
    Result<bool> result = false;
    const std::optional<DataType> ty = wire_format::scheduling_type(bytes);
#if !SEDSNET_FEATURE_STD
    if (ty == std::optional<DataType>(DataType::DISCOVERY_SCHEMA)) {
        result = consume_known_packed_schema(side, bytes);
    } else
#endif
        if (ty == std::optional<DataType>(DataType::DISCOVERY_TOPOLOGY)) {
        result = consume_known_packed_topology(side, bytes);
    } else if (ty == std::optional<DataType>(DataType::DISCOVERY_ADDRESS)) {
        auto peeked = wire_format::peek_plain_discovery_payload_unchecked(bytes, DataType::DISCOVERY_ADDRESS);
        if (peeked.is_err()) {
            result = std::move(peeked).error();
        } else if (!peeked->has_value()) {
            result = false;
        } else {
            const uint32_t address = (*peeked)->first;
            const std::span<const uint8_t> payload = (*peeked)->second;
            refresh_peer_liveness(side, address);
            auto known = refresh_known_address_payload(payload, side, address);
            if (known.is_err()) {
                result = std::move(known).error();
            } else {
                result = *known && routing_config::local_services(cfg.role);
            }
        }
    }
    if (result.is_err()) {
        // Preserve the existing header-level liveness behavior on rejected
        // payloads. A failed CRC never gets here: ingress rejects it first.
        (void)refresh_ingress_peer_liveness(side, bytes);
    }
    return result;
}

}  // namespace sedsnet::router
