// Port of src/router/discovery_keepalive.rs: discovery liveness refresh, hop
// alias reconciliation and pressure keepalives.
#include "router.hpp"

#include <algorithm>

#include "memory_admission.hpp"
#include "small_sort.hpp"

namespace sedsnet::router {

namespace {

using discovery::DISCOVERY_ROUTE_TTL_MS;

template <class T>
void sort_dedup(std::vector<T>& values) {
    small_sort::sort(std::span<T>(values));
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

DiscoverySenderState* find_announcer(DiscoverySideState& route, std::string_view name) {
    auto it = route.announcers.find(name);
    return it == route.announcers.end() ? nullptr : it->second.get();
}

}  // namespace

Result<bool> Router::refresh_known_discovery_liveness(const Packet& pkt, RouterSideId side) const {
    if (pkt.data_type() == DataType::DISCOVERY_ADDRESS) {
        return refresh_known_address_payload(pkt.payload(), side, packet::sender_address_u32(pkt.sender()));
    }
    if (pkt.data_type() == DataType::DISCOVERY_TOPOLOGY) {
        // No decoded graph or retained-side clone is needed for a retry whose
        // payload already describes precisely the retained state. Keep changed
        // topology behind the full admission guard.
        SEDS_TRY(memory_admission::check(512, 128));
        const uint64_t now = clock->now_ms();
        auto st = state.lock();
        const std::string canonical = canonical_sender_locked(*st, pkt.sender());
        // `discovery_routes.get_mut(&side)` (DerefMut: advances the
        // generation even when the side has no route).
        auto& routes = st->discovery_routes.get_mut();
        auto route_it = routes.find(side);
        if (route_it == routes.end()) return false;
        DiscoverySideState& route = route_it->second;
        DiscoverySenderState* peer = find_announcer(route, canonical);
        if (peer == nullptr) return false;
        const std::optional<bool> full =
            discovery::topology_payload_matches_retained(pkt.payload(), *peer->topology_boards);
        if (!full) return false;
        peer->has_full_topology = peer->has_full_topology || *full;
        peer->observe_hop_local(now);
        peer->last_seen_ms = now;
        route.last_seen_ms = std::max(route.last_seen_ms, now);
        return true;
    }
    if (pkt.data_type() != DataType::DISCOVERY_ANNOUNCE || !pkt.payload().empty()) return false;
    SEDS_TRY(memory_admission::check(512, 128));
    const uint64_t now = clock->now_ms();
    auto st = state.lock();
    const std::string canonical = canonical_sender_locked(*st, pkt.sender());
    auto& routes = st->discovery_routes.get_mut();
    auto route_it = routes.find(side);
    if (route_it == routes.end()) return false;
    DiscoverySideState& route = route_it->second;
    DiscoverySenderState* peer = find_announcer(route, canonical);
    if (peer == nullptr) return false;
    peer->observe_hop_local(now);
    peer->last_seen_ms = now;
    route.last_seen_ms = std::max(route.last_seen_ms, now);
    return true;
}

Result<bool> Router::refresh_known_address_payload(std::span<const uint8_t> payload, RouterSideId side,
                                                   uint32_t observed_source) const {
    SEDS_TRY_ASSIGN(const discovery::AddressView ad, discovery::decode_address_view(payload));
    const uint64_t now = clock->now_ms();
    {
        auto st = state.lock();
        const auto& sides = st->sides.get();
        const bool link_local = side < sides.size() && sides[side] && sides[side]->opts.link_local_enabled;
        {
            auto it = st->address_book.find(ad.hostname);
            if (it == st->address_book.end()) return false;
            const AddressBookEntry& entry = *it->second;
            if (entry.address != ad.address || entry.requested_address != ad.requested_address ||
                !(entry.mode == address_mode_from_code(ad.mode, ad.requested_address)) ||
                entry.owner_hash != ad.owner_hash) {
                return false;
            }
            if (entry.birth_ms != ad.birth_ms) {
                bool contested = false;
                for (const auto& [hostname, other] : st->address_book) {
                    if (hostname == ad.hostname) continue;
                    for (uint32_t candidate : {ad.address, ad.requested_address}) {
                        if (candidate != 0 &&
                            (other->address == candidate || other->requested_address == candidate)) {
                            contested = true;
                        }
                    }
                    if (contested) break;
                }
                // Birth time participates in collision arbitration. Reuse an
                // incarnation only when the unchanged owner has no contender;
                // contested addresses retain the transactional admission path.
                if (contested) return false;
            }
        }
        SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*st, side));
        const RouterTxHandlerFn binding = side_entry->tx_handler;
        const std::string_view sender = ad.hostname;
        auto& routes = st->discovery_routes.get_mut();
        auto route_it = routes.find(side);
        if (route_it == routes.end()) return false;
        DiscoverySideState& route = route_it->second;
        DiscoverySenderState* peer = find_announcer(route, sender);
        if (peer == nullptr) return false;
        // Compare the borrowed iterators in place (`Iterator::eq`): nothing
        // is copied on this liveness path.
        bool endpoints_equal = true;
        auto advertised = peer->advertised_reachable.begin();
        for (DataEndpoint ep : ad.endpoints()) {
            if (!link_local && ep.is_link_local_only()) continue;
            if (advertised == peer->advertised_reachable.end() || *advertised != ep) {
                endpoints_equal = false;
                break;
            }
            ++advertised;
        }
        endpoints_equal = endpoints_equal && advertised == peer->advertised_reachable.end();
        const auto sources = ad.sources();
        const bool sources_equal =
            std::equal(sources.begin(), sources.end(), peer->advertised_reachable_timesync_sources.begin(),
                       peer->advertised_reachable_timesync_sources.end(),
                       [](std::string_view a, const std::string& b) { return a == b; });
        const auto variables = ad.variables();
        const bool variables_equal = std::equal(variables.begin(), variables.end(),
                                                peer->reachable_network_variables.begin(),
                                                peer->reachable_network_variables.end());
        if (peer->advertised_address != ad.address || !endpoints_equal || !sources_equal || !variables_equal ||
            peer->link_capabilities != ad.link_capabilities) {
            return false;
        }
        // A liveness update cannot add ownership, change identity, or enlarge
        // discovery state. Leave new/changed summaries behind the full guard.
        peer->last_seen_ms = now;
        route.last_seen_ms = std::max(route.last_seen_ms, now);
        if (auto it = st->address_book.find(ad.hostname); it != st->address_book.end()) {
            // A known, uncontested owner can restart without cloning its
            // unchanged route/schema snapshot. Record the new incarnation.
            it->second->birth_ms = ad.birth_ms;
            it->second->last_seen_ms = now;
        }
        reconcile_unresolved_hop_alias_locked(*st, side, std::make_tuple(ad.hostname, ad.address, ad.owner_hash),
                                              observed_source, now, binding);
    }
    note_payload_codec_address(side, payload, true);
    return true;
}

