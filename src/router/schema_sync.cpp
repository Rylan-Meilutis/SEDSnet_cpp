// Port of src/router/schema_sync.rs: schema request targets and schema
// response generation/admission.
#include "router.hpp"

#include <algorithm>
#include <charconv>

#include "memory_admission.hpp"
#include "message_meta.hpp"

namespace sedsnet::router {

namespace {

using discovery::DISCOVERY_ROUTE_TTL_MS;

// Rust `str::parse::<u32>`: optional '+', decimal digits, no overflow.
std::optional<uint32_t> parse_u32(std::string_view digits) {
    if (!digits.empty() && digits[0] == '+') digits.remove_prefix(1);
    if (digits.empty()) return std::nullopt;
    uint32_t value = 0;
    auto res = std::from_chars(digits.data(), digits.data() + digits.size(), value, 10);
    if (res.ec != std::errc() || res.ptr != digits.data() + digits.size()) return std::nullopt;
    return value;
}

}  // namespace

std::tuple<std::array<uint32_t, discovery::SCHEMA_REQUEST_MAX_TARGETS>, size_t, bool>
Router::missing_schema_request_targets(const RouterInner& st, RouterSideId side, uint64_t now) {
    std::array<uint32_t, discovery::SCHEMA_REQUEST_MAX_TARGETS> targets{};
    size_t count = 0;
    bool legacy_broadcast = false;
    uint32_t cursor = 0;
    if (auto it = st.discovery_side_throttle.find(side); it != st.discovery_side_throttle.end()) {
        cursor = it->second.schema_request_cursor;
    }
    auto order = [cursor](uint32_t address) -> uint64_t {
        const uint32_t delta = address - cursor;
        return delta == 0 ? (uint64_t{1} << 32) : static_cast<uint64_t>(delta);
    };
    if (const DiscoverySideState* route = st.discovery_routes.find(side)) {
        const SideTransportState* transport = nullptr;
        if (auto it = st.side_transport.find(side); it != st.side_transport.end()) transport = it->second.get();
        for (const auto& [name, peer] : route->announcers) {
            if (!peer->has_full_topology || peer->has_schema || now < peer->schema_retry_at_ms ||
                sat_sub_u64(now, peer->last_seen_ms) >= DISCOVERY_ROUTE_TTL_MS) {
                continue;
            }
            if (transport != nullptr) {
                bool in_progress = false;
                for (const auto& [id, assembly] : transport->rx_chunks) {
                    (void)id;
                    if (assembly.schema_progress_for(packet::sender_address_u32(name), now) ||
                        (peer->advertised_address && assembly.schema_progress_for(*peer->advertised_address, now))) {
                        in_progress = true;
                        break;
                    }
                }
                if (in_progress) continue;
            }
            const uint32_t address = (peer->advertised_address && *peer->advertised_address != 0)
                                         ? *peer->advertised_address
                                         : packet::sender_address_u32(name);
            if (address == 0) {
                // Numeric zero aliases have no safe scope. Preserve legacy
                // recovery for them without poisoning addressable peers.
                legacy_broadcast = true;
                continue;
            }
            const auto active = targets.begin() + static_cast<std::ptrdiff_t>(count);
            if (std::find(targets.begin(), active, address) != active) continue;
            size_t position = count;
            for (size_t i = 0; i < count; ++i) {
                if (order(address) < order(targets[i])) {
                    position = i;
                    break;
                }
            }
            if (position >= targets.size()) continue;
            const size_t next = std::min(count + 1, targets.size());
            for (size_t i = next; i-- > position + 1;) targets[i] = targets[i - 1];
            targets[position] = address;
            count = next;
        }
    }
    return std::make_tuple(targets, count, legacy_broadcast);
}

// This node's chunk receive budget refused a catalog from `address` arriving
// on `side`: it cannot be reassembled here, so asking for it again at the
// baseline retry only makes the peer resend it on the link for nothing. Back
// that peer off (doubling per refusal); a lost catalog on a lossy link is not
// a refusal and keeps the baseline retry.
void Router::note_schema_refused_locked(RouterInner& st, RouterSideId side, uint32_t address, uint64_t now) {
    // `discovery_routes.get_mut(&side)` (DerefMut).
    auto& routes = st.discovery_routes.get_mut();
    auto route_it = routes.find(side);
    if (route_it == routes.end()) return;
    for (auto& [name, peer] : route_it->second.announcers) {
        if (peer->advertised_address == address || packet::sender_address_u32(name) == address) {
            if (peer->schema_refusals < UINT8_MAX) peer->schema_refusals += 1;
            const uint32_t shift = std::min<uint32_t>(peer->schema_refusals, 16);
            const uint64_t delay = std::min(sat_mul_u64(discovery::DISCOVERY_BASELINE_RETRY_MS, uint64_t{1} << shift),
                                            discovery::DISCOVERY_SCHEMA_REFUSED_RETRY_MAX_MS);
            peer->schema_retry_at_ms = sat_add_u64(now, delay);
            break;
        }
    }
}

void Router::note_schema_received(RouterSideId side, std::string_view sender) const {
    auto st = state.lock();
    // Schema snapshots can be forwarded. They must never introduce a new
    // link-local announcer or change shared-bus reliability semantics. If
    // schema precedes topology, bounded recovery will request it again.
    std::optional<uint32_t> address;
    constexpr std::string_view prefix = "@addr:";
    if (sender.substr(0, prefix.size()) == prefix) address = parse_u32(sender.substr(prefix.size()));
    // `discovery_routes.get_mut(&side)` (DerefMut).
    auto& routes = st->discovery_routes.get_mut();
    auto route_it = routes.find(side);
    if (route_it == routes.end()) return;
    for (auto& [name, peer] : route_it->second.announcers) {
        if (name == sender ||
            (address && (peer->advertised_address == *address || packet::sender_address_u32(name) == *address))) {
            peer->has_schema = true;
            break;
        }
    }
}

// Claim one generation before building either its prefix or catalog. The
// phase byte fits existing throttle padding; no payload lives here.
Result<bool> Router::start_schema_response_generation(RouterSideId side, bool explicit_request, bool called_from_queue,
                                                      bool include_topology, bool skip_in_flight_sides) const {
    const uint64_t now = clock->now_ms();
    uint64_t claim = 0;
    {
        auto st = state.lock();
        DiscoverySideThrottleState& throttle = st->discovery_side_throttle[side];
        if (throttle.schema_response_active()) {
            if (explicit_request) throttle.set_schema_response_pending(true);
            return false;
        }
        if (!explicit_request && (!throttle.schema_response_pending() || now < throttle.next_schema_response_ms)) {
            return false;
        }
        if (st->schema_response_sequence == UINT64_MAX) {
            return Err(TelemetryError::Io("schema generation exhausted"));
        }
        claim = st->schema_response_sequence + 1;
        st->schema_response_sequence = claim;
        throttle.set_schema_response_pending(false);
        throttle.set_schema_response_active(true);
        throttle.schema_response_phase = SchemaResponsePhase::PrefixBuilding;
        throttle.schema_response_packet_id = claim;
        throttle.set_schema_response_started(false);
        throttle.next_schema_response_ms = sat_add_u64(now, discovery::DISCOVERY_FAST_INTERVAL_MS);
        throttle.set_has_sent_full(false);
        throttle.last_topology = std::vector<discovery::TopologyBoardNode>();
        if (auto it = st->side_transport.find(side); it != st->side_transport.end()) {
            it->second->refresh_transmit_header_templates();
        }
    }
    // Admit the route prefix exactly once before waiting for a catalog
    // descriptor. Refused prefixes retry as prefixes; catalog refusal must
    // never recreate accepted Address/Topology and fill the small ring.
    Result<void> prefix = emit_discovery_snapshot_on_side_claimed(called_from_queue, false, include_topology,
                                                                  skip_in_flight_sides, side, claim);
    {
        auto st = state.lock();
        auto it = st->discovery_side_throttle.find(side);
        if (it == st->discovery_side_throttle.end()) return Err(TelemetryError::BadArg());
        DiscoverySideThrottleState& throttle = it->second;
        if (!throttle.schema_response_active() ||
            throttle.schema_response_phase != SchemaResponsePhase::PrefixBuilding ||
            throttle.schema_response_packet_id != claim) {
            return false;
        }
        if (prefix.is_err()) {
            throttle.set_schema_response_active(false);
            throttle.schema_response_phase = SchemaResponsePhase::Idle;
            throttle.set_schema_response_pending(true);
            return Err(std::move(prefix).error());
        }
        if (!throttle.has_sent_full()) {
            // Liveness-only links still do not acquire a schema owner.
            throttle.set_schema_response_active(false);
            throttle.schema_response_phase = SchemaResponsePhase::Idle;
            return true;
        }
        throttle.schema_response_packet_id = 0;
        throttle.schema_response_phase = SchemaResponsePhase::CatalogWaiting;
    }
    SEDS_TRY(admit_schema_response_catalog(side));
    return true;
}

Result<bool> Router::admit_schema_response_catalog(RouterSideId side) const {
    return admit_schema_response_catalog_with(
        side, [this]() { return discovery::build_discovery_schema(sender_arc().view(), clock->now_ms()); });
}

Result<bool> Router::admit_schema_response_catalog_with(RouterSideId side, DynFnMut<Result<Packet>()> build) const {
    uint64_t claim = 0;
    {
        auto st = state.lock();
        auto it = st->discovery_side_throttle.find(side);
        if (it == st->discovery_side_throttle.end()) return Err(TelemetryError::BadArg());
        if (!it->second.schema_response_active() ||
            it->second.schema_response_phase != SchemaResponsePhase::CatalogWaiting) {
            return false;
        }
        bool protected_full = false;
        if (st->transmit_queue.len() >= st->transmit_queue.capacity()) {
            bool evictable = false;
            if (const auto index = RouterInner::transmit_eviction_candidate(st->transmit_queue)) {
                if (const TxQueued* queued = st->transmit_queue.get(*index)) {
                    evictable = queued->priority < transport_priority(DataType::DISCOVERY_SCHEMA);
                }
            }
            protected_full = !evictable;
        }
        if (protected_full || !route_allowed_locked(*st, std::nullopt, DataType::DISCOVERY_SCHEMA, side)) return false;
        if (st->schema_response_sequence == UINT64_MAX) {
            return Err(TelemetryError::Io("schema generation exhausted"));
        }
        claim = st->schema_response_sequence + 1;
        st->schema_response_sequence = claim;
        DiscoverySideThrottleState& throttle = st->discovery_side_throttle.at(side);  // "schema throttle"
        throttle.schema_response_phase = SchemaResponsePhase::CatalogBuilding;
        throttle.schema_response_packet_id = claim;
    }
    // Keep the existing full-schema working-set guard; allocation and probe
    // callbacks run outside the state lock. Stale builders cannot publish over
    // a clear/restart, even if its phase has cycled back.
    std::optional<std::pair<RouterTxItem, uint8_t>> prepared;
    std::optional<TelemetryError> prepare_error;
    {
        Result<void> checked = memory_admission::check(8192, 2048);
        if (checked.is_err()) {
            prepare_error = checked.error();
        } else {
            Result<Packet> built = build();
            if (built.is_err()) {
                prepare_error = built.error();
            } else {
                RouterTxItem item = RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(std::move(built).value())};
                Result<uint8_t> priority = item_service_priority(item.as_to_side()->data);
                if (priority.is_err()) {
                    prepare_error = priority.error();
                } else {
                    prepared.emplace(std::move(item), priority.value());
                }
            }
        }
    }
    auto st = state.lock();
    {
        auto it = st->discovery_side_throttle.find(side);
        if (it == st->discovery_side_throttle.end()) return Err(TelemetryError::BadArg());
        if (!it->second.schema_response_active() ||
            it->second.schema_response_phase != SchemaResponsePhase::CatalogBuilding ||
            it->second.schema_response_packet_id != claim) {
            return false;
        }
    }
    // Ownership publication and existing bounded queue admission share one
    // lock. There is no clear-then-orphan gap between these operations.
    Result<void> result = Ok();
    if (prepare_error) {
        result = Err(*prepare_error);
    } else {
        const uint64_t packet_id = get_hash(prepared->first.as_to_side()->data);
        DiscoverySideThrottleState& throttle = st->discovery_side_throttle.at(side);  // "schema throttle"
        throttle.schema_response_packet_id = packet_id;
        throttle.schema_response_phase = SchemaResponsePhase::Owned;
        TxQueued queued;
        queued.disposable = TX_DISPOSABLE;
        queued.item = std::move(prepared->first);
        queued.ignore_local = true;
        queued.priority = prepared->second;
        queued.delivery_state = QueuedDelivery::Untracked;
        queued.accepted_type = 0;
        queued.deferred_since_ms = 0;
        queued.retry_after_ms = 0;
        result = st->push_transmit(std::move(queued));
    }
    DiscoverySideThrottleState& throttle = st->discovery_side_throttle.at(side);  // "schema throttle"
    if (result.is_ok()) return true;
    if (result.error().kind() == TelemetryError::Kind::Io) {
        throttle.schema_response_packet_id = 0;
        throttle.schema_response_phase = SchemaResponsePhase::CatalogWaiting;
        return false;
    }
    throttle.set_schema_response_active(false);
    throttle.schema_response_phase = SchemaResponsePhase::Idle;
    throttle.set_schema_response_pending(true);
    return Err(std::move(result).error());
}

