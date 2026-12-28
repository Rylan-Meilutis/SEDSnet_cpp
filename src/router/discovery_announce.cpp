// Port of src/router/discovery_announce.rs: heard-sender bookkeeping and
// periodic discovery announcements.
#include "router.hpp"

#include <algorithm>
#include <charconv>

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

HeardSenderState* find_heard(std::vector<std::pair<RouterSideId, HeardSenderState>>& heard, RouterSideId side) {
    for (auto& [s, h] : heard) {
        if (s == side) return &h;
    }
    return nullptr;
}

}  // namespace

// Data heard on a side from a sender no fresh discovery describes (its route
// aged out during a cut longer than the TTL): remember it so the next poll
// asks that side for topology instead of waiting for the sender's next
// discovery packet (R3-C: 4.7 s).
void Router::note_heard_sender(std::string_view sender, std::optional<RouterSideId> src) const {
    if (!src || sender.substr(0, 7) == "E2EACK:") return;
    constexpr std::string_view prefix = "@addr:";
    std::optional<uint32_t> address;
    if (sender.substr(0, prefix.size()) == prefix) address = parse_u32(sender.substr(prefix.size()));
    if (address) {
        note_heard_address(*address, src);
    } else {
        note_heard_name(sender_hash(sender), src);
    }
}

