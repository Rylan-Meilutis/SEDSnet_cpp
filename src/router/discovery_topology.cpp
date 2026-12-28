// Port of src/router/discovery_topology.rs: local and advertised discovery
// topology, masters and time-sync side filters.
#include "router.hpp"

#include <algorithm>

#include "small_sort.hpp"

namespace sedsnet::router {

namespace {

using discovery::DISCOVERY_ROUTE_TTL_MS;
using discovery::TopologyBoardNode;
using Boards = std::vector<TopologyBoardNode>;

// `Arc::make_mut`: clone the shared boards first when another owner holds
// them.
Boards& make_mut(std::shared_ptr<Boards>& boards) {
    if (!boards) {
        boards = std::make_shared<Boards>();
    } else if (boards.use_count() != 1) {
        boards = std::make_shared<Boards>(*boards);
    }
    return *boards;
}

// `Arc::get_mut`: the boards when this is their only owner.
Boards* get_mut(std::shared_ptr<Boards>& boards) {
    if (boards && boards.use_count() == 1) return boards.get();
    return nullptr;
}

template <class T>
void sort_dedup(std::vector<T>& values) {
    small_sort::sort(std::span<T>(values));
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

template <class T>
bool contains(const std::vector<T>& values, const T& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool expired(uint64_t now_ms, uint64_t last_seen_ms) {
    return sat_sub_u64(now_ms, last_seen_ms) > DISCOVERY_ROUTE_TTL_MS;
}

}  // namespace

std::vector<DataEndpoint> Router::local_discovery_endpoints(const RouterInner& st) const {
    std::vector<DataEndpoint> eps;
    for (const EndpointHandler& h : cfg.handlers()) eps.push_back(h.endpoint);
    // Managed-variable ownership has its own discovery field. Its message
    // endpoints describe delivery sinks, not ownership: treating them as local
    // endpoints makes every flight-state replica claim that it is
    // GroundStation and prevents ordinary telemetry from reaching the real
    // GroundStation route.
    (void)st;
#if SEDSNET_FEATURE_TIMESYNC
    if (cfg.timesync_config().has_value()) eps.push_back(DataEndpoint::TIME_SYNC);
#endif
    eps.erase(std::remove_if(eps.begin(), eps.end(),
                             [](DataEndpoint ep) { return discovery::is_discovery_endpoint(ep); }),
              eps.end());
    sort_dedup(eps);
    return eps;
}

#if !SEDSNET_FEATURE_TIMESYNC
std::vector<std::string> Router::local_discovery_timesync_sources(uint64_t _now_ms) const {
    (void)_now_ms;
    return {};
}
#endif

#if SEDSNET_FEATURE_TIMESYNC
std::vector<std::string> Router::local_discovery_timesync_sources(uint64_t now_ms) const {
    if (!timesync) return {};
    {
        auto st = timesync->lock();
        if (st->tracker && st->tracker->should_serve(now_ms, timesync_has_usable_time_locked(*st, monotonic_now_ns()))) {
            return {std::string(sender_arc().view())};
        }
    }
    return {};
}

Result<std::optional<std::string>> Router::preferred_timesync_route_source(const RouterItem& data, DataType ty) const {
    if (!(ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
          ty == DataType::TIME_SYNC_RESPONSE)) {
        return std::optional<std::string>();
    }
    if (const Packet* pkt = data.as_packet()) {
        if (ty == DataType::TIME_SYNC_REQUEST) {
            const SharedStr local_sender = sender_arc();
            if (pkt->sender() == local_sender.view()) {
                std::optional<std::string> source;
                if (timesync) {
                    auto runtime = timesync->lock();
                    if (runtime->tracker) {
                        if (const timesync::TimeSyncSource* src = runtime->tracker->current_source()) {
                            source = src->sender;
                        }
                    }
                }
                return source;
            }
            return std::optional<std::string>();
        }
        return std::optional<std::string>(std::string(pkt->sender()));
    }
    SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(std::span<const uint8_t>(*data.as_packed())));
    return preferred_timesync_route_source(RouterItem::from_packet(std::move(pkt)), ty);
}
#endif

void Router::note_discovery_topology_change_locked(RouterInner& st, uint64_t now_ms) {
    st.wake_unroutable_parked();
#if SEDSNET_FEATURE_STD
    st.invalidate_prepared_p2p();
#endif
    st.discovery_cadence.on_topology_change(now_ms);
    // Propagate route changes immediately without restarting discovery or
    // resending the complete topology graph. DiscoveryAddress replaces the
    // prior compact route summary, so additions and removals converge while
    // explicit baseline requests remain available as loss recovery.
    const auto& sides = st.sides.get();
    for (RouterSideId side_id = 0; side_id < sides.size(); ++side_id) {
        if (!sides[side_id]) continue;
        DiscoverySideThrottleState& throttle = st.discovery_side_throttle[side_id];
        throttle.set_pending_incremental(true);
        throttle.incremental_retries_remaining = discovery::DISCOVERY_INCREMENTAL_RETRY_COUNT;
    }
    // Make the first incremental control frame self-describing. This is a
    // small header refresh, not a topology reset, and prevents a restarted
    // peer from missing the route delta because it lost its RX dictionary.
    for (auto& [side, transport] : st.side_transport) {
        (void)side;
        transport->refresh_transmit_header_templates();
    }
}

discovery::TopologyBoardNode& Router::sender_topology_board_mut(DiscoverySenderState& sender_state,
                                                               std::string_view sender_id) {
    Boards& boards = make_mut(sender_state.topology_boards);
    for (TopologyBoardNode& board : boards) {
        if (board.sender_id == sender_id) return board;
    }
    TopologyBoardNode node;
    node.sender_id = std::string(sender_id);
    boards.push_back(std::move(node));
    return boards.back();
}

void Router::refresh_sender_topology_state(DiscoverySenderState& sender_state) {
    if (Boards* boards = get_mut(sender_state.topology_boards)) discovery::normalize_topology_boards(*boards);
    auto [reachable, reachable_timesync_sources] = discovery::summarize_topology_boards(*sender_state.topology_boards);
    reachable.insert(reachable.end(), sender_state.advertised_reachable.begin(), sender_state.advertised_reachable.end());
    sort_dedup(reachable);
    reachable_timesync_sources.insert(reachable_timesync_sources.end(),
                                      sender_state.advertised_reachable_timesync_sources.begin(),
                                      sender_state.advertised_reachable_timesync_sources.end());
    sort_dedup(reachable_timesync_sources);
    sender_state.reachable = std::move(reachable);
    sender_state.reachable_timesync_sources = std::move(reachable_timesync_sources);
}

void Router::recompute_discovery_side_state(DiscoverySideState& route) {
    std::vector<DataEndpoint> reachable;
    std::vector<DataType> reachable_network_variables;
    std::vector<std::string> reachable_timesync_sources;
    uint64_t last_seen_ms = 0;
    for (const auto& [name, sender] : route.announcers) {
        (void)name;
        reachable.insert(reachable.end(), sender->reachable.begin(), sender->reachable.end());
        reachable_network_variables.insert(reachable_network_variables.end(),
                                           sender->reachable_network_variables.begin(),
                                           sender->reachable_network_variables.end());
        reachable_timesync_sources.insert(reachable_timesync_sources.end(), sender->reachable_timesync_sources.begin(),
                                          sender->reachable_timesync_sources.end());
        last_seen_ms = std::max(last_seen_ms, sender->last_seen_ms);
    }
    uint64_t requested_last_seen = 0;
    for (const ManagedVariableSubscription& request : route.requested_network_variables) {
        reachable_network_variables.push_back(request.ty);
        requested_last_seen = std::max(requested_last_seen, request.last_seen_ms);
    }
    last_seen_ms = std::max(last_seen_ms, requested_last_seen);
    sort_dedup(reachable);
    sort_dedup(reachable_network_variables);
    sort_dedup(reachable_timesync_sources);
    route.reachable = std::move(reachable);
    route.reachable_network_variables = std::move(reachable_network_variables);
    route.reachable_timesync_sources = std::move(reachable_timesync_sources);
    route.last_seen_ms = last_seen_ms;
}

discovery::TopologyBoardNode Router::local_discovery_topology_board(const RouterInner& st, uint64_t now_ms,
                                                                   bool link_local_enabled) const {
    std::vector<DataEndpoint> reachable_endpoints = local_discovery_endpoints(st);
    if (!link_local_enabled) {
        reachable_endpoints.erase(std::remove_if(reachable_endpoints.begin(), reachable_endpoints.end(),
                                                 [](DataEndpoint ep) { return ep.is_link_local_only(); }),
                                  reachable_endpoints.end());
    }
    std::vector<std::string> connections;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        (void)side;
        if (expired(now_ms, route.last_seen_ms)) continue;
        for (const auto& [sender, sender_state] : route.announcers) {
            if (!expired(now_ms, sender_state->last_seen_ms)) connections.push_back(sender);
        }
    }
    sort_dedup(connections);
    TopologyBoardNode node;
    node.sender_id = std::string(sender_arc().view());
    node.reachable_endpoints = std::move(reachable_endpoints);
    node.reachable_timesync_sources = local_discovery_timesync_sources(now_ms);
    node.connections = std::move(connections);
    return node;
}

std::vector<discovery::TopologyBoardNode> Router::advertised_discovery_topology_for_link_locked(
    const RouterInner& st, uint64_t now_ms, bool link_local_enabled, std::optional<RouterSideId> exclude_side) const {
    Boards boards;
    boards.push_back(local_discovery_topology_board(st, now_ms, link_local_enabled));
    for (const auto& [route_side, route] : st.discovery_routes.get()) {
        if (exclude_side == route_side) continue;
        if (expired(now_ms, route.last_seen_ms)) continue;
        for (const auto& [announcer, sender_state] : route.announcers) {
            if (expired(now_ms, sender_state->last_seen_ms)) continue;
            if (sender_state->topology_boards->empty()) {
                const SharedStr sender = sender_arc();
                TopologyBoardNode fallback;
                fallback.sender_id = announcer;
                fallback.reachable_endpoints = sender_state->reachable;
                fallback.reachable_timesync_sources = sender_state->reachable_timesync_sources;
                fallback.connections.push_back(std::string(sender.view()));
                discovery::merge_topology_boards(boards, std::span<const TopologyBoardNode>(&fallback, 1));
            } else {
                // Merge the retained view directly. Cloning it first and
                // cloning again into the output doubled temporary strings.
                discovery::merge_topology_boards(boards, *sender_state->topology_boards);
                for (TopologyBoardNode& board : boards) {
                    if (board.sender_id != announcer) continue;
                    const SharedStr sender = sender_arc();
                    if (!contains(board.connections, std::string(sender.view()))) {
                        board.connections.push_back(std::string(sender.view()));
                    }
                    break;
                }
            }
        }
    }
    if (!link_local_enabled) {
        for (TopologyBoardNode& board : boards) {
            board.reachable_endpoints.erase(std::remove_if(board.reachable_endpoints.begin(),
                                                           board.reachable_endpoints.end(),
                                                           [](DataEndpoint ep) { return ep.is_link_local_only(); }),
                                            board.reachable_endpoints.end());
        }
    }
    discovery::normalize_topology_boards(boards);
    return boards;
}

// Remove `leaving` from every discovery route: its own announcer entry and
// every topology mention of it behind another announcer. Returns whether any
// route changed.
Result<bool> Router::remove_discovery_peer_locked(RouterInner& st, std::string_view leaving) {
    DiscoveryRoutes::Map before;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        SEDS_TRY_ASSIGN(DiscoverySideState copy, route.try_clone());
        before.emplace(side, std::move(copy));
    }
    DiscoveryRoutes::Map& routes = st.discovery_routes.get_mut();
    for (auto& [side, route] : routes) {
        (void)side;
        if (auto it = route.announcers.find(leaving); it != route.announcers.end()) route.announcers.erase(it);
        for (auto& [name, sender_state] : route.announcers) {
            (void)name;
            Boards& boards = make_mut(sender_state->topology_boards);
            boards.erase(std::remove_if(boards.begin(), boards.end(),
                                        [&](const TopologyBoardNode& board) { return board.sender_id == leaving; }),
                         boards.end());
            for (TopologyBoardNode& board : make_mut(sender_state->topology_boards)) {
                board.connections.erase(std::remove_if(board.connections.begin(), board.connections.end(),
                                                       [&](const std::string& peer) { return peer == leaving; }),
                                        board.connections.end());
            }
            refresh_sender_topology_state(*sender_state);
        }
        recompute_discovery_side_state(route);
    }
    for (auto it = routes.begin(); it != routes.end();) {
        if (it->second.announcers.empty()) {
            it = routes.erase(it);
        } else {
            ++it;
        }
    }
    return !(st.discovery_routes.get() == before);
}

