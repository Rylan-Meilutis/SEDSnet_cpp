// Port of src/router/route_plan.rs: route plan cache, discovery route tables
// and remote side planning.
#include "router.hpp"
#include "platform.hpp"

#include <algorithm>

#include "../config.hpp"
#include "message_meta.hpp"

namespace sedsnet::router {

// ---------------------------------------------------------------------------
// RoutePlanCache
// ---------------------------------------------------------------------------

std::optional<std::optional<RouterSideId>> RoutePlanCache::lookup(const RoutePlanKey& key,
                                                                  RoutePlanFingerprint fingerprint,
                                                                  uint64_t now_ms) const {
    for (const auto& slot : entries) {
        if (!slot) continue;
        const RoutePlanEntry& entry = *slot;
        if (entry.key == key && entry.fingerprint == fingerprint && entry.built_ms <= now_ms &&
            now_ms <= entry.valid_until_ms) {
            return entry.side;
        }
    }
    return std::nullopt;
}

void RoutePlanCache::insert(RoutePlanEntry entry) {
    size_t slot = static_cast<size_t>(next);
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i] && entries[i]->key == entry.key) {
            slot = i;
            break;
        }
    }
    entries[slot] = entry;
    if (slot == static_cast<size_t>(next)) {
        next = static_cast<uint8_t>((slot + 1) % ROUTE_PLAN_SLOTS);
    }
}

// ---------------------------------------------------------------------------
// DiscoveryRoutes
// ---------------------------------------------------------------------------

size_t DiscoveryRoutes::byte_cost() const {
    if (cost_) return *cost_;
    size_t cost = 0;
    for (const auto& [side, route] : map_) {
        cost = sat_add(cost, RouterInner::discovery_route_byte_cost(side, route));
    }
    cost_ = cost;
    return cost;
}

void DiscoveryRoutes::note_revival() { generation_ += 1; }

uint64_t DiscoveryRoutes::liveness_deadline(uint64_t now_ms) const {
    auto expiry = [](uint64_t last_seen_ms) { return sat_add_u64(last_seen_ms, discovery::DISCOVERY_ROUTE_TTL_MS); };
    uint64_t deadline = UINT64_MAX;
    for (const auto& [side, route] : map_) {
        (void)side;
        const uint64_t route_expiry = expiry(route.last_seen_ms);
        if (route_expiry >= now_ms) deadline = std::min(deadline, route_expiry);
        for (const auto& [name, sender] : route.announcers) {
            (void)name;
            const uint64_t sender_expiry = expiry(sender->last_seen_ms);
            if (sender_expiry >= now_ms) deadline = std::min(deadline, sender_expiry);
        }
    }
    return deadline;
}

// ---------------------------------------------------------------------------
// impl Router
// ---------------------------------------------------------------------------

std::optional<std::pair<RoutePlanKey, std::optional<uint64_t>>> Router::route_plan_key(
    const RouterItem& data, std::optional<RouterSideId> exclude) {
    const SharedBytes* packed = data.as_packed();
    if (packed == nullptr) return std::nullopt;
    const std::span<const uint8_t> bytes(*packed);
    auto frame = wire_format::peek_routing_frame_info_unchecked(bytes);
    if (frame.is_err()) return std::nullopt;
    auto key = route_plan_key_for(frame->envelope, exclude);
    if (!key) return std::nullopt;
    // Reliable plans skip owners that already acknowledged this packet.
    std::optional<uint64_t> receipt;
    if (is_reliable_type(frame->envelope.ty)) {
        auto id = wire_format::framed_packet_id(bytes, *frame);
        if (!id) return std::nullopt;
        receipt = *id;
    }
    return std::make_pair(*key, receipt);
}

