// Port of src/router/discovery_snapshot.rs: discovery snapshot emission and
// announce queueing.
#include "router.hpp"

#include <algorithm>

#include "memory_admission.hpp"

namespace sedsnet::router {

namespace {

using discovery::DISCOVERY_ROUTE_TTL_MS;

// The `peers.clone().nth(index)` lookup of upstream's lazily filtered peer
// iterator: live announcers of live routes, optionally skipping one side.
std::optional<discovery::TopologyScratchPeer> nth_live_peer(const RouterInner& st, uint64_t now,
                                                            std::optional<RouterSideId> skip_side, size_t index) {
    size_t seen = 0;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (skip_side == side || sat_sub_u64(now, route.last_seen_ms) > DISCOVERY_ROUTE_TTL_MS) continue;
        for (const auto& [name, peer] : route.announcers) {
            if (sat_sub_u64(now, peer->last_seen_ms) > DISCOVERY_ROUTE_TTL_MS) continue;
            if (seen == index) {
                return discovery::TopologyScratchPeer{name, peer->reachable, peer->reachable_timesync_sources,
                                                      *peer->topology_boards};
            }
            seen += 1;
        }
    }
    return std::nullopt;
}

bool schema_prefix_claimed(const RouterInner& st, RouterSideId side, uint64_t claim) {
    auto it = st.discovery_side_throttle.find(side);
    return it != st.discovery_side_throttle.end() && it->second.schema_response_active() &&
           it->second.schema_response_phase == SchemaResponsePhase::PrefixBuilding &&
           it->second.schema_response_packet_id == claim;
}

}  // namespace