bool Router::prune_discovery_routes_locked(RouterInner& st, uint64_t now_ms) {
    // Polling runs at the firmware service rate, not the advertisement rate.
    // Never clone the topology just to discover nothing expired. A read-only
    // check first keeps the cached memory charge of the routes (see
    // `DiscoveryRoutes`) when nothing would be pruned.
    auto sender_expired = [&](const DiscoverySenderState& sender) { return expired(now_ms, sender.last_seen_ms); };
    auto request_live = [&](const ManagedVariableSubscription& request) {
        return now_ms >= request.last_seen_ms && now_ms - request.last_seen_ms <= DISCOVERY_ROUTE_TTL_MS;
    };
    bool prunable = false;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        (void)side;
        for (const auto& [name, sender] : route.announcers) {
            (void)name;
            if (sender_expired(*sender)) prunable = true;
        }
        for (const ManagedVariableSubscription& request : route.requested_network_variables) {
            if (!request_live(request)) prunable = true;
        }
        if (route.announcers.empty() && route.requested_network_variables.empty()) prunable = true;
        if (prunable) break;
    }
    if (!prunable) return false;
    bool changed = false;
    DiscoveryRoutes::Map& routes = st.discovery_routes.get_mut();
    for (auto it = routes.begin(); it != routes.end();) {
        DiscoverySideState& route = it->second;
        const size_t before_peers = route.announcers.size();
        const size_t before_requests = route.requested_network_variables.size();
        for (auto peer = route.announcers.begin(); peer != route.announcers.end();) {
            if (sender_expired(*peer->second)) {
                peer = route.announcers.erase(peer);
            } else {
                ++peer;
            }
        }
        route.requested_network_variables.erase(
            std::remove_if(route.requested_network_variables.begin(), route.requested_network_variables.end(),
                           [&](const ManagedVariableSubscription& request) { return !request_live(request); }),
            route.requested_network_variables.end());
        if (before_peers != route.announcers.size() || before_requests != route.requested_network_variables.size()) {
            recompute_discovery_side_state(route);
            changed = true;
        }
        const bool keep = !route.announcers.empty() || !route.requested_network_variables.empty();
        changed = changed || !keep;
        if (keep) {
            ++it;
        } else {
            it = routes.erase(it);
        }
    }
    return changed;
}