std::optional<RoutePlanKey> Router::route_plan_key_for(const wire_format::RoutingEnvelope& env,
                                                       std::optional<RouterSideId> exclude) {
    if (is_internal_control_type(env.ty) || env.target_sender_count() > ROUTE_PLAN_KEY_TARGETS) {
        return std::nullopt;
    }
    std::array<uint64_t, ROUTE_PLAN_KEY_TARGETS> targets{};
    {
        const std::vector<uint64_t> senders = env.target_senders();
        for (size_t i = 0; i < targets.size() && i < senders.size(); ++i) targets[i] = senders[i];
    }
    RoutePlanEndpoints endpoints;
    const auto list = env.endpoint_list_bytes();
    if (list && list->size() <= ROUTE_PLAN_KEY_LIST_BYTES) {
        std::array<uint8_t, ROUTE_PLAN_KEY_LIST_BYTES> encoded{};
        std::copy(list->begin(), list->end(), encoded.begin());
        endpoints = RoutePlanEndpoints::Encoded(encoded, static_cast<uint8_t>(list->size()));
    } else {
        std::array<uint32_t, ROUTE_PLAN_KEY_ENDPOINTS> ids{};
        size_t count = 0;
        bool overflow = false;
        env.for_each_endpoint([&](DataEndpoint ep) {
            if (overflow) return;
            const uint32_t id = ep.as_u32();
            if (std::find(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(count), id) ==
                ids.begin() + static_cast<std::ptrdiff_t>(count)) {
                if (count >= ids.size()) {
                    overflow = true;
                    return;
                }
                ids[count] = id;
                count += 1;
            }
        });
        if (overflow) return std::nullopt;
        std::sort(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(count));
        endpoints = RoutePlanEndpoints::List(ids, static_cast<uint8_t>(count));
    }
    RoutePlanKey key;
    key.ty = env.ty.as_u32();
    key.exclude = exclude;
    key.endpoints = endpoints;
    key.targets = targets;
    key.target_count = static_cast<uint8_t>(env.target_sender_count());
    return key;
}

RoutePlanFingerprint Router::route_plan_fingerprint(const RouterInner& st) {
    RoutePlanFingerprint fp;
    fp.schema = config::schema_generation();
    fp.routes = st.discovery_routes.generation();
    fp.sides = st.sides.generation();
    fp.overrides = st.route_overrides.generation();
    fp.typed_overrides = st.typed_route_overrides.generation();
    fp.sender = st.local_sender_hash;
    return fp;
}

bool Router::receipts_unfiltered(const RouterInner& st, std::optional<uint64_t> receipt) {
    if (!receipt) return true;
    const auto& cache = st.forwarded_receipts.get();
    return !cache || cache->destinations.find(*receipt) == cache->destinations.end();
}

std::optional<std::optional<RouterSideId>> Router::cached_route_plan_locked(const RouterInner& st,
                                                                            const RoutePlanKey& key,
                                                                            std::optional<uint64_t> receipt,
                                                                            uint64_t now_ms) {
    if (st.is_managed_variable(key.ty) || !receipts_unfiltered(st, receipt)) return std::nullopt;
    return st.route_plans.lookup(key, route_plan_fingerprint(st), now_ms);
}

// Reachability is a query, not a transmission: it must not spend clock
// allowances or advance weighted/adaptive cursors before actual dispatch.
//
// Plain transit (an untargeted best-effort application frame) reuses a plan
// computed under the same schema, routes, sides and route policies, within
// the time its live routes are certain to stay live. Only plans whose
// selection had at most one candidate are cached, so a cached answer never
// skips a weighted or adaptive selection step.
Result<RemoteSidePlan> Router::remote_side_plan_with_selection(const RouterItem& data,
                                                               std::optional<RouterSideId> exclude,
                                                               bool select_routes) const {
    if (auto keyed = route_plan_key(data, exclude)) {
        const RoutePlanKey& key = keyed->first;
        const std::optional<uint64_t> receipt = keyed->second;
        const uint64_t now_ms = clock->now_ms();
        std::optional<std::pair<RoutePlanFingerprint, uint32_t>> fingerprint;
        std::optional<std::optional<RouterSideId>> cached;
        {
            auto st = state.lock();
            cached = cached_route_plan_locked(*st, key, receipt, now_ms);
            if (!cached && !st->is_managed_variable(key.ty) && receipts_unfiltered(*st, receipt)) {
                fingerprint = std::make_pair(route_plan_fingerprint(*st), st->forwarded_receipts.generation());
            }
        }
        if (cached) {
#if SEDSNET_TEST_HOOKS
            verify_cached_route_plan(data, exclude, select_routes, *cached);
#endif
            RemoteSidePlan plan;
            if (*cached) plan.target.push_back(**cached);
            return plan;
        }
        bool pure = true;
        SEDS_TRY_ASSIGN(RemoteSidePlan plan, remote_side_plan_uncached(data, exclude, select_routes, pure));
        const std::vector<RouterSideId>& sides = plan.target;
        if (fingerprint && pure && sides.size() <= 1) {
            auto st = state.lock();
            // Receipt state unchanged too: the plan saw no receipt filter.
            if (route_plan_fingerprint(*st) == fingerprint->first &&
                st->forwarded_receipts.generation() == fingerprint->second) {
                const uint64_t valid_until_ms = st->discovery_routes.liveness_deadline(now_ms);
                RoutePlanEntry entry;
                entry.key = key;
                entry.fingerprint = fingerprint->first;
                entry.built_ms = now_ms;
                entry.valid_until_ms = valid_until_ms;
                if (!sides.empty()) entry.side = sides.front();
                st->route_plans.insert(entry);
            }
        }
        return plan;
    }
    bool pure = true;
    return remote_side_plan_uncached(data, exclude, select_routes, pure);
}