// False when `poll_schema_response_on_side` would return `Ok(false)` without
// acting (its early exits, minus the queue scan).
bool Router::schema_response_may_be_due_locked(const RouterInner& st, RouterSideId side,
                                               DynFnMut<uint64_t()> now_ms) {
    auto it = st.discovery_side_throttle.find(side);
    if (it == st.discovery_side_throttle.end()) return false;
    const DiscoverySideThrottleState& throttle = it->second;
    if (throttle.schema_response_active()) {
        return throttle.schema_response_phase == SchemaResponsePhase::CatalogWaiting;
    }
    return throttle.schema_response_pending() && now_ms() >= throttle.next_schema_response_ms;
}

Result<bool> Router::poll_schema_response_on_side(RouterSideId side) const {
    bool waiting = false;
    {
        auto st = state.lock();
        auto it = st->discovery_side_throttle.find(side);
        if (it == st->discovery_side_throttle.end()) return false;
        const DiscoverySideThrottleState& throttle = it->second;
        if (throttle.schema_response_active()) {
            if (throttle.schema_response_phase != SchemaResponsePhase::CatalogWaiting) return false;
            waiting = true;
        } else {
            if (!throttle.schema_response_pending() || clock->now_ms() < throttle.next_schema_response_ms) {
                return false;
            }
            // A pre-existing owner may be an explicit startup catalog.
            for (const TxQueued& entry : st->transmit_queue.iter()) {
                const RouterTxItem::ToSide* to_side = entry.item.as_to_side();
                if (to_side == nullptr || to_side->dst != side) continue;
                auto ty = item_data_type(to_side->data);
                if (ty.is_ok() && *ty == DataType::DISCOVERY_SCHEMA) return false;
            }
            waiting = false;
        }
    }
    if (waiting) return admit_schema_response_catalog(side);
    return start_schema_response_generation(side, false, true, true, false);
}

// Whether a fresh announcer on `side` is `name`, or describes it (a topology
// board with endpoints).
bool Router::sender_described_locked(const RouterInner& st, RouterSideId side, uint64_t name, uint64_t now_ms) {
    const DiscoverySideState* route = st.discovery_routes.find(side);
    if (route == nullptr || sat_sub_u64(now_ms, route->last_seen_ms) > DISCOVERY_ROUTE_TTL_MS) return false;
    for (const auto& [announcer, peer] : route->announcers) {
        if (sat_sub_u64(now_ms, peer->last_seen_ms) > DISCOVERY_ROUTE_TTL_MS) continue;
        if (sender_hash(announcer) == name) return true;
        for (const discovery::TopologyBoardNode& board : *peer->topology_boards) {
            if (!board.reachable_endpoints.empty() && sender_hash(board.sender_id) == name) return true;
        }
    }
    return false;
}

}  // namespace sedsnet::router
