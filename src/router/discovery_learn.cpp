// Port of src/router/discovery_learn.rs: learning topology from received
// discovery packets.
#include "router.hpp"

#include <algorithm>
#include <charconv>

#include "../config.hpp"
#include "memory_admission.hpp"
#include "message_meta.hpp"

namespace sedsnet::router {

namespace {

using Boards = std::vector<discovery::TopologyBoardNode>;

// Rust `str::parse::<u32>`: optional '+', decimal digits, no overflow.
std::optional<uint32_t> parse_u32(std::string_view digits) {
    if (!digits.empty() && digits[0] == '+') digits.remove_prefix(1);
    if (digits.empty()) return std::nullopt;
    uint32_t value = 0;
    auto res = std::from_chars(digits.data(), digits.data() + digits.size(), value, 10);
    if (res.ec != std::errc() || res.ptr != digits.data() + digits.size()) return std::nullopt;
    return value;
}

// `sender.strip_prefix("@addr:").and_then(|value| value.parse::<u32>().ok())`.
std::optional<uint32_t> compact_sender_address(std::string_view sender) {
    constexpr std::string_view prefix = "@addr:";
    if (sender.substr(0, prefix.size()) != prefix) return std::nullopt;
    return parse_u32(sender.substr(prefix.size()));
}

// `usize::checked_next_power_of_two().unwrap_or(usize::MAX)`.
size_t next_power_of_two_or_max(size_t value) {
    size_t power = 1;
    while (power < value) {
        if (power > SIZE_MAX / 2) return SIZE_MAX;
        power <<= 1;
    }
    return power;
}

// `route.announcers.remove(name)`: the boxed record, if any.
std::unique_ptr<DiscoverySenderState> take_announcer(DiscoverySideState& route, std::string_view name) {
    auto it = route.announcers.find(name);
    if (it == route.announcers.end()) return nullptr;
    std::unique_ptr<DiscoverySenderState> record = std::move(it->second);
    route.announcers.erase(it);
    return record;
}

// `st.discovery_routes.get(&side).map(DiscoverySideState::try_clone)
//     .transpose()?.unwrap_or_default()`.
Result<DiscoverySideState> clone_route_or_default(const RouterInner& st, RouterSideId side) {
    if (const DiscoverySideState* route = st.discovery_routes.find(side)) return route->try_clone();
    return DiscoverySideState{};
}

void retain_routable(std::vector<DataEndpoint>& endpoints) {
    endpoints.erase(std::remove_if(endpoints.begin(), endpoints.end(),
                                   [](DataEndpoint ep) { return ep.is_link_local_only(); }),
                    endpoints.end());
}

}  // namespace

// `handled` reports a locally emitted authoritative value, not whether a
// fully decoded GET was admitted as a bounded network subscription.
Result<bool> Router::learn_discovery_packet_with_get_admission(const Packet& pkt, std::optional<RouterSideId> src,
                                                               bool called_from_queue, bool& get_admitted) const {
    get_admitted = false;
    if (!discovery::is_discovery_type(pkt.data_type())) return false;
    if (!src) return true;
    const RouterSideId side = *src;
    note_payload_codec_packet(side, pkt, false);
    SEDS_TRY_ASSIGN(const bool refreshed, refresh_known_discovery_liveness(pkt, side));
    if (refreshed) return true;
#if !SEDSNET_FEATURE_STD
    if (pkt.data_type() == DataType::DISCOVERY_SCHEMA) {
        SEDS_TRY(merge_schema_changes(pkt.payload()));
        note_schema_received(side, pkt.sender());
        return true;
    }
#endif
    if (pkt.data_type() == DataType::DISCOVERY_SCHEMA_REQUEST) {
        if (const auto targets = discovery::schema_request_targets(pkt.payload())) {
            const uint32_t assigned = state.lock()->local_address.address;
            const uint32_t legacy = packet::sender_address_u32(sender_arc().view());
            bool addressed = false;
            for (size_t index = 0; index < targets->size() / 4; ++index) {
                const uint8_t* bytes = targets->data() + index * 4;
                const uint32_t address = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
                                         (static_cast<uint32_t>(bytes[2]) << 16) |
                                         (static_cast<uint32_t>(bytes[3]) << 24);
                if (address == assigned || address == legacy) {
                    addressed = true;
                    break;
                }
            }
            // Exclusion only affects THIS request; an accepted
            // pending/inflight generation and its retained owner are
            // deliberately untouched.
            if (!addressed) return true;
        }
        state.lock()->discovery_side_throttle[side].set_schema_response_pending(true);
        SEDS_TRY(poll_schema_response_on_side(side));
        return true;
    }
    const bool request = pkt.data_type() == DataType::DISCOVERY_TOPOLOGY_REQUEST ||
                         pkt.data_type() == DataType::DISCOVERY_SCHEMA_REQUEST;
    // A compact address summary does not clone the complete topology or
    // schema. Account for its ingress-side aggregates instead; charging every
    // new peer for a full snapshot can prevent restart recovery.
    if (request) {
        SEDS_TRY(memory_admission::check(1024, 256));
        // A requesting peer may have restarted with an empty RX dictionary.
        // Its identity and routes need not change. Refresh only this link so
        // the next data/state report is immediately self-describing; retain
        // RX dictionaries and all learned topology.
        auto st = state.lock();
        if (auto it = st->side_transport.find(side); it != st->side_transport.end()) {
            it->second->refresh_transmit_header_templates();
        }
    }
    if (request) {
        const uint64_t now_ms = clock->now_ms();
        {
            auto st = state.lock();
            if (prune_discovery_routes_locked(*st, now_ms)) {
                SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(*st));
                note_discovery_topology_change_locked(*st, now_ms);
            }
            DiscoverySideThrottleState& throttle = st->discovery_side_throttle[side];
            throttle.set_has_sent_full(false);
            // A full reply cannot use the old incremental baseline. Drop that
            // derived copy before admitting its replacement scratch; keep all
            // learned routes, schemas and other links intact.
            throttle.last_topology = Boards();
        }
        // Do not depend on the elected master answering a forwarded request.
        // A recovering neighbor must get our retained downstream baseline even
        // before its identity is known. Reply only on its ingress link; do not
        // reset other links or broadcast application traffic.
        SEDS_TRY(emit_discovery_snapshot_on_side(called_from_queue,
                                                 pkt.data_type() == DataType::DISCOVERY_SCHEMA_REQUEST, true, false,
                                                 side));
        return true;
    }
    std::optional<std::pair<size_t, size_t>> small_topology_scratch;
    if (pkt.data_type() == DataType::DISCOVERY_TOPOLOGY && pkt.payload().size() <= 128) {
        auto st = state.lock();
        std::string_view sender = pkt.sender();
        if (const auto address = compact_sender_address(pkt.sender())) {
            if (const auto hostname = hostname_for_address_borrowed_locked(*st, *address)) sender = *hostname;
        }
        if (const DiscoverySideState* route = st->discovery_routes.find(side)) {
            auto peer_it = route->announcers.find(sender);
            if (peer_it != route->announcers.end()) {
                const DiscoverySenderState& peer = *peer_it->second;
                discovery::CloneScratch shallow;
                shallow.buffer(sat_mul(route->reachable.size(), 4));
                shallow.buffer(sat_mul(route->reachable_network_variables.size(), 4));
                shallow.buffer(
                    sat_mul(route->requested_network_variables.size(), rust_size::MANAGED_VARIABLE_SUBSCRIPTION));
                shallow.strings(route->reachable_timesync_sources);
                for (const auto& [name, value] : route->announcers) {
                    shallow.buffer(name.size());
                    shallow.buffer(sat_mul(value->reachable.size(), 4));
                    shallow.buffer(sat_mul(value->advertised_reachable.size(), 4));
                    shallow.strings(value->reachable_timesync_sources);
                    shallow.strings(value->advertised_reachable_timesync_sources);
                    shallow.buffer(sat_mul(value->reachable_network_variables.size(), 4));
                }
                const size_t entry =
                    rust_size::STRING + rust_size::allocation_bytes(rust_size::DISCOVERY_SENDER_STATE);
                shallow.bytes = sat_add(shallow.bytes, sat_mul(route->announcers.size(), entry));
                shallow.largest = std::max(shallow.largest, sat_add(sat_mul(entry, 11), 128));
                discovery::CloneScratch deep;
                if (discovery::topology_payload_is_incremental(pkt.payload())) {
                    deep.graph(*peer.topology_boards, pkt.payload().size() / 16);
                }
                small_topology_scratch = std::make_pair(
                    sat_add(sat_add(sat_add(2048, sat_mul(shallow.bytes, 3)), deep.bytes),
                            sat_mul(pkt.payload().size(), 4)),
                    std::max({shallow.largest, deep.largest, size_t{2048}}));
            }
        }
    }
    size_t retained_summary = 0;
    if (!small_topology_scratch &&
        (pkt.data_type() == DataType::DISCOVERY_ADDRESS || pkt.data_type() == DataType::DISCOVERY_TOPOLOGY ||
         pkt.data_type() == DataType::DISCOVERY_ANNOUNCE ||
         pkt.data_type() == DataType::DISCOVERY_TIMESYNC_SOURCES ||
         pkt.data_type() == DataType::MANAGED_VARIABLE_REQUEST)) {
        auto st = state.lock();
        if (const DiscoverySideState* route = st->discovery_routes.find(side)) {
            retained_summary = RouterInner::discovery_route_byte_cost(side, *route);
        }
    }
    size_t decode_bytes = 0;
    size_t largest_block = 0;
    if (small_topology_scratch) {
        std::tie(decode_bytes, largest_block) = *small_topology_scratch;
    } else if (pkt.data_type() == DataType::MANAGED_VARIABLE_REQUEST) {
        SEDS_TRY_ASSIGN(const DataType ty, discovery::decode_managed_variable_request(pkt));
        bool existing = false;
        {
            auto st = state.lock();
            if (const DiscoverySideState* route = st->discovery_routes.find(side)) {
                for (const ManagedVariableSubscription& request : route->requested_network_variables) {
                    if (request.ty == ty) {
                        existing = true;
                        break;
                    }
                }
            }
        }
        if (existing) {
            decode_bytes = 1024;
            largest_block = 256;
        } else {
            // New subscriptions clone only this ingress summary; refreshing an
            // existing lease constructs no graph or schema definitions.
            decode_bytes = sat_add(2048, sat_mul(retained_summary, 2));
            largest_block = std::max<size_t>(next_power_of_two_or_max(retained_summary), 1024);
        }
    } else {
        const size_t scratch = pkt.data_type() == DataType::DISCOVERY_ADDRESS ? sat_add(4096, retained_summary)
                                                                               : sat_add(8192, retained_summary);
        decode_bytes = sat_add(sat_mul(pkt.payload().size(), 4), scratch);
        largest_block = std::max<size_t>(sat_mul(pkt.payload().size(), 2), 2048);
    }
    while (true) {
        Result<void> checked = memory_admission::check(decode_bytes, largest_block);
        if (checked.is_ok()) break;
        const TelemetryError err = checked.error();
        if (!err.is(TelemetryError::Kind::Io, "memory pressure")) return Err(err);
        auto st = state.lock();
        if (st->reclaim_codec_metadata()) continue;
        const auto victim = st->lower_priority_shared_queue(255);
        if (!victim) return Err(err);
        if (!st->pop_shared_queue_item(*victim)) return Err(err);
    }
    if (pkt.data_type() == DataType::DISCOVERY_ADDRESS) {
        SEDS_TRY_ASSIGN(discovery::AddressAdvertisement ad, discovery::decode_discovery_address(pkt));
        const discovery::AddressAdvertisement identity = ad;
        bool changed = false;
        /* Packed no_std frames represent their source as @addr:N until
         * discovery resolves the address. DiscoveryAddress carries the
         * authoritative hostname in its payload, so key reachability by that
         * name immediately instead of permanently treating the placeholder as
         * a distinct router. */
        const std::string sender_id = ad.hostname.empty() ? std::string(pkt.sender()) : ad.hostname;
        const uint32_t observed_source = packet::sender_address_u32(pkt.sender());
        const uint64_t now_ms = clock->now_ms();
        std::vector<Packet> replay;
        std::optional<PreparedAddressRecords> prepared_address;
        RouterTxHandlerFn binding;
        {
            auto st = state.lock();
            SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*st, side));
            binding = side_entry->tx_handler;
            const auto& sides = st->sides.get();
            const bool side_link_local_enabled =
                side < sides.size() && sides[side] ? sides[side]->opts.link_local_enabled : false;
            if (!side_link_local_enabled) retain_routable(ad.reachable_endpoints);
            SEDS_TRY_ASSIGN(DiscoverySideState route, clone_route_or_default(*st, side));
            const std::vector<DataType> previously_reachable_network_variables = route.reachable_network_variables;
            if (pkt.sender() != sender_id) (void)take_announcer(route, pkt.sender());
            std::unique_ptr<DiscoverySenderState> sender_state = take_announcer(route, sender_id);
            if (!sender_state) {
                SEDS_TRY_ASSIGN(sender_state, peer_record::try_box(DiscoverySenderState{}));
            }
            // DiscoveryAddress is a compact route summary. A multi-sided
            // router advertises endpoints reachable *through* it, so these
            // entries must not be attached to the announcer's topology node:
            // that would falsely claim ownership and freeze reliable packets
            // to the bridge before detailed topology arrives.
            if (sender_state->advertised_address != ad.address) {
                sender_state->advertised_address = ad.address;
                changed = true;
            }
            if (sender_state->advertised_reachable != ad.reachable_endpoints) {
                sender_state->advertised_reachable = std::move(ad.reachable_endpoints);
                changed = true;
            }
            if (sender_state->advertised_reachable_timesync_sources != ad.reachable_timesync_sources) {
                sender_state->advertised_reachable_timesync_sources = std::move(ad.reachable_timesync_sources);
                changed = true;
            }
            if (sender_state->reachable_network_variables != ad.reachable_network_variables) {
                sender_state->reachable_network_variables = std::move(ad.reachable_network_variables);
                changed = true;
            }
            if (sender_state->link_capabilities != ad.link_capabilities) {
                fec_note_peer_capabilities(*st, side, ad.link_capabilities.flags);
                sender_state->link_capabilities = ad.link_capabilities;
                changed = true;
            }
            refresh_sender_topology_state(*sender_state);
            sender_state->last_seen_ms = now_ms;
            route.announcers.insert_or_assign(sender_id, std::move(sender_state));
            recompute_discovery_side_state(route);
            std::vector<DataType> newly_reachable_network_variables;
            for (DataType ty : route.reachable_network_variables) {
                if (std::find(previously_reachable_network_variables.begin(),
                              previously_reachable_network_variables.end(),
                              ty) == previously_reachable_network_variables.end()) {
                    newly_reachable_network_variables.push_back(ty);
                }
            }
            SEDS_TRY_ASSIGN(prepared_address, prepare_address_record(*st, identity, now_ms));
            SEDS_TRY(st->commit_discovery_route(side, std::move(route)));
            SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(*st));
            if (changed) note_discovery_topology_change_locked(*st, clock->now_ms());
            // A writer may have changed a managed variable while no remote
            // owner route was present. Local-only suppression correctly kept
            // that update off unrelated links, but the new owner still needs
            // the latest value. Replay only newly reachable variable types to
            // this advertising side; do not fan out or restart discovery.
            for (DataType ty : newly_reachable_network_variables) {
                if (!managed_variable_permissions_locked(*st, ty).write) continue;
                if (!st->local_services) continue;
                const auto& latest = st->local_services->managed_variable_latest;
                auto it = latest.find(ty.as_u32());
                if (it == latest.end()) continue;
                if (const Packet* own = it->second->own_packet()) replay.push_back(*own);
            }
        }
        SEDS_TRY(ingest_prepared_address(identity, std::move(*prepared_address)));
        {
            auto st = state.lock();
            reconcile_unresolved_hop_alias_locked(*st, side, std::make_tuple(std::string_view(ad.hostname), ad.address,
                                                                            ad.owner_hash),
                                                  observed_source, now_ms, binding);
        }
        note_payload_codec_packet(side, pkt, true);
        for (Packet& value : replay) {
            SEDS_TRY(emit_internal_tx_with_priority(
                RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(std::move(value))}, true,
                transport_priority(DataType::MANAGED_VARIABLE_VALUE), called_from_queue));
        }
        return true;
    }
    std::optional<discovery::DiscoveryTopologyUpdate> decoded_topology;
    if (pkt.data_type() == DataType::DISCOVERY_TOPOLOGY) {
        SEDS_TRY_ASSIGN(decoded_topology, discovery::decode_discovery_topology_update(pkt));
    }
    std::string packet_sender;
    {
        auto st = state.lock();
        std::string canonical = canonical_sender_locked(*st, pkt.sender());
        if (canonical != pkt.sender()) {
            packet_sender = std::move(canonical);
        } else if (const auto address = compact_sender_address(pkt.sender())) {
            // A compact topology frame may arrive before its reliable
            // DiscoveryAddress frame. Topology still carries stable board
            // names, so use the entry whose wire hash matches the compact
            // source address. This keeps autonomous routers keyed by name
            // even when the header omits that hostname.
            const discovery::TopologyBoardNode* found = nullptr;
            if (decoded_topology) {
                for (const discovery::TopologyBoardNode& board : decoded_topology->boards) {
                    if (packet::sender_address_u32(board.sender_id) == *address) {
                        found = &board;
                        break;
                    }
                }
            }
            packet_sender = found != nullptr ? found->sender_id : std::move(canonical);
        } else {
            packet_sender = std::move(canonical);
        }
    }
    {
        const SharedStr local_sender = sender_arc();
        if (packet_sender == local_sender.view()) return true;
    }

    if (pkt.data_type() == DataType::MANAGED_VARIABLE_REQUEST) {
        SEDS_TRY_ASSIGN(const DataType ty, discovery::decode_managed_variable_request(pkt));
        // A refresh request is direct evidence that this ingress segment
        // contains a subscriber for the variable. Track one bounded entry per
        // type and side rather than manufacturing a full discovery announcer
        // for every requester. This keeps later writes selective without
        // growing the topology graph or fragmenting embedded pools.
        {
            const uint64_t now_ms = clock->now_ms();
            auto st = state.lock();
            // Read-only replicas still forward GET toward a writer. The grant
            // names only the existing cached observation and its actual
            // upstream; it cannot manufacture a cached response.
            std::optional<std::tuple<uint64_t, RouterSideId, uint32_t>> grant;
            if (st->local_services && !managed_variable_permissions_locked(*st, ty).write) {
                const auto& latest = st->local_services->managed_variable_latest;
                auto it = latest.find(ty.as_u32());
                if (it != latest.end() && it->second->upstream) {
                    const ManagedVariableCacheEntry& entry = *it->second;
                    const uint64_t value_id = entry.packet.packet_id();
                    const RouterSideId upstream = *entry.upstream - 1;
                    auto link = side_ref(*st, upstream);
                    if (upstream != side && link.is_ok() && (*link)->opts.ingress_enabled) {
                        grant = std::make_tuple(value_id, upstream, entry.sender_address);
                    }
                }
            }
            ManagedVariableSubscription request;
            request.last_seen_ms = now_ms;
            request.next_refresh_ms = 0;
            request.request_id = pkt.packet_id();
            request.value_id = 0;
            request.upstream = side;
            request.ty = ty;
            request.requester = packet::sender_address_u32(pkt.sender());
            request.writer = 0;
            request.refresh_pending = false;
            if (grant) {
                std::tie(request.value_id, request.upstream, request.writer) = *grant;
                request.refresh_pending = true;
            }
            // `st.discovery_routes.get_mut(&side)` (DerefMut: advances the
            // generation even when the side has no route).
            bool existing = false;
            {
                auto& routes = st->discovery_routes.get_mut();
                auto route_it = routes.find(side);
                if (route_it != routes.end()) {
                    DiscoverySideState& route = route_it->second;
                    for (ManagedVariableSubscription& previous : route.requested_network_variables) {
                        if (previous.ty != ty) continue;
                        const bool repeated =
                            previous.request_id == request.request_id && previous.requester == request.requester;
                        const bool backstep = now_ms < previous.last_seen_ms;
                        const bool cooling = previous.next_refresh_ms == UINT64_MAX || now_ms < previous.next_refresh_ms;
                        if (backstep) {
                            previous.refresh_pending = false;
                        } else if (!repeated && !cooling && !previous.refresh_pending) {
                            request.next_refresh_ms = previous.next_refresh_ms;
                            previous = request;
                        } else {
                            // Same GET stays consumed even after recent-ID
                            // churn. New GETs cannot flood hop work during
                            // the independent cooldown; their lease renewals
                            // never slide it.
                            previous.last_seen_ms = now_ms;
                        }
                        route.last_seen_ms = std::max(route.last_seen_ms, now_ms);
                        existing = true;
                        break;
                    }
                }
            }
            const bool newly_reachable = !existing;
            if (newly_reachable) {
                // Refuse before allocating the expanded row. Existing-row
                // renewals above neither clone nor grow this vector.
                SEDS_TRY(st->make_shared_queue_room(rust_size::MANAGED_VARIABLE_SUBSCRIPTION, 255, nullptr));
                SEDS_TRY_ASSIGN(DiscoverySideState route, clone_route_or_default(*st, side));
                SEDS_TRY(reserve_managed_subscriptions(route.requested_network_variables, 1));
                route.requested_network_variables.push_back(request);
                recompute_discovery_side_state(route);
                SEDS_TRY(st->commit_discovery_route(side, std::move(route)));
            }
            if (newly_reachable) {
                SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(*st));
                note_discovery_topology_change_locked(*st, now_ms);
            }
        }
        // Set only AFTER the actual bounded subscriber admission/renewal,
        // including all memory and route commit checks above, succeeded.
        get_admitted = true;
        if (!can_write_managed_variable(ty)) {
            // Read-only caches are replicas, not authoritative owners. Leave
            // the request unhandled so normal discovery routing can carry it
            // toward a writer on another segment even when this subscriber
            // restored an older persisted value at boot.
            return false;
        }
        // Its own value only: a writer that cached another sender's report of
        // this type later (a board's state report) does not answer with it.
        // Without one, the request keeps moving.
        if (std::optional<Packet> value = own_network_variable(ty)) {
            SEDS_TRY(emit_internal_tx(RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(std::move(*value))},
                                      true, called_from_queue));
            return true;
        }
        // A writer may not have produced its first value yet. Keep the
        // request moving in case another authoritative writer has one.
        return false;
    }