Result<std::pair<PlannedSides, lock::RouterMutex<RouterInner>::Guard>> Router::remote_side_plan_locked(
    const RouterItem& data, std::optional<RouterSideId> exclude) const {
    if (auto keyed = route_plan_key(data, exclude)) {
        const uint64_t now_ms = clock->now_ms();
        std::optional<lock::RouterMutex<RouterInner>::Guard> st(std::in_place, state.lock());
        if (auto side = cached_route_plan_locked(**st, keyed->first, keyed->second, now_ms)) {
#if SEDSNET_TEST_HOOKS
            st.reset();
            verify_cached_route_plan(data, exclude, true, *side);
            st.emplace(state.lock());
#endif
            return std::make_pair(PlannedSides::One(*side), std::move(*st));
        }
    }
    SEDS_TRY_ASSIGN(RemoteSidePlan plan, remote_side_plan(data, exclude));
    return std::make_pair(PlannedSides::Many(std::move(plan.target)), state.lock());
}

#if SEDSNET_TEST_HOOKS
// Tests recompute every cached plan the full way and require the same answer:
// the existing suite then exercises the cache's invalidation.
void Router::verify_cached_route_plan(const RouterItem& data, std::optional<RouterSideId> exclude, bool select_routes,
                                      std::optional<RouterSideId> cached) const {
    route_plan_test_counter::note_verified();
    bool pure = true;
    auto plan = remote_side_plan_uncached(data, exclude, select_routes, pure);
    if (plan.is_err()) SEDSNET_PANIC("cached route plan has a full plan");  // "cached route plan has a full plan"
    const std::vector<RouterSideId>& sides = plan.value().target;
    if (!pure) SEDSNET_PANIC("cached route plan required a selection step");  // "cached route plan required a selection step"
    std::optional<RouterSideId> first;
    if (!sides.empty()) first = sides.front();
    if (first != cached) SEDSNET_PANIC("cached route plan differs from the full plan");  // "cached route plan differs from the full plan"
    if (sides.size() > 1) SEDSNET_PANIC("cached route plan lost a side");  // "cached route plan lost a side"
}
#endif