void Router::reconcile_unresolved_hop_alias_locked(RouterInner& st, RouterSideId side,
                                                   std::tuple<std::string_view, uint32_t, uint64_t> identity,
                                                   uint32_t observed_source, uint64_t now,
                                                   const RouterTxHandlerFn& binding) {
    const auto [hostname, address, owner] = identity;
    {
        auto entry = side_ref(st, side);
        if (!(entry.is_ok() && same_control_side_owner((*entry)->tx_handler, binding))) return;
    }
    // Existing address protocol recognizes both assigned identities and
    // stable compact hashes, with assigned-address/collision precedence.
    if (hostname_for_address_borrowed_locked(st, observed_source) != std::optional<std::string_view>(hostname)) {
        return;
    }
    {
        auto it = st.address_book.find(hostname);
        if (it == st.address_book.end()) return;
        const AddressBookEntry& entry = *it->second;
        if (!(entry.hostname.view() == hostname && entry.address == address && entry.owner_hash == owner)) return;
    }
    for (const auto& [name, entry] : st.address_book) {
        (void)name;
        if (entry->address == address && (entry->hostname.view() != hostname || entry->owner_hash != owner)) return;
    }
    if (st.local_address.address == address &&
        (st.local_address.hostname.view() != hostname || st.local_address.owner_hash != owner)) {
        return;
    }
    // Decimal lookup key only; this is not a new wire encoding. At most 6
    // prefix + 10 u32 digits, no allocator or registry/clock call.
    std::array<char, 16> key{};
    const char prefix[] = "@addr:";
    std::copy(prefix, prefix + 6, key.begin());
    size_t first = 16;
    uint32_t value = address;
    while (true) {
        first -= 1;
        key[first] = static_cast<char>('0' + (value % 10));
        value /= 10;
        if (value == 0) break;
    }
    const size_t digits = 16 - first;
    std::copy(key.begin() + static_cast<std::ptrdiff_t>(first), key.end(), key.begin() + 6);
    const std::string_view alias(key.data(), 6 + digits);
    if (alias == hostname) return;
    auto& routes = st.discovery_routes.get_mut();
    auto route_it = routes.find(side);
    if (route_it == routes.end()) return;
    DiscoverySideState& route = route_it->second;
    DiscoverySenderState* alias_peer = find_announcer(route, alias);
    if (alias_peer == nullptr) return;
    const bool valid = alias_peer->has_hop_local_evidence;
    const uint64_t observed_at = alias_peer->last_hop_local_ms;
    if (!valid) return;
    DiscoverySenderState* canonical = find_announcer(route, hostname);
    if (canonical == nullptr) return;
    const uint64_t alias_age = now - observed_at;
    const uint64_t canonical_age = now - canonical->last_hop_local_ms;
    // A real concurrent advertisement may be newer than the Address's
    // captured now; never replace that independent newer observation.
    const bool canonical_after_capture =
        canonical->last_hop_local_ms != now && canonical->last_hop_local_ms - now <= DISCOVERY_ROUTE_TTL_MS;
    if (!canonical->has_hop_local_evidence || (!canonical_after_capture && alias_age < canonical_age)) {
        canonical->has_hop_local_evidence = true;
        canonical->last_hop_local_ms = observed_at;
    }
    // Keep every logical alias route/topology/schema field. Only physical
    // evidence moves to the exact identity which has now been validated.
    alias_peer->has_hop_local_evidence = false;
}

