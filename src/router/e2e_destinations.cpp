// Port of src/router/e2e_destinations.rs: end-to-end reliable TX tracking
// and discovered destination selection.
#include "small_map.hpp"
#include <algorithm>
#include <charconv>
#include <deque>
#include <set>
#include <string_view>

#include "router.hpp"

namespace sedsnet::router {

namespace {

/// Rust `str::parse::<u32>()`: optional '+', decimal digits, no overflow.
std::optional<uint32_t> parse_u32(std::string_view digits) {
    if (!digits.empty() && digits[0] == '+') digits.remove_prefix(1);
    if (digits.empty()) return std::nullopt;
    uint32_t value = 0;
    auto res = std::from_chars(digits.data(), digits.data() + digits.size(), value, 10);
    if (res.ec != std::errc() || res.ptr != digits.data() + digits.size()) return std::nullopt;
    return value;
}

template <class T>
bool contains(const std::vector<T>& v, const T& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}

std::span<const DataEndpoint> eps_span(const EndpointList& eps) {
    return std::span<const DataEndpoint>(eps.begin(), eps.size());
}

}  // namespace

void Router::remember_end_to_end_reliable_tx_locked(RouterInner& st, uint64_t packet_id) {
    size_t cap = std::max<size_t>(config::runtime_reliable_max_end_to_end_pending(), 1);
    VecDeque<uint64_t>& order = st.end_to_end_reliable_tx_order;
    size_t i = 0;
    while (i < order.len()) {
        uint64_t id = order[i];
        if (st.end_to_end_reliable_tx.count(id) != 0 && id != packet_id) {
            ++i;
        } else {
            (void)order.remove(i);
        }
    }
    while (order.len() >= cap) {
        std::optional<uint64_t> oldest = order.pop_front();
        if (!oldest) break;
        st.end_to_end_reliable_tx.erase(*oldest);
    }
    order.push_back(packet_id);
}

Result<OrdMap<uint64_t, RouterSideId>> Router::expected_end_to_end_destinations_locked(
    const RouterInner& st, const RouterItem& data, std::optional<RouterSideId> exclude, bool managed,
    bool resolve_proxy_segment) const {
    using Out = OrdMap<uint64_t, RouterSideId>;
    SEDS_TRY_ASSIGN(auto route_info, item_route_info(data));
    const EndpointList& eps = route_info.first;
    const DataType ty = route_info.second;
    // A newly resolved proxy subtree must not wait for its original publisher:
    // self-originated echoes are intentionally not delivered. Existing frozen
    // cohorts are never rewritten. Ambiguous/unresolved compact senders remove
    // no candidate; do not guess from a 32-bit hash.
    std::optional<uint64_t> original_publisher;
    if (resolve_proxy_segment) {
        if (const Packet* packet = data.as_packet()) {
            std::string_view sender = packet->sender();
            constexpr std::string_view prefix = "@addr:";
            std::optional<uint32_t> address;
            if (sender.substr(0, prefix.size()) == prefix) address = parse_u32(sender.substr(prefix.size()));
            if (address) {
                if (auto host = hostname_for_address_borrowed_locked(st, *address)) original_publisher = sender_hash(*host);
            } else {
                original_publisher = sender_hash(sender);
            }
        } else {
            auto outer = shared_bytes::with_slice(*data.as_packed(), [](std::span<const uint8_t> view) -> Result<uint32_t> {
                SEDS_TRY_ASSIGN(wire_format::RoutingEnvelope envelope, wire_format::peek_routing_envelope_unchecked(view));
                return envelope.source_address;
            });
            SEDS_TRY_ASSIGN(Result<uint32_t> inner, std::move(outer));
            SEDS_TRY_ASSIGN(uint32_t address, std::move(inner));
            if (auto host = hostname_for_address_borrowed_locked(st, address)) original_publisher = sender_hash(*host);
        }
    }

    // A targeted proxy creates a separate downstream contract. All other
    // dispatch/retry planning must retain the existing frozen owner set.
    // (`frozen_envelope` keeps an encoded target set's frame bytes alive.)
    std::optional<wire_format::RoutingEnvelope> frozen_envelope;
    wire_format::TargetSenderSet frozen_targets = wire_format::TargetSenderSet::Hashes({});
    if (!resolve_proxy_segment) {
        if (const Packet* packet = data.as_packet()) {
            frozen_targets = wire_format::TargetSenderSet::Hashes(packet->wire_target_senders());
        } else {
            SEDS_TRY_ASSIGN(frozen_envelope, wire_format::peek_routing_envelope_unchecked(data.as_packed()->span()));
            frozen_targets = frozen_envelope->target_sender_set();
        }
    }
    const uint64_t now_ms = clock->now_ms();
    const bool restrict_link_local = endpoints_are_link_local_only(eps_span(eps));
    const size_t limit = std::max<size_t>(config::runtime_reliable_max_end_to_end_pending(), 1);
    const auto& sides = st.sides.get();
    auto side_ref_of = [&](RouterSideId side) -> const RouterSide* {
        if (side >= sides.size() || !sides[side]) return nullptr;
        return &*sides[side];
    };
    // Managed-variable ownership is advertised independently from normal
    // endpoint handlers. Using topology-board endpoint overlap here can
    // silently narrow a variable update to one segment once detailed topology
    // arrives. Freeze one destination contract per advertising segment
    // instead; its announcer is the segment router that can ACK and replicate
    // the value to the owners behind it.
    if (managed || st.is_managed_variable(ty.as_u32())) {
        Out out;
        for (const auto& [side, route] : st.discovery_routes.get()) {
            if (std::optional<RouterSideId>(side) == exclude) continue;
            if (sat_sub_u64(now_ms, route.last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
            const RouterSide* side_ptr = side_ref_of(side);
            if (side_ptr == nullptr) continue;
            if (restrict_link_local && !side_ptr->opts.link_local_enabled) continue;
            if (!route_allowed_locked(st, exclude, ty, side)) continue;
            for (const auto& [sender_id, sender_state] : route.announcers) {
                if (sat_sub_u64(now_ms, sender_state->last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS ||
                    !contains(sender_state->reachable_network_variables, ty) ||
                    !is_end_to_end_destination_sender(sender_id) ||
                    original_publisher == std::optional<uint64_t>(sender_hash(sender_id))) {
                    continue;
                }
                uint64_t owner = sender_hash(sender_id);
                if (!frozen_targets.is_empty() && !frozen_targets.contains(owner)) continue;
                out.insert_or_assign(owner, side);
                if (out.size() >= limit) return out;
            }
        }
        return out;
    }
    SEDS_TRY_ASSIGN(std::optional<uint64_t> control_target, reliable_control_target_packet_id(data));
    const bool prefer_best_overlap = is_reliable_type(ty) && !control_target.has_value();
    ScoringEndpoints scoring_eps = preferred_scoring_endpoints(eps_span(eps), prefer_best_overlap);
    size_t best_overlap = 0;
    Out out;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (std::optional<RouterSideId>(side) == exclude) continue;
        if (sat_sub_u64(now_ms, route.last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
        const RouterSide* side_ptr = side_ref_of(side);
        if (side_ptr == nullptr) continue;
        if (restrict_link_local && !side_ptr->opts.link_local_enabled) continue;
        if (!route_allowed_locked(st, exclude, ty, side)) continue;
        for (const auto& [name, sender_state] : route.announcers) {
            if (sat_sub_u64(now_ms, sender_state->last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
            for (const discovery::TopologyBoardNode& board : *sender_state->topology_boards) {
                if (!is_end_to_end_destination_sender(board.sender_id) ||
                    original_publisher == std::optional<uint64_t>(sender_hash(board.sender_id))) {
                    continue;
                }
                uint64_t owner = sender_hash(board.sender_id);
                if (!frozen_targets.is_empty() && !frozen_targets.contains(owner)) continue;
                size_t overlap = endpoint_overlap_count(board.reachable_endpoints, scoring_eps.as_slice());
                if (overlap > 0) {
                    if (prefer_best_overlap) {
                        if (overlap < best_overlap) continue;
                        if (overlap > best_overlap) {
                            out.clear();
                            best_overlap = overlap;
                        }
                        // Keep only the first bounded cohort at the best score.
                        // Later higher scores replace it; no second candidate
                        // vector or allocation pass is needed.
                        if (out.size() >= limit) continue;
                    }
                    out.insert_or_assign(owner, side);
                    if (!prefer_best_overlap && out.size() >= limit) return out;
                }
            }
        }
    }
    return out;
}

std::vector<DiscoveryCandidateMatch> Router::discovered_route_candidates_locked(
    const RouterInner& st, std::optional<RouterSideId> exclude, DataType ty, std::span<const DataEndpoint> eps,
    wire_format::TargetSenderSet target_senders, bool prefer_nonlocal,
    std::optional<std::string_view> preferred_timesync_source) const {
    const bool restrict_link_local = endpoints_are_link_local_only(eps);
    const uint64_t now_ms = clock->now_ms();
    ScoringEndpoints scoring = preferred_scoring_endpoints(eps, prefer_nonlocal);
    std::span<const DataEndpoint> scoring_eps = scoring.as_slice();
    bool has_variable_owner = false;
    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (exclude != std::optional<RouterSideId>(side) &&
            sat_sub_u64(now_ms, route.last_seen_ms) <= discovery::DISCOVERY_ROUTE_TTL_MS &&
            contains(route.reachable_network_variables, ty)) {
            has_variable_owner = true;
            break;
        }
    }
    std::vector<DiscoveryCandidateMatch> out;
    std::vector<RouterSideId> unique_endpoint_fallbacks;
    const auto& sides = st.sides.get();

    for (const auto& [side, route] : st.discovery_routes.get()) {
        if (exclude == std::optional<RouterSideId>(side) ||
            sat_sub_u64(now_ms, route.last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) {
            continue;
        }
        if (restrict_link_local) {
            bool disabled = true;
            if (side < sides.size() && sides[side]) disabled = !sides[side]->opts.link_local_enabled;
            if (disabled) continue;
        }
        if (!route_allowed_locked(st, exclude, ty, side)) continue;
        if (!target_senders.is_empty() && !side_matches_target_senders_locked(st, side, target_senders, now_ms)) {
            bool any = false;
            for (DataEndpoint ep : scoring_eps) {
                if (contains(route.reachable, ep)) {
                    any = true;
                    break;
                }
            }
            if (any) unique_endpoint_fallbacks.push_back(side);
            continue;
        }
        if (!target_senders.is_empty()) {
            out.push_back(DiscoveryCandidateMatch{side, SIZE_MAX});
            continue;
        }
        if (has_variable_owner) {
            if (contains(route.reachable_network_variables, ty)) out.push_back(DiscoveryCandidateMatch{side, SIZE_MAX});
            continue;
        }
        if (preferred_timesync_source) {
            bool hit = false;
            for (const std::string& s : route.reachable_timesync_sources) {
                if (s == *preferred_timesync_source) {
                    hit = true;
                    break;
                }
            }
            if (hit) {
                out.push_back(DiscoveryCandidateMatch{side, SIZE_MAX});
                continue;
            }
        }
        size_t overlap = endpoint_overlap_count(route.reachable, scoring_eps);
        if (overlap > 0) out.push_back(DiscoveryCandidateMatch{side, overlap});
    }
    if (!target_senders.is_empty() && out.empty() && unique_endpoint_fallbacks.size() == 1) {
        out.push_back(DiscoveryCandidateMatch{unique_endpoint_fallbacks[0], SIZE_MAX});
    }
    return out;
}

/// Remove reflected discovery routes when another side advertises a shorter
/// topology path to the destination endpoint. A multi-side Router must make
/// this choice before adaptive weighting; otherwise an endpoint learned
/// directly and through a remote bridge can be sent down either side with
/// equal probability.
void Router::retain_shortest_discovery_candidates_locked(const RouterInner& st,
                                                         std::vector<DiscoveryCandidateMatch>& matches,
                                                         std::span<const DataEndpoint> endpoints,
                                                         wire_format::TargetSenderSet target_senders, uint64_t now_ms) {
    if (matches.size() <= 1 || endpoints.empty()) return;

    auto route_distance = [&](RouterSideId side, std::optional<uint64_t> target_sender) -> std::optional<size_t> {
        const DiscoverySideState* route = st.discovery_routes.find(side);
        if (route == nullptr) return std::nullopt;
        std::optional<size_t> best;
        for (const auto& [announcer, state] : route->announcers) {
            if (sat_sub_u64(now_ms, state->last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
            const std::vector<discovery::TopologyBoardNode>& boards = *state->topology_boards;
            auto is_target = [&](const discovery::TopologyBoardNode& board) {
                if (target_sender) return sender_hash(board.sender_id) == *target_sender;
                for (DataEndpoint endpoint : endpoints) {
                    if (contains(board.reachable_endpoints, endpoint)) return true;
                }
                return false;
            };
            std::optional<size_t> found;
            bool any_target = false;
            for (const auto& board : boards) {
                if (is_target(board)) {
                    any_target = true;
                    break;
                }
            }
            // Targets are already owned by the topology snapshot. Avoid
            // allocating a second set of their borrowed names.
            if (!any_target) {
                bool hit = false;
                if (target_sender) {
                    for (const auto& board : boards) {
                        if (sender_hash(board.sender_id) == *target_sender) {
                            hit = true;
                            break;
                        }
                    }
                } else {
                    for (DataEndpoint endpoint : state->reachable) {
                        if (std::find(endpoints.begin(), endpoints.end(), endpoint) != endpoints.end()) {
                            hit = true;
                            break;
                        }
                    }
                }
                if (hit) found = SIZE_MAX / 2;
            } else {
                OrdSet<std::string_view> visited;
                std::deque<std::pair<std::string_view, size_t>> pending;
                pending.emplace_back(std::string_view(announcer), 0);
                while (!pending.empty() && !found) {
                    auto [sender, distance] = pending.front();
                    pending.pop_front();
                    if (!visited.insert(sender).second) continue;
                    for (const auto& board : boards) {
                        if (board.sender_id == sender) {
                            if (is_target(board)) {
                                found = distance;
                                break;
                            }
                            for (const std::string& peer : board.connections) {
                                if (visited.count(std::string_view(peer)) == 0) {
                                    pending.emplace_back(std::string_view(peer), distance + 1);
                                }
                            }
                        } else if (visited.count(std::string_view(board.sender_id)) == 0) {
                            bool connected = false;
                            for (const std::string& peer : board.connections) {
                                if (peer == sender) {
                                    connected = true;
                                    break;
                                }
                            }
                            if (connected) pending.emplace_back(std::string_view(board.sender_id), distance + 1);
                        }
                    }
                }
            }
            if (found && (!best || *found < *best)) best = found;
        }
        return best;
    };

    std::vector<std::optional<uint64_t>> route_targets;
    for (uint64_t target : target_senders.iter()) route_targets.emplace_back(target);
    if (target_senders.is_empty()) route_targets.emplace_back(std::nullopt);
    OrdSet<RouterSideId> selected;
    for (const std::optional<uint64_t>& target : route_targets) {
        std::vector<std::pair<RouterSideId, size_t>> distances;
        for (const DiscoveryCandidateMatch& candidate : matches) {
            if (auto distance = route_distance(candidate.side, target)) distances.emplace_back(candidate.side, *distance);
        }
        if (distances.empty()) continue;
        size_t best = SIZE_MAX;
        for (const auto& d : distances) best = std::min(best, d.second);
        for (const auto& d : distances) {
            if (d.second == best) selected.insert(d.first);
        }
    }
    if (!selected.empty()) {
        std::erase_if(matches, [&](const DiscoveryCandidateMatch& candidate) { return selected.count(candidate.side) == 0; });
    }
}

/// Distinct endpoint roles are multicast destinations, not interchangeable
/// paths. Pick one shortest path per role and reuse an already selected side
/// when it covers that role; adaptive choice remains within redundant paths.
std::vector<RouterSideId> Router::select_endpoint_role_sides_locked(RouterInner& st,
                                                                    std::optional<RouterSideId> exclude,
                                                                    std::span<const DataEndpoint> endpoints,
                                                                    std::span<const DiscoveryCandidateMatch> matches,
                                                                    uint64_t now_ms, FrameHint hint) const {
    std::vector<RouterSideId> selected;
    for (const DataEndpoint& endpoint : endpoints) {
        std::vector<DiscoveryCandidateMatch> candidates;
        for (const DiscoveryCandidateMatch& candidate : matches) {
            const DiscoverySideState* route = st.discovery_routes.find(candidate.side);
            if (route != nullptr && contains(route->reachable, endpoint)) candidates.push_back(candidate);
        }
        retain_shortest_discovery_candidates_locked(st, candidates, std::span<const DataEndpoint>(&endpoint, 1),
                                                    wire_format::TargetSenderSet::Hashes({}), now_ms);
        bool covered = false;
        for (const DiscoveryCandidateMatch& candidate : candidates) {
            if (contains(selected, candidate.side)) {
                covered = true;
                break;
            }
        }
        if (covered) continue;
        std::vector<RouterSideId> candidate_sides;
        candidate_sides.reserve(candidates.size());
        for (const DiscoveryCandidateMatch& candidate : candidates) candidate_sides.push_back(candidate.side);
        std::vector<RouterSideId> sides = apply_route_selection_locked(st, exclude, std::move(candidate_sides),
                                                                       RouteSelectionOrigin::Discovered(hint));
        for (RouterSideId side : sides) {
            if (!contains(selected, side)) selected.push_back(side);
        }
    }
    return selected;
}

std::vector<RouterSideId> Router::select_discovered_candidate_sides_locked(
    RouterInner& st, std::pair<const RouterItem&, DataType> packet, std::optional<RouterSideId> exclude,
    wire_format::TargetSenderSet target_senders, bool prefer_best_overlap,
    std::vector<DiscoveryCandidateMatch> matches) const {
    const RouterItem& data = packet.first;
    const DataType ty = packet.second;
    // A frame naming several destinations fans out to every candidate side
    // (each may lead to a different one). Every candidate reaches a single
    // named destination: they are redundant paths and the scheduler picks
    // (receipts and replays recover a loss; a copy per path saturates the
    // slower one).
    RouteSelectionOrigin discovered_origin =
        (has_typed_route_overrides_locked(st, exclude, ty) || !target_senders.skip(1).is_empty() ||
         (!routing_config::local_services(cfg.role) && is_reliable_type(ty)))
            ? RouteSelectionOrigin::Flood()
            : RouteSelectionOrigin::Discovered(FrameHint::of(data, ty));

    bool any_max = false;
    for (const auto& m : matches) any_max |= m.overlap == SIZE_MAX;
    if (any_max) std::erase_if(matches, [](const DiscoveryCandidateMatch& m) { return m.overlap != SIZE_MAX; });

    std::vector<RouterSideId> selected;
    if (prefer_best_overlap) {
        size_t best_overlap = 0;
        for (const auto& m : matches) best_overlap = std::max(best_overlap, m.overlap);
        for (const auto& m : matches) {
            if (m.overlap == best_overlap) selected.push_back(m.side);
        }
    } else {
        for (const auto& m : matches) selected.push_back(m.side);
    }

    if (st.forwarded_receipts.get() && is_reliable_type(ty)) {
        EndpointList eps;
        auto info = item_route_info(data);
        if (info.is_ok()) eps = std::move(info.value().first);
        selected = filter_end_to_end_satisfied_sides_locked(st, data, std::move(selected), eps_span(eps), ty);
    }

    // Replicated managed state follows its advertised owner contract.
    // Ordinary application types use the same route selection regardless of
    // their configured names.
    bool has_distributed_variable_owners = false;
    for (RouterSideId side : selected) {
        const DiscoverySideState* route = st.discovery_routes.find(side);
        if (route != nullptr && contains(route->reachable_network_variables, ty)) {
            has_distributed_variable_owners = true;
            break;
        }
    }
    if (has_distributed_variable_owners) return selected;
    return apply_route_selection_locked(st, exclude, std::move(selected), discovered_origin);
}

void Router::note_end_to_end_acked_destination_locked(RouterInner& st, uint64_t packet_id, uint64_t sender_hash) {
    std::unique_ptr<ForwardedReceiptCache>& cache_ptr = st.forwarded_receipts.get_mut();
    if (!cache_ptr) cache_ptr = std::make_unique<ForwardedReceiptCache>();
    ForwardedReceiptCache& cache = *cache_ptr;
    size_t entry_cap = std::max<size_t>(config::runtime_reliable_max_end_to_end_ack_cache(), 1);
    {
        size_t i = 0;
        while (i < cache.order.len()) {
            uint64_t id = cache.order[i];
            if (cache.destinations.count(id) != 0 && id != packet_id) {
                ++i;
            } else {
                (void)cache.order.remove(i);
            }
        }
    }
    while (cache.order.len() >= entry_cap) {
        std::optional<uint64_t> oldest = cache.order.pop_front();
        if (!oldest) break;
        cache.destinations.erase(*oldest);
        cache.replays.erase(*oldest);
    }
    cache.order.push_back(packet_id);

    OrdSet<uint64_t>& acked = cache.destinations[packet_id];
    size_t sender_cap = std::max<size_t>(config::runtime_reliable_max_end_to_end_pending(), 1);
    if (acked.size() < sender_cap || acked.count(sender_hash) != 0) acked.insert(sender_hash);
}

}  // namespace sedsnet::router