Result<RemoteSidePlan> Router::remote_side_plan_uncached(const RouterItem& data, std::optional<RouterSideId> exclude,
                                                         bool select_routes, bool& pure) const {
    SEDS_TRY_ASSIGN(auto route_info, item_route_info(data));
    const EndpointList eps = std::move(route_info.first);
    const DataType ty = route_info.second;
    auto select_sides = [&](RouterInner& st, std::vector<RouterSideId> sides,
                            RouteSelectionOrigin origin) -> std::vector<RouterSideId> {
        if (sides.size() > 1) pure = false;
        sides = filter_end_to_end_satisfied_sides_locked(st, data, std::move(sides), eps.as_slice(), ty);
        if (select_routes) return apply_route_selection_locked(st, exclude, std::move(sides), origin);
        return sides;
    };
    auto target = [](std::vector<RouterSideId> sides) {
        RemoteSidePlan plan;
        plan.target = std::move(sides);
        return plan;
    };

    SEDS_TRY_ASSIGN(const wire_format::TargetSenderSet target_senders, item_target_senders(data));
    SEDS_TRY_ASSIGN(const bool resolve_beyond_local_hop, item_targets_router_as_intermediate_hop(data, eps.as_slice()));
    SEDS_TRY_ASSIGN(const std::optional<uint64_t> preferred_packet_id, reliable_control_target_packet_id(data));
    wire_format::TargetSenderSet routing_target_senders;
    if (preferred_packet_id) {
        // ACK target[0] identifies the acknowledging owner, not the
        // destination. Never route an ACK back toward that owner.
        routing_target_senders = target_senders.skip(1);
    } else if (resolve_beyond_local_hop) {
        routing_target_senders = wire_format::TargetSenderSet::Hashes({});
    } else {
        routing_target_senders = target_senders;
    }
    if (discovery::is_discovery_type(ty)) {
        auto st = state.lock();
        std::vector<RouterSideId> sides = eligible_side_ids_locked(*st, exclude, ty, false);
        return target(select_sides(*st, std::move(sides), RouteSelectionOrigin::Flood()));
    }
#if SEDSNET_FEATURE_TIMESYNC
    if (ty == DataType::TIME_SYNC_ANNOUNCE) {
        // A source announcement describes the source carried in the packet;
        // routing it *toward* that discovered source sends it back where it
        // came from and leaves downstream clocks blind. Propagate it once away
        // from the ingress side, like topology discovery. Dedupe and
        // split-horizon exclusion prevent echoes, while requests still use the
        // exact discovered source route.
        auto st = state.lock();
        std::vector<RouterSideId> sides = eligible_side_ids_locked(*st, exclude, ty, false);
        if (select_routes) sides = filter_timesync_sides_locked(*st, ty, clock->now_ms(), std::move(sides));
        return target(select_sides(*st, std::move(sides), RouteSelectionOrigin::Flood()));
    }
#endif
    auto st = state.lock();
    // Preserve the local-only traffic optimization unless discovery has
    // positively identified a remote owner of this network variable. A router
    // may own the same schema endpoint locally and still need to replicate the
    // value across an IPC/network boundary.
    const uint64_t now_ms = clock->now_ms();
    bool has_remote_variable_owner = false;
    if (st->is_managed_variable(ty.as_u32())) {
        for (const auto& [side, route] : st->discovery_routes.get()) {
            if (exclude != side && sat_sub_u64(now_ms, route.last_seen_ms) <= discovery::DISCOVERY_ROUTE_TTL_MS &&
                std::find(route.reachable_network_variables.begin(), route.reachable_network_variables.end(), ty) !=
                    route.reachable_network_variables.end()) {
                has_remote_variable_owner = true;
                break;
            }
        }
    }
    if (!(has_nonlocal_endpoint(eps.as_slice(), cfg) || force_remote_for_type(ty) || !target_senders.is_empty() ||
          has_remote_variable_owner)) {
        return target({});
    }

#if SEDSNET_FEATURE_TIMESYNC
    SEDS_TRY_ASSIGN(const std::optional<std::string> preferred_timesync_source,
                    preferred_timesync_route_source(data, ty));
#else
    const std::optional<std::string> preferred_timesync_source;
#endif

    if (preferred_packet_id) {
        const uint64_t packet_id = *preferred_packet_id;
        std::optional<RouterSideId> target_side;
        if (auto it = st->reliable_return_routes.find(packet_id); it != st->reliable_return_routes.end()) {
            target_side = it->second.side;
        }
        if (target_side && route_allowed_locked(*st, exclude, ty, *target_side)) {
            const RouterSideId side = *target_side;
#if SEDSNET_FEATURE_TIMESYNC
            if (select_routes && !timesync_allowed_for_side_locked(*st, side, ty, clock->now_ms())) {
                return target({});
            }
#endif
            return target({side});
        }
        // A receipt names its original publisher. Its internal endpoint
        // metadata does not restrict that return path.
        std::vector<RouterSideId> eligible = eligible_side_ids_locked(*st, exclude, ty, false);
        std::vector<RouterSideId> exact;
        for (RouterSideId side : eligible) {
            if (!routing_target_senders.is_empty() &&
                side_matches_target_senders_locked(*st, side, routing_target_senders, now_ms)) {
                exact.push_back(side);
            }
        }
        if (!exact.empty()) {
            return target(select_sides(*st, std::move(exact),
                                       RouteSelectionOrigin::Discovered(FrameHint::of(data, ty))));
        }
        // Known publisher routes which are excluded or denied remain
        // excluded. Sending same-segment CAN receipts onto the other link
        // creates an ACK flood. Reserve one-link recovery for unknown/legacy
        // publisher identities.
        bool publisher_known = false;
        if (!routing_target_senders.is_empty()) {
            for (const auto& [side, route] : st->discovery_routes.get()) {
                (void)route;
                if (side_matches_target_senders_locked(*st, side, routing_target_senders, now_ms)) {
                    publisher_known = true;
                    break;
                }
            }
        }
        if (!publisher_known && exclude.has_value() && eligible.size() == 1) return target(std::move(eligible));
        return target({});
    }
    const bool restrict_link_local = endpoints_are_link_local_only(eps.as_slice());
    const bool prefer_best_overlap =
        is_reliable_type(ty) && routing_target_senders.is_empty() && !preferred_packet_id.has_value();
    if (st->discovery_routes.get().empty()) {
        std::vector<RouterSideId> fallback = eligible_side_ids_locked(*st, exclude, ty, restrict_link_local);
#if SEDSNET_FEATURE_TIMESYNC
        if (select_routes) fallback = filter_timesync_sides_locked(*st, ty, clock->now_ms(), std::move(fallback));
#endif
        if (fallback.size() == 1) return target(std::move(fallback));
        return target({});
    }
    std::optional<std::string_view> preferred_source_view;
    if (preferred_timesync_source) preferred_source_view = std::string_view(*preferred_timesync_source);
    std::vector<DiscoveryCandidateMatch> matches =
        discovered_route_candidates_locked(*st, exclude, ty, eps.as_slice(), routing_target_senders,
                                           prefer_best_overlap, preferred_source_view);
#if SEDSNET_FEATURE_TIMESYNC
    if (select_routes) matches = filter_timesync_matches_locked(*st, ty, clock->now_ms(), std::move(matches));
#endif
    // Replicated managed variables retain independent owner segments. All
    // ordinary application types retain shortest-path suppression.
    bool has_distributed_variable_owners = false;
    for (const DiscoveryCandidateMatch& candidate : matches) {
        const DiscoverySideState* route = st->discovery_routes.find(candidate.side);
        if (route != nullptr &&
            std::find(route->reachable_network_variables.begin(), route->reachable_network_variables.end(), ty) !=
                route->reachable_network_variables.end()) {
            has_distributed_variable_owners = true;
            break;
        }
    }
    if (!has_distributed_variable_owners) {
        // A single eligible physical side has no role/path ambiguity. Keep
        // the allocation-bounded transit path instead of building per-role
        // candidate vectors for the same sole destination.
        if (routing_config::local_services(cfg.role) && eps.size() > 1 && matches.size() > 1 &&
            !is_reliable_type(ty) && !st->is_managed_variable(ty.as_u32()) && routing_target_senders.is_empty() &&
            !preferred_packet_id.has_value() && !preferred_timesync_source.has_value() &&
            !has_explicit_route_policy_locked(*st, exclude, ty) &&
            st->source_route_modes.find(exclude) == st->source_route_modes.end()) {
            pure = false;
            if (!select_routes) return target({matches[0].side});
            std::vector<RouterSideId> sides = select_endpoint_role_sides_locked(
                *st, exclude, eps.as_slice(), matches, clock->now_ms(), FrameHint::of(data, ty));
            return target(std::move(sides));
        }
        retain_shortest_discovery_candidates_locked(*st, matches, eps.as_slice(), routing_target_senders,
                                                    clock->now_ms());
    }

    if (!matches.empty()) {
        if (matches.size() > 1) pure = false;
        if (!select_routes) {
            // Only existence is queried. Shortest-path and side-policy
            // validation already ran; do not select a weighted path.
            return target({matches[0].side});
        }
        return target(select_discovered_candidate_sides_locked(
            *st, std::pair<const RouterItem&, DataType>(data, ty), exclude, routing_target_senders,
            prefer_best_overlap, std::move(matches)));
    }
    if (!routing_config::local_services(cfg.role) && exclude.has_value()) {
        std::vector<RouterSideId> fallback = eligible_side_ids_locked(*st, exclude, ty, restrict_link_local);
        bool known_elsewhere = false;
        if (!routing_target_senders.is_empty()) {
            for (const auto& [side, route] : st->discovery_routes.get()) {
                (void)route;
                if (side_matches_target_senders_locked(*st, side, routing_target_senders, clock->now_ms())) {
                    known_elsewhere = true;
                    break;
                }
            }
        }
        if (fallback.size() == 1 && !known_elsewhere) {
            return target(select_sides(*st, std::move(fallback), RouteSelectionOrigin::Flood()));
        }
        return target({});
    }
    if (prefer_best_overlap) return target({});
    if (has_explicit_route_policy_locked(*st, exclude, ty)) {
        std::vector<RouterSideId> sides = eligible_side_ids_locked(*st, exclude, ty, restrict_link_local);
#if SEDSNET_FEATURE_TIMESYNC
        if (select_routes) sides = filter_timesync_sides_locked(*st, ty, clock->now_ms(), std::move(sides));
#endif
        return target(select_sides(*st, std::move(sides), RouteSelectionOrigin::Flood()));
    }
    return target({});
}

}  // namespace sedsnet::router