Result<void> Router::queue_pressure_keepalives(std::optional<RouterSideId> requested_side) const {
    const uint64_t now = clock->now_ms();
    const SharedStr sender = sender_arc();
    SEDS_TRY(memory_admission::check(256 + sat_mul(sender.view().size(), 4), std::max<size_t>(sender.view().size(), 256)));
    const size_t side_count = state.lock()->sides.get().size();
    for (RouterSideId side = 0; side < side_count; ++side) {
        bool due;
        {
            auto st = state.lock();
            due = (!requested_side || *requested_side == side) && st->sides.get()[side].has_value() &&
                  route_allowed_locked(*st, std::nullopt, DataType::DISCOVERY_ANNOUNCE, side);
            if (due) {
                auto it = st->discovery_side_throttle.find(side);
                due = it == st->discovery_side_throttle.end() || now >= it->second.next_ping_ms;
            }
        }
        if (!due) continue;
        // Propagate newly learned reachability even when the full topology
        // cannot fit. Build only a split-horizon summary, never a graph.
        struct Summary {
            std::vector<DataEndpoint> endpoints;
            std::vector<DataType> variables;
            std::vector<std::string> sources;
            discovery::LinkCapabilities capabilities;
        };
        std::optional<Summary> summary;
        {
            auto st = state.lock();
            size_t extra = 0;
            for (const auto& [id, route] : st->discovery_routes.get()) {
                if (id == side) continue;
                size_t sources_cost = 0;
                for (const std::string& source : route.reachable_timesync_sources) {
                    sources_cost += sat_mul(sat_add(source.size(), 32), 4);
                }
                extra = sat_add(sat_add(sat_add(extra, sat_mul(route.reachable.size(), 32)),
                                        sat_mul(route.reachable_network_variables.size(), 32)),
                                sources_cost);
            }
            if (memory_admission::check(sat_add(4096, extra), 2048).is_ok()) {
                // "checked above"
                const RouterSideOptions opts = st->sides.get()[side]->opts;
                std::vector<DataEndpoint> endpoints = local_discovery_endpoints(*st);
                std::vector<DataType> variables = advertised_network_variables_for_link_locked(*st, now, side);
                std::vector<std::string> sources = local_discovery_timesync_sources(now);
                for (const auto& [route_side, route] : st->discovery_routes.get()) {
                    if (route_side == side) continue;
                    for (const auto& [name, peer] : route.announcers) {
                        (void)name;
                        if (sat_sub_u64(now, peer->last_seen_ms) <= DISCOVERY_ROUTE_TTL_MS) {
                            endpoints.insert(endpoints.end(), peer->reachable.begin(), peer->reachable.end());
                            sources.insert(sources.end(), peer->reachable_timesync_sources.begin(),
                                           peer->reachable_timesync_sources.end());
                        }
                    }
                }
                endpoints.erase(std::remove_if(endpoints.begin(), endpoints.end(),
                                               [&](DataEndpoint ep) {
                                                   return discovery::is_discovery_endpoint(ep) ||
                                                          (!opts.link_local_enabled && ep.is_link_local_only());
                                               }),
                                endpoints.end());
                sort_dedup(endpoints);
                sort_dedup(variables);
                sort_dedup(sources);
                summary = Summary{std::move(endpoints), std::move(variables), std::move(sources),
                                  side_link_capabilities(opts)};
            }
        }
        std::optional<Packet> pkt;
        if (summary) {
            const discovery::AddressAdvertisement address =
                local_address_advertisement(std::move(summary->endpoints), std::move(summary->variables),
                                            std::move(summary->sources), summary->capabilities,
                                            discovery::ADDRESS_STATE_REQUEST);
            SEDS_TRY_ASSIGN(pkt, discovery::build_discovery_address(sender.view(), now, address));
        } else {
            SEDS_TRY_ASSIGN(pkt, discovery::build_discovery_announce(sender.view(), now, {}));
        }
        SEDS_TRY(emit_internal_tx(RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(std::move(*pkt))},
                                  true, true));
        state.lock()->discovery_side_throttle[side].next_ping_ms =
            sat_add_u64(now, discovery::DISCOVERY_SLOW_INTERVAL_MS);
    }
    return Ok();
}

Result<void> Router::emit_discovery_snapshot(bool called_from_queue, bool include_schema, bool include_topology,
                                             bool skip_in_flight_sides) const {
    return emit_discovery_snapshot_on_side(called_from_queue, include_schema, include_topology, skip_in_flight_sides,
                                           std::nullopt);
}

Result<void> Router::emit_discovery_snapshot_on_side(bool called_from_queue, bool include_schema,
                                                     bool include_topology, bool skip_in_flight_sides,
                                                     std::optional<RouterSideId> requested_side) const {
    return emit_discovery_snapshot_on_side_claimed(called_from_queue, include_schema, include_topology,
                                                   skip_in_flight_sides, requested_side, std::nullopt);
}

}  // namespace sedsnet::router