std::pair<std::vector<DataEndpoint>, std::vector<std::string>> Router::advertised_summaries_from_topology_locked(
    const RouterInner& st, uint64_t now_ms, bool link_local_enabled, std::optional<RouterSideId> exclude_side,
    std::span<const discovery::TopologyBoardNode> topology) const {
    auto [endpoints, sources] = discovery::summarize_topology_boards(topology);
    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (exclude_side == side || expired(now_ms, route.last_seen_ms)) continue;
        for (const auto& [name, peer] : route.announcers) {
            (void)name;
            if (expired(now_ms, peer->last_seen_ms)) continue;
            for (DataEndpoint endpoint : peer->advertised_reachable) {
                if (!discovery::is_discovery_endpoint(endpoint) &&
                    (link_local_enabled || !endpoint.is_link_local_only()) && !contains(endpoints, endpoint)) {
                    endpoints.push_back(endpoint);
                }
            }
            for (const std::string& source : peer->advertised_reachable_timesync_sources) {
                if (!contains(sources, source)) sources.push_back(source);
            }
        }
    }
    endpoints.erase(std::remove_if(endpoints.begin(), endpoints.end(),
                                   [&](DataEndpoint endpoint) {
                                       return discovery::is_discovery_endpoint(endpoint) ||
                                              (!link_local_enabled && endpoint.is_link_local_only());
                                   }),
                    endpoints.end());
    small_sort::sort(std::span<DataEndpoint>(endpoints));
    small_sort::sort(std::span<std::string>(sources));
    return std::make_pair(std::move(endpoints), std::move(sources));
}