void Router::note_heard_address(uint32_t address, std::optional<RouterSideId> src) const {
    if (!src) return;
    const RouterSideId side = *src;
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    for (const auto& [s, h] : st->discovery_heard) {
        if (s == side && h.described.first == address && sat_sub_u64(now_ms, h.described.second) < 1'000) return;
    }
    const std::optional<std::string_view> hostname = hostname_for_address_borrowed_locked(*st, address);
    if (!hostname) return;
    const uint64_t name = sender_hash(*hostname);
    if (name == sender_hash(sender_arc().view()) || sender_described_locked(*st, side, name, now_ms)) {
        heard_slot(st->discovery_heard, side).described = std::make_pair(address, now_ms);
        return;
    }
    HeardSenderState& slot = heard_slot(st->discovery_heard, side);
    if (!slot.undescribed || slot.undescribed->first != name) slot.heard_requests = 0;
    slot.undescribed = std::make_pair(name, now_ms);
}

void Router::note_heard_name(uint64_t name, std::optional<RouterSideId> src) const {
    if (!src) return;
    const RouterSideId side = *src;
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (name == sender_hash(sender_arc().view()) || sender_described_locked(*st, side, name, now_ms)) return;
    HeardSenderState& slot = heard_slot(st->discovery_heard, side);
    if (!slot.undescribed || slot.undescribed->first != name) slot.heard_requests = 0;
    slot.undescribed = std::make_pair(name, now_ms);
}

Result<bool> Router::poll_discovery_announce() const {
    const uint64_t now_ms = clock->now_ms();
    // One lock serves the whole poll unless a recovery request has to be sent
    // (sending takes the lock itself).
    std::optional<lock::RouterMutex<RouterInner>::Guard> st(std::in_place, state.lock());
#if SEDSNET_FEATURE_STD
    {
        const bool dirty = (*st)->local_services && (*st)->local_services->managed_registration_dirty;
        if (dirty) {
            note_discovery_topology_change_locked(**st, now_ms);
            if ((*st)->local_services) (*st)->local_services->managed_registration_dirty = false;
        }
    }
#endif
    // An address/keepalive proves liveness, not receipt of the detailed
    // baseline. Recover a lost bootstrap without waiting 120 seconds or
    // discarding existing routes. Coalesce all missing peers on one side.
    std::vector<RouterSideId> recovery_sides;
    {
        RouterInner& inner = **st;
        for (RouterSideId side = 0; side < inner.sides.get().size(); ++side) {
            std::optional<std::pair<uint64_t, uint64_t>> heard;
            uint8_t heard_requests = 0;
            if (const HeardSenderState* h = find_heard(inner.discovery_heard, side)) {
                heard = h->undescribed;
                heard_requests = h->heard_requests;
            }
            const bool heard_missing =
                heard_requests < HEARD_REQUESTS_MAX && heard &&
                sat_sub_u64(now_ms, heard->second) <= DISCOVERY_ROUTE_TTL_MS &&
                !sender_described_locked(inner, side, heard->first, now_ms);
            // Described now (or aged): forget it. Past its request cap it is
            // kept, so the same silent sender does not re-arm.
            if (heard && (sat_sub_u64(now_ms, heard->second) > DISCOVERY_ROUTE_TTL_MS ||
                          sender_described_locked(inner, side, heard->first, now_ms))) {
                if (HeardSenderState* h = find_heard(inner.discovery_heard, side)) {
                    h->undescribed.reset();
                    h->heard_requests = 0;
                }
            }
            bool missing = heard_missing;
            if (!missing) {
                if (const DiscoverySideState* route = inner.discovery_routes.find(side)) {
                    for (const auto& [name, peer] : route->announcers) {
                        if (peer->has_full_topology || sat_sub_u64(now_ms, peer->last_seen_ms) >= DISCOVERY_ROUTE_TTL_MS) {
                            continue;
                        }
                        bool bridged = false;
                        for (const auto& [bridge_name, bridge] : route->announcers) {
                            (void)bridge_name;
                            if (!bridge->has_full_topology ||
                                sat_sub_u64(now_ms, bridge->last_seen_ms) >= DISCOVERY_ROUTE_TTL_MS) {
                                continue;
                            }
                            // A bridge describes the peer only with its
                            // endpoints: an RRLS lists a primary it lost with
                            // none (R2-C: the returning primary owned no status
                            // for 5.4 s).
                            for (const discovery::TopologyBoardNode& board : *bridge->topology_boards) {
                                if (board.sender_id == name && !board.reachable_endpoints.empty()) {
                                    bridged = true;
                                    break;
                                }
                            }
                            if (bridged) break;
                        }
                        if (!bridged) {
                            missing = true;
                            break;
                        }
                    }
                }
            }
            if (!missing) {
                if (HeardSenderState* h = find_heard(inner.discovery_heard, side)) h->retry_ms = 0;
                continue;
            }
            bool due_now;
            {
                DiscoverySideThrottleState& throttle = inner.discovery_side_throttle[side];
                if (throttle.next_topology_request_ms == 0) {
                    throttle.next_topology_request_ms = sat_add_u64(now_ms, discovery::DISCOVERY_BASELINE_GRACE_MS);
                    due_now = false;
                } else {
                    due_now = now_ms >= throttle.next_topology_request_ms;
                }
            }
            if (due_now) {
                // Bounded backoff: a lossy slow link must not storm requests
                // (and the replies they draw) at the retry floor. Only a
                // heard, undescribed sender (its route aged during a cut)
                // retries fast, backing off 1 s, 2 s, 4 s and capped at
                // HEARD_REQUESTS_MAX; an announcer still missing its baseline
                // keeps the 5 s retry (a lossy slow link otherwise drew a
                // storm of requests and replies that starved heartbeats).
                HeardSenderState& slot = heard_slot(inner.discovery_heard, side);
                uint32_t step;
                if (heard_missing) {
                    if (slot.heard_requests < UINT8_MAX) slot.heard_requests += 1;
                    step = slot.retry_ms == 0 ? static_cast<uint32_t>(discovery::DISCOVERY_TOPOLOGY_RETRY_MS)
                                              : slot.retry_ms;
                    const uint32_t doubled = step > UINT32_MAX / 2 ? UINT32_MAX : step * 2;
                    slot.retry_ms = std::min(doubled, static_cast<uint32_t>(discovery::DISCOVERY_BASELINE_RETRY_MS));
                } else {
                    step = static_cast<uint32_t>(discovery::DISCOVERY_BASELINE_RETRY_MS);
                }
                inner.discovery_side_throttle[side].next_topology_request_ms =
                    sat_add_u64(now_ms, static_cast<uint64_t>(step));
                recovery_sides.push_back(side);
            }
        }
    }
    bool recovering = !recovery_sides.empty();
    if (recovering) {
        st.reset();
        for (RouterSideId side : recovery_sides) {
            SEDS_TRY_ASSIGN(Packet pkt, discovery::build_discovery_topology_request(sender_arc().view(), now_ms));
            SEDS_TRY(emit_internal_tx(RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(std::move(pkt))},
                                      true, true));
        }
        st.emplace(state.lock());
    }
    std::vector<RouterSideId> schema_recovery_sides;
    {
        RouterInner& inner = **st;
        for (RouterSideId side = 0; side < inner.sides.get().size(); ++side) {
            // Eligibility cannot change a future grace/retry deadline. Avoid
            // scanning/sorting all announcers on the embedded poll hot path.
            if (auto it = inner.discovery_side_throttle.find(side); it != inner.discovery_side_throttle.end() &&
                                                                     it->second.next_schema_request_ms != 0 &&
                                                                     now_ms < it->second.next_schema_request_ms) {
                continue;
            }
            const auto [targets, count, legacy] = missing_schema_request_targets(inner, side, now_ms);
            (void)targets;
            const bool missing = count != 0 || legacy;
            if (!missing) continue;
            DiscoverySideThrottleState& throttle = inner.discovery_side_throttle[side];
            if (throttle.next_schema_request_ms == 0) {
                throttle.next_schema_request_ms = sat_add_u64(now_ms, discovery::DISCOVERY_BASELINE_GRACE_MS);
            } else if (now_ms >= throttle.next_schema_request_ms) {
                throttle.next_schema_request_ms = sat_add_u64(now_ms, discovery::DISCOVERY_BASELINE_RETRY_MS);
                schema_recovery_sides.push_back(side);
            }
        }
    }
    const bool schema_recovering = !schema_recovery_sides.empty();
    recovering = recovering || schema_recovering;
    if (schema_recovering) {
        st.reset();
        for (RouterSideId side : schema_recovery_sides) {
            std::array<uint32_t, discovery::SCHEMA_REQUEST_MAX_TARGETS> addresses{};
            size_t count = 0;
            bool legacy = false;
            {
                auto guard = state.lock();
                std::tie(addresses, count, legacy) = missing_schema_request_targets(*guard, side, now_ms);
            }
            if (count == 0 && !legacy) continue;
            std::optional<Packet> pkt;
            if (legacy) {
                SEDS_TRY_ASSIGN(pkt, discovery::build_discovery_schema_request(sender_arc().view(), now_ms));
            } else {
                SEDS_TRY_ASSIGN(pkt, discovery::build_scoped_discovery_schema_request(
                                         sender_arc().view(), now_ms,
                                         std::span<const uint32_t>(addresses.data(), count)));
            }
            SEDS_TRY(emit_internal_tx(
                RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(std::move(*pkt))}, true, true));
            if (!legacy) {
                auto guard = state.lock();
                if (auto it = guard->discovery_side_throttle.find(side); it != guard->discovery_side_throttle.end()) {
                    it->second.schema_request_cursor = addresses[count - 1];
                }
            }
        }
        st.emplace(state.lock());
    }
    bool due;
    {
        RouterInner& inner = **st;
        const bool removed = prune_discovery_routes_locked(inner, now_ms);
        if (removed) {
            SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(inner));
            note_discovery_topology_change_locked(inner, now_ms);
        }
        inner.fit_discovery_budget();
        bool has_any = false;
        const auto& sides = inner.sides.get();
        for (RouterSideId side_id = 0; side_id < sides.size() && !has_any; ++side_id) {
            if (!sides[side_id]) continue;
            if (!route_allowed_locked(inner, std::nullopt, DataType::DISCOVERY_ANNOUNCE, side_id)) continue;
            bool in_flight = false;
            for (const auto& [key, tx_state] : inner.reliable_tx) {
                if (key.first != side_id || tx_state.sent.empty()) continue;
                const auto ty = DataType::try_from_u32(key.second);
                if (ty && discovery::is_discovery_type(*ty)) {
                    in_flight = true;
                    break;
                }
            }
            auto it = inner.discovery_side_throttle.find(side_id);
            if (it == inner.discovery_side_throttle.end()) {
                has_any = true;
            } else {
                const DiscoverySideThrottleState& throttle = it->second;
                has_any = (!in_flight && (!throttle.has_sent_full() || throttle.pending_incremental())) ||
                          throttle.liveness_due(now_ms);
            }
        }
        if (sides.empty() || !has_any) return recovering;
        due = inner.discovery_cadence.due(now_ms);
    }
    st.reset();
    if (!due) return recovering;
    // Runtime liveness/topology refreshes must stay small. A full schema is
    // sent by the initial explicit announce and in response to
    // DiscoverySchemaRequest; repeating it at every cadence can starve
    // commands on constrained serial and radio links. A stalled reliable link
    // must not prevent freshly learned routes from propagating across another
    // healthy side. Only omit the side that already has discovery awaiting
    // its hop ACK, except for bounded liveness pings that must not depend on
    // that ACK arriving.
    SEDS_TRY(queue_discovery_announce(false, true));
    return true;
}

Result<bool> Router::learn_discovery_packet(const Packet& pkt, std::optional<RouterSideId> src,
                                            bool called_from_queue) const {
    bool get_admitted = false;
    return learn_discovery_packet_with_get_admission(pkt, src, called_from_queue, get_admitted);
}

}  // namespace sedsnet::router