#if SEDSNET_FEATURE_STD
    if (pkt.data_type() == DataType::DISCOVERY_SCHEMA) {
        SEDS_TRY_ASSIGN(config::OwnedRuntimeSchemaSnapshot snapshot,
                        decode_required_schema<config::OwnedRuntimeSchemaSnapshot>(
                            [&]() { return discovery::decode_discovery_schema(pkt); }));
        // The decoded snapshot contains the sender's complete schema, but
        // embedded targets retain only definitions that are not already
        // compiled into their local schema. Charging the complete wire
        // snapshot here made heterogeneous boards reject small schema deltas
        // whenever the sender's full snapshot exceeded the shared queue
        // budget. The merge performs an atomic projected-retained-bytes
        // check; afterwards, reclaim queue/topology space using the actual
        // retained schema size included by shared_queue_bytes_used.
        {
            auto st = state.lock();
            const size_t budget = st->schema_growth_budget();
            SEDS_TRY_ASSIGN(const config::SchemaMergeReport report,
                            config::merge_owned_schema_snapshot_with_budget(std::move(snapshot), budget));
            if (report.changed()) st->fit_discovery_budget();
        }
        note_schema_received(side, packet_sender);
        return true;
    }
#endif
    if (pkt.data_type() == DataType::DISCOVERY_LINK_CAPABILITIES) {
        SEDS_TRY_ASSIGN(const discovery::LinkCapabilities _caps, discovery::decode_discovery_link_capabilities(pkt));
#if SEDSNET_FEC_RX
        {
            auto st = state.lock();
            fec_note_peer_capabilities(*st, side, _caps.flags);
        }
#else
        (void)_caps;
#endif
        note_payload_codec_packet(side, pkt, true);
        return true;
    }
    std::optional<std::vector<DataEndpoint>> announce;
    if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE) {
        SEDS_TRY_ASSIGN(announce, discovery::decode_discovery_announce(pkt));
    }
    std::optional<std::vector<std::string>> time_sources;
    if (pkt.data_type() == DataType::DISCOVERY_TIMESYNC_SOURCES) {
        SEDS_TRY_ASSIGN(time_sources, discovery::decode_discovery_timesync_sources(pkt));
    }
    std::optional<lock::RouterMutex<RouterInner>::Guard> guard(std::in_place, state.lock());
    RouterInner& st = **guard;
    const uint64_t now_ms = clock->now_ms();
    if (pkt.data_type() == DataType::DISCOVERY_LEAVE) {
        SEDS_TRY_ASSIGN(const bool removed, remove_discovery_peer_locked(st, packet_sender));
        if (removed) {
            note_discovery_topology_change_locked(st, now_ms);
            SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(st));
        }
        guard.reset();
        note_payload_codec_packet(side, pkt, true);
        return true;
    }
    // Resolve aliases while every retained route is still visible.
    if (decoded_topology) {
        for (discovery::TopologyBoardNode& board : decoded_topology->boards) {
            board.sender_id = canonical_sender_locked(st, board.sender_id);
            for (std::string& peer : board.connections) peer = canonical_sender_locked(st, peer);
        }
    }
    SEDS_TRY_ASSIGN(DiscoverySideState route, clone_route_or_default(st, side));
    std::unique_ptr<DiscoverySenderState> alias_state;
    if (packet_sender != pkt.sender()) alias_state = take_announcer(route, pkt.sender());
    const auto& sides = st.sides.get();
    const bool side_link_local_enabled =
        side < sides.size() && sides[side] ? sides[side]->opts.link_local_enabled : false;
    std::unique_ptr<DiscoverySenderState> sender_state = take_announcer(route, packet_sender);
    if (!sender_state) sender_state = std::move(alias_state);
    if (!sender_state) {
        SEDS_TRY_ASSIGN(sender_state, peer_record::try_box(DiscoverySenderState{}));
    }
    bool changed = false;
    if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE) {
        std::vector<DataEndpoint> reachable = std::move(*announce);  // "decoded above"
        announce.reset();
        // Empty announcements are slow-link keepalives, not endpoint
        // withdrawals. Preserve ownership until an explicit topology update,
        // leave, or expiry removes it. The common receive tail still refreshes
        // last_seen_ms without scheduling rediscovery.
        if (!reachable.empty()) {
            if (!side_link_local_enabled) retain_routable(reachable);
            discovery::TopologyBoardNode& board = sender_topology_board_mut(*sender_state, packet_sender);
            changed = board.reachable_endpoints != reachable;
            board.reachable_endpoints = std::move(reachable);
            refresh_sender_topology_state(*sender_state);
        }
    } else if (pkt.data_type() == DataType::DISCOVERY_TIMESYNC_SOURCES) {
        std::vector<std::string> sources = std::move(*time_sources);  // "decoded above"
        time_sources.reset();
        discovery::TopologyBoardNode& board = sender_topology_board_mut(*sender_state, packet_sender);
        changed = board.reachable_timesync_sources != sources;
        board.reachable_timesync_sources = std::move(sources);
        refresh_sender_topology_state(*sender_state);
    } else if (pkt.data_type() == DataType::DISCOVERY_TOPOLOGY) {
        // "topology packet was decoded before route selection"
        discovery::DiscoveryTopologyUpdate update = std::move(*decoded_topology);
        decoded_topology.reset();
        if (!side_link_local_enabled) {
            for (discovery::TopologyBoardNode& board : update.boards) retain_routable(board.reachable_endpoints);
        }
        if (!update.incremental) sender_state->has_full_topology = true;
        // `apply_shared_topology_update` takes the shared boards as
        // `Arc<Vec<..>>`; the record holds them as a mutable shared vector.
        std::shared_ptr<const Boards> shared = std::move(sender_state->topology_boards);
        changed = discovery::apply_shared_topology_update(shared, std::move(update));
        sender_state->topology_boards = std::const_pointer_cast<Boards>(std::move(shared));
        refresh_sender_topology_state(*sender_state);
    }
    if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE || pkt.data_type() == DataType::DISCOVERY_TIMESYNC_SOURCES ||
        pkt.data_type() == DataType::DISCOVERY_TOPOLOGY) {
        sender_state->observe_hop_local(now_ms);
    }
    sender_state->last_seen_ms = now_ms;
    route.announcers.insert_or_assign(std::move(packet_sender), std::move(sender_state));
    recompute_discovery_side_state(route);
    SEDS_TRY(st.commit_discovery_route(side, std::move(route)));
    SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(st));
    if (changed) note_discovery_topology_change_locked(st, now_ms);
    return true;
}

}  // namespace sedsnet::router
