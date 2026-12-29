// Port of src/router/network_variables.rs: the network (managed) variable API.
#include "router.hpp"
#include "platform.hpp"
#include "router/test_hooks.hpp"

namespace sedsnet::router {

namespace {

/// `st.local_services.as_mut().expect("local services enabled")`.
LocalServicesState& local_services_expect(RouterInner& st) {
    if (!st.local_services) SEDSNET_PANIC("local services enabled");  // expect("local services enabled")
    return *st.local_services;
}

}  // namespace

/// Mark a data type as a network variable with local read/write permissions.
///
/// Users do not register a separate endpoint for network variables. Values
/// are cached by data type and refreshed through SEDSnet's internal
/// managed-variable control packets.
Result<void> Router::enable_network_variable(DataType ty, NetworkVariablePermissions permissions) const {
    if (is_internal_control_type(ty)) return Err(TelemetryError::InvalidType());
    auto st = state.lock();
    local_services_expect(*st).note_managed_registration();
    const bool newly_advertised = local_services_expect(*st).managed_variable_types.insert(ty.as_u32());
    local_services_expect(*st).managed_variable_permissions.insert_or_assign(ty.as_u32(), permissions);
    if (newly_advertised) note_discovery_topology_change_locked(*st, clock->now_ms());
    return Ok();
}

/// Register a callback that runs when an inbound network update changes this
/// variable cache.
///
/// The callback is invoked after the router state lock is released, so it may
/// call back into the router. Local `set_network_variable` and
/// `seed_managed_variable` calls update the cache without invoking this
/// network-update callback.
Result<void> Router::on_network_variable_update(DataType ty, ArcFn<Result<void>(const Packet&)> f) const {
    if (is_internal_control_type(ty)) return Err(TelemetryError::InvalidType());
    auto st = state.lock();
    local_services_expect(*st).note_managed_registration();
    const bool newly_advertised = local_services_expect(*st).managed_variable_types.insert(ty.as_u32());
    local_services_expect(*st).network_variable_update_handlers[ty.as_u32()].push_back(
        NetworkVariableUpdateHandler{std::move(f)});
    if (newly_advertised) note_discovery_topology_change_locked(*st, clock->now_ms());
    return Ok();
}

void Router::disable_managed_variable(DataType ty) const {
    auto st = state.lock();
    local_services_expect(*st).note_managed_registration();
    local_services_expect(*st).note_managed_cache();
    const bool was_advertised = local_services_expect(*st).managed_variable_types.remove(ty.as_u32());
    local_services_expect(*st).managed_variable_permissions.erase(ty.as_u32());
    local_services_expect(*st).managed_variable_latest.erase(ty.as_u32());
    local_services_expect(*st).network_variable_update_handlers.erase(ty.as_u32());
    if (was_advertised) note_discovery_topology_change_locked(*st, clock->now_ms());
}

/// Forget the cached observation of one network variable, retaining its
/// permissions, update callbacks and service advertisement. Returns whether a
/// cached packet was removed. Routers without local services return `false`
/// without creating local state.
bool Router::invalidate_network_variable_cache(DataType ty) const {
    auto st = state.lock();
    LocalServicesState* local = st->local_services.get();
    if (local == nullptr) return false;
    const bool removed = local->managed_variable_latest.erase(ty.as_u32()) != 0;
    if (removed) local->note_managed_cache();
    return removed;
}

/// Forget all cached network-variable observations, retaining registrations.
/// Returns the number of cached packets removed. Routers without local
/// services return zero without allocating local state.
size_t Router::clear_network_variable_caches() const {
    auto st = state.lock();
    LocalServicesState* local = st->local_services.get();
    if (local == nullptr) return 0;
    const size_t count = local->managed_variable_latest.size();
    if (count != 0) local->note_managed_cache();
    local->managed_variable_latest.clear();
    return count;
}

Result<void> Router::seed_managed_variable(Packet pkt) const {
    if (is_internal_control_type(pkt.data_type())) return Err(TelemetryError::InvalidType());
    SEDS_TRY(pkt.validate());
    {
        auto st = state.lock();
        {
            LocalServicesState& local = local_services_expect(*st);
            if (!local.managed_variable_types.contains(pkt.data_type().as_u32())) local.note_managed_registration();
        }
        const bool newly_advertised = local_services_expect(*st).managed_variable_types.insert(pkt.data_type().as_u32());
        if (newly_advertised) note_discovery_topology_change_locked(*st, clock->now_ms());
    }
    return cache_managed_variable_packet(pkt, false, std::nullopt, true);
}

std::optional<Packet> Router::cached_managed_variable(DataType ty) const { return managed_variable_latest(ty); }

/// Set a network variable for the whole network, permission policy allowing.
///
/// The packet is cached locally and sent as normal user data. Routers that
/// have seen or enabled this variable update their local cache internally;
/// applications do not need to register a managed-variable endpoint.
Result<void> Router::set_network_variable(Packet pkt) const {
    if (is_internal_control_type(pkt.data_type())) return Err(TelemetryError::InvalidType());
    stamp_origin_epoch(pkt);
    SEDS_TRY(pkt.validate());
    const DataType ty = pkt.data_type();
    {
        auto st = state.lock();
        {
            LocalServicesState& local = local_services_expect(*st);
            if (!local.managed_variable_types.contains(ty.as_u32())) local.note_managed_registration();
        }
        local_services_expect(*st).managed_variable_types.insert(ty.as_u32());
        const NetworkVariablePermissions perms = managed_variable_permissions_locked(*st, ty);
        if (!perms.write) return Err(TelemetryError::PermissionDenied());
    }
    SEDS_TRY(cache_managed_variable_packet(pkt, false, std::nullopt, true));
    SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
    RouterTxItem item = RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))};
    const bool side_active = side_tx_active();
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    managed_order_side_gate_causal::observe(*this, "set_managed_side_active");
#endif
    if (side_active) {
        return tx_queue_item_with_priority(std::move(item), false,
                                           transport_priority(DataType::MANAGED_VARIABLE_VALUE));
    }
    return tx_item(std::move(item));
}