std::vector<DataEndpoint> Router::advertised_discovery_endpoints_for_link_locked(
    const RouterInner& st, uint64_t now_ms, bool link_local_enabled, std::optional<RouterSideId> exclude_side) const {
    std::vector<DataEndpoint> reachable_endpoints =
        discovery::summarize_topology_boards(
            advertised_discovery_topology_for_link_locked(st, now_ms, link_local_enabled, exclude_side))
            .first;
    // Compact advertisements can know routes before detailed topology
    // arrives. Preserve that reachability without assigning downstream
    // endpoints to the bridge.
    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (exclude_side == side || expired(now_ms, route.last_seen_ms)) continue;
        for (const auto& [name, sender] : route.announcers) {
            (void)name;
            if (!expired(now_ms, sender->last_seen_ms)) {
                reachable_endpoints.insert(reachable_endpoints.end(), sender->advertised_reachable.begin(),
                                           sender->advertised_reachable.end());
            }
        }
    }
    sort_dedup(reachable_endpoints);
    std::vector<DataEndpoint> out;
    for (DataEndpoint ep : reachable_endpoints) {
        if (!discovery::is_discovery_endpoint(ep) && (link_local_enabled || !ep.is_link_local_only())) {
            out.push_back(ep);
        }
    }
    return out;
}