Result<void> Router::emit_discovery_snapshot_on_side_claimed(bool called_from_queue, bool include_schema,
                                                             bool include_topology, bool skip_in_flight_sides,
                                                             std::optional<RouterSideId> requested_side,
                                                             std::optional<uint64_t> prefix_claim) const {
    if (!requested_side) {
        const size_t count = state.lock()->sides.get().size();
        std::optional<TelemetryError> first_error;
        for (RouterSideId side = 0; side < count; ++side) {
            // Release the state lock before recursively emitting on a side.
            if (!state.lock()->sides.get()[side].has_value()) continue;
            Result<void> result = emit_discovery_snapshot_on_side(called_from_queue, include_schema, include_topology,
                                                                  skip_in_flight_sides, side);
            if (result.is_err() && !first_error) first_error = std::move(result).error();
        }
        if (first_error) return Err(std::move(*first_error));
        return Ok();
    }
    if (include_schema) {
        SEDS_TRY(start_schema_response_generation(*requested_side, true, called_from_queue, include_topology,
                                                  skip_in_flight_sides));
        return Ok();
    }
    size_t scratch = 0;
    size_t largest = 0;
    {
        const uint64_t now = clock->now_ms();
        const SharedStr sender = sender_arc();
        auto st = state.lock();
        const bool election_required =
            routing_config::local_services(cfg.role) && !preferred_discovery_master_present_locked(*st, now);
        size_t variables = st->local_services ? st->local_services->managed_variable_types.len() : 0;
        size_t remote_variables = 0;
        for (const auto& [side, route] : st->discovery_routes.get()) {
            if (requested_side != side) remote_variables += route.reachable_network_variables.size();
        }
        variables = sat_add(variables, remote_variables);
        const RouterInner& inner = *st;
        auto split_peers = [&](size_t index) { return nth_live_peer(inner, now, requested_side, index); };
        const std::pair<size_t, size_t> snapshot = discovery::topology_snapshot_scratch(
            sender.view(), cfg.handlers().size(), variables, 4, true, discovery::TopologyScratchPeerAt(split_peers));
        if (!election_required) {
            scratch = snapshot.first;
            largest = snapshot.second;
        } else {
            auto all_peers = [&](size_t index) { return nth_live_peer(inner, now, std::nullopt, index); };
            const std::pair<size_t, size_t> election = discovery::topology_snapshot_scratch(
                sender.view(), cfg.handlers().size(), 0, 2, false, discovery::TopologyScratchPeerAt(all_peers));
            scratch = std::max(snapshot.first, election.first);
            largest = std::max(snapshot.second, election.second);
        }
    }
    // Full metadata also carries the learned topology. Its working set must
    // never bypass the graph estimate merely because schema is due.
    if (include_schema) {
        scratch = std::max<size_t>(scratch, 8192);
        largest = std::max<size_t>(largest, 2048);
    }
    // Snapshot construction may clone several route/schema summaries. Reclaim
    // ordinary queued telemetry before refusing discovery scratch. Priority
    // >= 200 commands, ACKs and metadata stay protected; do not evict routes
    // or reliable receive/reassembly state.
    while (true) {
        Result<void> checked = memory_admission::check(scratch, largest);
        if (checked.is_ok()) break;
        const TelemetryError err = checked.error();
        const bool pressure = err.is(TelemetryError::Kind::Io, "memory pressure");
        if (pressure && memory_admission::check(512, 256).is_ok()) {
            auto st = state.lock();
            if (auto victim = st->lower_priority_shared_queue(199)) {
                if (st->pop_shared_queue_item(*victim)) continue;
            }
        }
        if (!include_schema && pressure) return queue_pressure_keepalives(requested_side);
        return Err(err);
    }
    const uint64_t now_ms = clock->now_ms();
    struct PerSide {
        RouterSideId side_id;
        DiscoveryAdvertiseLevel level;
        std::vector<DataEndpoint> endpoints;
        std::vector<DataType> network_variables;
        std::vector<std::string> timesync_sources;
        std::vector<discovery::TopologyBoardNode> topology;
        std::vector<std::string> removed_topology;
        discovery::LinkCapabilities capabilities;
        bool local_is_master;
    };
    std::optional<PerSide> per_side;
    {
        auto st = state.lock();
        if (prune_discovery_routes_locked(*st, now_ms)) {
            SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(*st));
            note_discovery_topology_change_locked(*st, now_ms);
        }
        st->fit_discovery_budget();
        const bool local_is_master = routing_config::local_services(cfg.role) &&
                                     discovery_master_sender_locked(*st, now_ms) == sender_arc().view();
        // The caller selects one side; keep its plan on the stack.
        for (RouterSideId side_id = 0; side_id < st->sides.get().size(); ++side_id) {
            const auto& side = st->sides.get()[side_id];
            if (!side) continue;
            const RouterSideOptions opts = side->opts;
            const bool link_local_enabled = opts.link_local_enabled;
            if (requested_side && *requested_side != side_id) continue;
            if (prefix_claim && !schema_prefix_claimed(*st, side_id, *prefix_claim)) return Ok();
            bool discovery_in_flight = false;
            if (skip_in_flight_sides) {
                for (const auto& [key, tx_state] : st->reliable_tx) {
                    if (key.first != side_id || tx_state.sent.empty()) continue;
                    const auto ty = DataType::try_from_u32(key.second);
                    if (ty && discovery::is_discovery_type(*ty)) {
                        discovery_in_flight = true;
                        break;
                    }
                }
            }
            if (!route_allowed_locked(*st, std::nullopt, DataType::DISCOVERY_ANNOUNCE, side_id)) continue;
            // A lost hop ACK must not make a live bridge disappear from its
            // neighbors. Keep the baseline pending, but permit a bounded,
            // unreliable keepalive independently of its ACK.
            std::optional<DiscoveryAdvertiseLevel> level;
            if (discovery_in_flight) {
                DiscoverySideThrottleState& throttle = st->discovery_side_throttle[side_id];
                if (throttle.liveness_due(now_ms)) {
                    throttle.next_ping_ms = sat_add_u64(now_ms, discovery::DISCOVERY_SLOW_LINK_PING_INTERVAL_MS);
                    level = DiscoveryAdvertiseLevel::MinimalPing;
                }
            } else {
                level = discovery_level_for_side_locked(*st, side_id, now_ms);
            }
            if (!level) continue;
            const bool include_side_topology =
                include_topology && route_allowed_locked(*st, std::nullopt, DataType::DISCOVERY_TOPOLOGY, side_id);
            const discovery::LinkCapabilities capabilities = side_link_capabilities(opts);
            if (*level == DiscoveryAdvertiseLevel::MinimalPing) {
                per_side = PerSide{side_id, *level, {}, {}, {}, {}, {}, capabilities, local_is_master};
                continue;
            }
            std::vector<discovery::TopologyBoardNode> current_topology;
            if (include_side_topology) {
                current_topology =
                    advertised_discovery_topology_for_link_locked(*st, now_ms, link_local_enabled, side_id);
            }
            std::vector<DataEndpoint> endpoints;
            std::vector<std::string> timesync_sources;
            if (include_side_topology) {
                std::tie(endpoints, timesync_sources) = advertised_summaries_from_topology_locked(
                    *st, now_ms, link_local_enabled, side_id, current_topology);
            } else {
                endpoints = advertised_discovery_endpoints_for_link_locked(*st, now_ms, link_local_enabled, side_id);
                timesync_sources = advertised_discovery_timesync_sources_for_link_locked(*st, now_ms, side_id);
            }
            std::vector<discovery::TopologyBoardNode> topology;
            std::vector<std::string> removed_topology;
            switch (*level) {
                case DiscoveryAdvertiseLevel::Full:
                    topology = current_topology;
                    break;
                case DiscoveryAdvertiseLevel::Incremental: {
                    // "discovery throttle exists"
                    const auto& previous = st->discovery_side_throttle.at(side_id).last_topology;
                    std::tie(topology, removed_topology) = discovery::topology_delta(previous, current_topology);
                    break;
                }
                case DiscoveryAdvertiseLevel::MinimalPing:
                    break;
            }
            DiscoverySideThrottleState& throttle = st->discovery_side_throttle.at(side_id);
            if (*level == DiscoveryAdvertiseLevel::Full ||
                (*level == DiscoveryAdvertiseLevel::Incremental && throttle.incremental_retries_remaining == 0)) {
                throttle.last_topology = std::move(current_topology);
            }
            per_side = PerSide{side_id,
                               *level,
                               std::move(endpoints),
                               advertised_network_variables_for_link_locked(*st, now_ms, side_id),
                               std::move(timesync_sources),
                               std::move(topology),
                               std::move(removed_topology),
                               capabilities,
                               local_is_master};
        }
    }
    if (per_side) {
        PerSide plan = std::move(*per_side);
        per_side.reset();
        const RouterSideId side_id = plan.side_id;
        const DiscoveryAdvertiseLevel level = plan.level;
        const SharedStr sender = sender_arc();
        std::optional<std::pair<RouterSideId, uint64_t>> claim;
        if (prefix_claim) claim = std::make_pair(side_id, *prefix_claim);
        const bool local = routing_config::local_services(cfg.role);
        auto emit = [&](Packet pkt) {
            return emit_discovery_prefix_item(RouterTxItem::ToSide{std::nullopt, side_id, RouterItem::from_packet(std::move(pkt))},
                                              true, called_from_queue, claim);
        };
        if ((level == DiscoveryAdvertiseLevel::Full || level == DiscoveryAdvertiseLevel::Incremental) &&
            (local || level == DiscoveryAdvertiseLevel::Full)) {
            std::optional<Packet> pkt;
            if (local) {
                const discovery::AddressAdvertisement address = local_address_advertisement(
                    plan.endpoints, plan.network_variables, plan.timesync_sources, plan.capabilities,
                    plan.local_is_master ? discovery::ADDRESS_STATE_APPROVED : discovery::ADDRESS_STATE_REQUEST);
                SEDS_TRY_ASSIGN(pkt, discovery::build_discovery_address(sender.view(), now_ms, address));
            } else {
                SEDS_TRY_ASSIGN(pkt, discovery::build_discovery_link_capabilities(sender.view(), now_ms, plan.capabilities));
            }
            SEDS_TRY(emit(std::move(*pkt)));
        }
        if (level == DiscoveryAdvertiseLevel::MinimalPing ||
            (!local && (!plan.endpoints.empty() || level != DiscoveryAdvertiseLevel::Full))) {
            SEDS_TRY_ASSIGN(Packet pkt, discovery::build_discovery_announce(sender.view(), now_ms, plan.endpoints));
            SEDS_TRY(emit(std::move(pkt)));
        }
        if (!local && level != DiscoveryAdvertiseLevel::MinimalPing && !plan.timesync_sources.empty()) {
            SEDS_TRY_ASSIGN(Packet pkt, discovery::build_discovery_timesync_sources(
                                            sender.view(), now_ms, std::span<const std::string>(plan.timesync_sources)));
            SEDS_TRY(emit(std::move(pkt)));
        }
        if (include_topology && (!plan.topology.empty() || !plan.removed_topology.empty()) &&
            level != DiscoveryAdvertiseLevel::MinimalPing) {
            std::optional<Packet> pkt;
            if (level == DiscoveryAdvertiseLevel::Full) {
                SEDS_TRY_ASSIGN(pkt, discovery::build_discovery_topology(sender.view(), now_ms, plan.topology));
            } else {
                SEDS_TRY_ASSIGN(pkt, discovery::build_discovery_topology_delta(sender.view(), now_ms, plan.topology,
                                                                               plan.removed_topology));
            }
            SEDS_TRY(emit(std::move(*pkt)));
        }
        // Release the temporary topology snapshot before constructing and
        // packing the larger schema. These buffers are no longer needed.
    }
    return Ok();
}