/// Read a cached network variable, requesting a refresh if missing or stale.
///
/// Returns the cached value when present. If the value is missing, this
/// queues an internal managed-variable request and returns `None`. If the
/// value is stale, this queues a refresh request and returns the stale cached
/// value so callers can continue operating while the network catches up.
Result<std::optional<Packet>> Router::get_network_variable(DataType ty, std::optional<uint64_t> stale_after_ms) const {
    if (is_internal_control_type(ty)) return Err(TelemetryError::InvalidType());
    {
        auto st = state.lock();
        {
            LocalServicesState& local = local_services_expect(*st);
            if (!local.managed_variable_types.contains(ty.as_u32())) local.note_managed_registration();
        }
        local_services_expect(*st).managed_variable_types.insert(ty.as_u32());
        const NetworkVariablePermissions perms = managed_variable_permissions_locked(*st, ty);
        if (!perms.read) return Err(TelemetryError::PermissionDenied());
    }
    auto cached = managed_variable_latest_with_age(ty);
    bool needs_refresh = false;
    if (!cached) {
        needs_refresh = true;
    } else if (stale_after_ms) {
        needs_refresh = cached->second > *stale_after_ms;
    }
    if (needs_refresh) SEDS_TRY(request_managed_variable(ty));
    if (!cached) return std::optional<Packet>();
    return std::optional<Packet>(std::move(cached->first));
}

/// Read a cached network variable without issuing a network refresh.
Result<std::optional<Packet>> Router::get_cached_network_variable(DataType ty) const {
    if (is_internal_control_type(ty)) return Err(TelemetryError::InvalidType());
    if (!can_read_managed_variable(ty)) return Err(TelemetryError::PermissionDenied());
    return managed_variable_latest(ty);
}

Result<void> Router::request_managed_variable(DataType ty) const {
    if (is_internal_control_type(ty)) return Err(TelemetryError::InvalidType());
    if (!can_read_managed_variable(ty)) return Err(TelemetryError::PermissionDenied());
    const SharedStr sender = sender_arc();
    SEDS_TRY_ASSIGN(Packet pkt, discovery::build_managed_variable_request(sender.view(), clock->now_ms(), ty));
    return tx_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))});
}

Result<void> Router::request_managed_variable_by_name(std::string_view ty_name) const {
    const auto ty = DataType::try_named(ty_name);
    if (!ty) return Err(TelemetryError::InvalidType());
    return request_managed_variable(*ty);
}

/// Export the current discovery-driven network topology view.
discovery::TopologySnapshot Router::export_topology() const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (prune_discovery_routes_locked(*st, now_ms)) note_discovery_topology_change_locked(*st, now_ms);
    const auto not_control = [](const std::vector<DataEndpoint>& eps) {
        std::vector<DataEndpoint> out;
        for (const DataEndpoint ep : eps) {
            if (!discovery::is_router_control_endpoint(ep)) out.push_back(ep);
        }
        return out;
    };
    std::vector<discovery::TopologySideRoute> routes;
    for (const auto& [side_id, route] : st->discovery_routes.get()) {
        const auto& sides = st->sides.get();
        if (side_id >= sides.size() || !sides[side_id].has_value()) continue;
        const RouterSide& side = *sides[side_id];
        std::vector<discovery::TopologyAnnouncerRoute> announcers;
        for (const auto& [sender_id, sender_state] : route.announcers) {
            discovery::TopologyAnnouncerRoute ann;
            ann.sender_id = sender_id;
            ann.reachable_endpoints = not_control(sender_state->reachable);
            ann.reachable_network_variables = sender_state->reachable_network_variables;
            ann.reachable_timesync_sources = sender_state->reachable_timesync_sources;
            ann.routers = *sender_state->topology_boards;
            ann.last_seen_ms = sender_state->last_seen_ms;
            ann.age_ms = sat_sub_u64(now_ms, sender_state->last_seen_ms);
            announcers.push_back(std::move(ann));
        }
        discovery::TopologySideRoute out;
        out.side_id = side_id;
        out.side_name = side.name.to_string();
        out.reachable_endpoints = not_control(route.reachable);
        out.reachable_network_variables = route.reachable_network_variables;
        out.reachable_timesync_sources = route.reachable_timesync_sources;
        out.announcers = std::move(announcers);
        out.last_seen_ms = route.last_seen_ms;
        out.age_ms = sat_sub_u64(now_ms, route.last_seen_ms);
        routes.push_back(std::move(out));
    }
    auto routers = advertised_discovery_topology_for_link_locked(*st, now_ms, true, std::nullopt);
    auto advertised_endpoints = advertised_discovery_endpoints_for_link_locked(*st, now_ms, true, std::nullopt);
    auto advertised_timesync_sources = advertised_discovery_timesync_sources_for_link_locked(*st, now_ms, std::nullopt);
    auto links = discovery::topology_links_from_boards(routers);
    discovery::TopologySnapshot snapshot;
    snapshot.advertised_endpoints = std::move(advertised_endpoints);
    snapshot.advertised_timesync_sources = std::move(advertised_timesync_sources);
    snapshot.routers = std::move(routers);
    snapshot.links = std::move(links);
    snapshot.routes = std::move(routes);
    snapshot.current_announce_interval_ms = st->discovery_cadence.current_interval_ms;
    snapshot.next_announce_ms = st->discovery_cadence.next_announce_ms;
    return snapshot;
}

}  // namespace sedsnet::router