std::vector<std::string> Router::advertised_discovery_timesync_sources_for_link_locked(
    const RouterInner& st, uint64_t now_ms, std::optional<RouterSideId> exclude_side) const {
    std::vector<std::string> sources =
        discovery::summarize_topology_boards(advertised_discovery_topology_for_link_locked(st, now_ms, true, exclude_side))
            .second;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (exclude_side == side || expired(now_ms, route.last_seen_ms)) continue;
        for (const auto& [name, sender] : route.announcers) {
            (void)name;
            if (!expired(now_ms, sender->last_seen_ms)) {
                sources.insert(sources.end(), sender->advertised_reachable_timesync_sources.begin(),
                               sender->advertised_reachable_timesync_sources.end());
            }
        }
    }
    sort_dedup(sources);
    return sources;
}

std::vector<DataType> Router::advertised_network_variables_for_link_locked(
    const RouterInner& st, uint64_t now_ms, std::optional<RouterSideId> exclude_side) const {
    std::vector<DataType> types;
    if (st.local_services) {
        for (uint32_t ty : st.local_services->managed_variable_types.iter()) types.push_back(DataType(ty));
    }
    for (const auto& [route_side, route] : st.discovery_routes.get()) {
        if (exclude_side == route_side) continue;
        if (!expired(now_ms, route.last_seen_ms)) {
            types.insert(types.end(), route.reachable_network_variables.begin(),
                         route.reachable_network_variables.end());
        }
    }
    sort_dedup(types);
    return types;
}

std::optional<std::string_view> Router::preferred_discovery_master_present_locked(const RouterInner& st,
                                                                                 uint64_t now_ms) const {
    if (!st.preferred_discovery_master) return std::nullopt;
    const std::string_view preferred = st.preferred_discovery_master->view();
    bool present = preferred == sender_arc().view();
    if (!present) {
        for (const auto& [side, route] : st.discovery_routes.get()) {
            (void)side;
            if (expired(now_ms, route.last_seen_ms)) continue;
            for (const auto& [name, peer] : route.announcers) {
                if (expired(now_ms, peer->last_seen_ms)) continue;
                if (name == preferred) {
                    present = true;
                } else {
                    for (const TopologyBoardNode& board : *peer->topology_boards) {
                        if (board.sender_id == preferred ||
                            std::find(board.connections.begin(), board.connections.end(), preferred) !=
                                board.connections.end()) {
                            present = true;
                            break;
                        }
                    }
                }
                if (present) break;
            }
            if (present) break;
        }
    }
    // Presence of the preferred master needs a name scan, not a cloned
    // topology and a graph election on each advertisement.
    if (present) return preferred;
    return std::nullopt;
}