Result<void> Router::emit_discovery_prefix_item(RouterTxItem item, bool ignore_local, bool called_from_queue,
                                                std::optional<std::pair<RouterSideId, uint64_t>> claim) const {
    if (!claim) return emit_internal_tx(std::move(item), ignore_local, called_from_queue);
    const auto [side, claim_id] = *claim;
    uint8_t priority = 0;
    if (const RouterTxItem::ToSide* to_side = item.as_to_side()) {
        SEDS_TRY_ASSIGN(priority, item_service_priority(to_side->data));
    } else {
        return Err(TelemetryError::BadArg());
    }
    auto st = state.lock();
    if (!schema_prefix_claimed(*st, side, claim_id)) return Err(TelemetryError::Io("schema prefix cancelled"));
    TxQueued queued;
    queued.disposable = TX_DISPOSABLE;
    queued.item = std::move(item);
    queued.ignore_local = ignore_local;
    queued.priority = priority;
    queued.delivery_state = QueuedDelivery::Untracked;
    queued.accepted_type = 0;
    queued.deferred_since_ms = 0;
    queued.retry_after_ms = 0;
    return st->push_transmit(std::move(queued));
}

Result<void> Router::queue_discovery_announce(bool include_schema, bool skip_in_flight_sides) const {
    const uint64_t now_ms = clock->now_ms();
    {
        auto st = state.lock();
        if (prune_discovery_routes_locked(*st, now_ms)) {
            SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(*st));
            note_discovery_topology_change_locked(*st, now_ms);
        }
        st->fit_discovery_budget();
        bool all_none = true;
        for (const auto& side : st->sides.get()) {
            if (side) {
                all_none = false;
                break;
            }
        }
        if (all_none) return Ok();
        // Actual generation claims reset their own prefix state. A coalesced
        // explicit announce must not reset an active prefix.
        st->discovery_cadence.on_announce_sent(now_ms);
    }
    return emit_discovery_snapshot(true, include_schema, true, skip_in_flight_sides);
}

}  // namespace sedsnet::router