std::string Router::discovery_master_sender_locked(const RouterInner& st, uint64_t now_ms) const {
    if (auto preferred = preferred_discovery_master_present_locked(st, now_ms)) return std::string(*preferred);
    const Boards boards = advertised_discovery_topology_for_link_locked(st, now_ms, true, std::nullopt);
    return discovery::elect_discovery_master(sender_arc().view(), boards);
}

#if SEDSNET_FEATURE_TIMESYNC
bool Router::side_is_slow_control_link_locked(const RouterInner& st, RouterSideId side_id, uint64_t now_ms) {
    auto it = st.adaptive_route_stats.find(side_id);
    if (it == st.adaptive_route_stats.end()) return false;
    const AdaptiveRouteStats& stats = it->second;
    const bool recent_slow =
        stats.last_slow_observed_ms > 0 &&
        sat_sub_u64(now_ms, stats.last_slow_observed_ms) <= discovery::DISCOVERY_SLOW_LINK_FULL_INTERVAL_MS;
    return stats.sample_count > 0 &&
           ((stats.estimated_bandwidth_bps > 0 && stats.estimated_bandwidth_bps <= CONTROL_SLOW_LINK_CAPACITY_BPS) ||
            recent_slow);
}
#endif

std::optional<DiscoveryAdvertiseLevel> Router::discovery_level_for_side_locked(RouterInner& st, RouterSideId side_id,
                                                                               uint64_t now_ms) {
    DiscoverySideThrottleState& throttle = st.discovery_side_throttle[side_id];
    if (!throttle.has_sent_full()) {
        throttle.set_has_sent_full(true);
        throttle.set_pending_incremental(false);
        throttle.incremental_retries_remaining = 0;
        throttle.next_ping_ms = sat_add_u64(now_ms, discovery::DISCOVERY_SLOW_LINK_PING_INTERVAL_MS);
        return DiscoveryAdvertiseLevel::Full;
    }
    if (throttle.pending_incremental()) {
        if (throttle.incremental_retries_remaining > 0) throttle.incremental_retries_remaining -= 1;
        throttle.set_pending_incremental(throttle.incremental_retries_remaining > 0);
        return DiscoveryAdvertiseLevel::Incremental;
    }
    // Stable links carry only a small liveness announcement. Route and schema
    // snapshots are emitted on changes or explicit recovery requests.
    if (throttle.liveness_due(now_ms)) {
        throttle.next_ping_ms = sat_add_u64(now_ms, discovery::DISCOVERY_SLOW_LINK_PING_INTERVAL_MS);
        return DiscoveryAdvertiseLevel::MinimalPing;
    }
    return std::nullopt;
}

#if SEDSNET_FEATURE_TIMESYNC
bool Router::is_timesync_type(DataType ty) {
    return ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
           ty == DataType::TIME_SYNC_RESPONSE;
}

bool Router::timesync_allowed_for_side_locked(const RouterInner& st, RouterSideId side_id, DataType ty,
                                              uint64_t now_ms) {
    if (!is_timesync_type(ty)) return true;
    if (!side_is_slow_control_link_locked(st, side_id, now_ms)) return true;
    // A routing/availability check is not a successful transmission. Keep the
    // allowance available across retries and commit only on acceptance.
    auto it = st.timesync_side_throttle.find(side_id);
    return it == st.timesync_side_throttle.end() || now_ms >= it->second.next_allowed_ms;
}

std::vector<RouterSideId> Router::filter_timesync_sides_locked(const RouterInner& st, DataType ty, uint64_t now_ms,
                                                               std::vector<RouterSideId> sides) {
    std::vector<RouterSideId> out;
    for (RouterSideId side : sides) {
        if (timesync_allowed_for_side_locked(st, side, ty, now_ms)) out.push_back(side);
    }
    return out;
}

std::vector<DiscoveryCandidateMatch> Router::filter_timesync_matches_locked(const RouterInner& st, DataType ty,
                                                                            uint64_t now_ms,
                                                                            std::vector<DiscoveryCandidateMatch> matches) {
    std::vector<DiscoveryCandidateMatch> out;
    for (const DiscoveryCandidateMatch& m : matches) {
        if (timesync_allowed_for_side_locked(st, m.side, ty, now_ms)) out.push_back(m);
    }
    return out;
}
#endif

}  // namespace sedsnet::router
