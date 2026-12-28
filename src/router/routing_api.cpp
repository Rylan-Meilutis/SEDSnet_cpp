// Port of src/router/routing_api.rs: route mode/weight/priority/override API,
// peer leave/forget and discovery polling.
#include "router.hpp"

#include <algorithm>

#include "message_meta.hpp"

namespace sedsnet::router {

namespace {

// `let _ = Self::side_ref(&st, side).map_err(|_| TelemetryError::BadArg)?;`
bool side_missing(const RouterInner& st, RouterSideId side) { return Router::side_ref(st, side).is_err(); }

}  // namespace

// Set the route-selection policy for traffic originating from `src`.
//
// `src == None` targets locally-originated router TX. `src == Some(side)`
// targets traffic that was received from a specific ingress side. `mode` only
// matters when more than one destination side is currently eligible.
Result<void> Router::set_source_route_mode(std::optional<RouterSideId> src, RouteSelectionMode mode) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    // Keep an explicitly selected Fanout mode distinct from the absence of a
    // policy. With discovery enabled, no policy intentionally uses adaptive
    // single-path selection; explicit Fanout must override that.
    st->source_route_modes.insert_or_assign(src, mode);
    st->route_selection_cursors.erase(src);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Clear any source-specific route-selection override for `src`.
Result<void> Router::clear_source_route_mode(std::optional<RouterSideId> src) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->source_route_modes.erase(src);
    st->route_selection_cursors.erase(src);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Set the weighted-routing weight from `src` toward `dst`.
Result<void> Router::set_route_weight(std::optional<RouterSideId> src, RouterSideId dst, uint32_t weight) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->route_weights.insert_or_assign(std::make_pair(src, dst), weight);
    st->route_selection_cursors.erase(src);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Clear a previously configured weighted-routing weight override.
Result<void> Router::clear_route_weight(std::optional<RouterSideId> src, RouterSideId dst) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->route_weights.erase(std::make_pair(src, dst));
    st->route_selection_cursors.erase(src);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Set the failover priority from `src` toward `dst`. Lower numeric `priority`
// wins when the source route mode is `RouteSelectionMode::Failover`.
Result<void> Router::set_route_priority(std::optional<RouterSideId> src, RouterSideId dst, uint32_t priority) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->route_priorities.insert_or_assign(std::make_pair(src, dst), priority);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Clear a previously configured failover priority override.
Result<void> Router::clear_route_priority(std::optional<RouterSideId> src, RouterSideId dst) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->route_priorities.erase(std::make_pair(src, dst));
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Allow or block routing from `src` toward `dst`.
Result<void> Router::set_route(std::optional<RouterSideId> src, RouterSideId dst, bool enabled) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->route_overrides.get_mut().insert_or_assign(std::make_pair(src, dst), enabled);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Allow or block routing for a specific `DataType` from `src` toward `dst`.
// Typed route rules act as allowlists once any rule exists for the
// `(src, ty)` pair.
Result<void> Router::set_typed_route(std::optional<RouterSideId> src, DataType ty, RouterSideId dst,
                                     bool enabled) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->typed_route_overrides.get_mut().insert_or_assign(std::make_tuple(src, ty.as_u32(), dst), enabled);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Clear a typed route override for the `(src, ty, dst)` triple.
Result<void> Router::clear_typed_route(std::optional<RouterSideId> src, DataType ty, RouterSideId dst) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->typed_route_overrides.get_mut().erase(std::make_tuple(src, ty.as_u32(), dst));
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Clear a non-typed route override so the router falls back to default
// behavior.
Result<void> Router::clear_route(std::optional<RouterSideId> src, RouterSideId dst) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_missing(*st, dst)) return Err(TelemetryError::BadArg());
    if (src && side_missing(*st, *src)) return Err(TelemetryError::BadArg());
    st->route_overrides.get_mut().erase(std::make_pair(src, dst));
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Queue a built-in discovery advertisement describing this router's local
// endpoints.
Result<void> Router::announce_discovery() const { return queue_discovery_announce(true, false); }

// Broadcast that this router is leaving so peers can prune topology
// immediately.
Result<void> Router::announce_leave() const {
    const SharedStr sender = sender_arc();
    SEDS_TRY_ASSIGN(Packet pkt, discovery::build_discovery_leave(sender.view(), clock->now_ms()));
    return tx_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))});
}

// Forget `hostname` as a reachable peer now, for an application that has
// established by its own means that the peer is out of range, instead of
// waiting for its discovery routes to expire (`DISCOVERY_ROUTE_TTL_MS`).
//
// Its routes go as if it had sent a discovery leave, so no new reliable frame
// is owed to it. It is also retired from the destinations of every pending
// end-to-end reliable frame: a frame then completes once its remaining
// destinations acknowledge it, and a frame owed to no one else completes
// now. Returns the number of pending frames it was retired from.
Result<size_t> Router::forget_peer(std::string_view hostname) const {
    const uint64_t now_ms = clock->now_ms();
    std::vector<uint64_t> owners;
    {
        auto st = state.lock();
        const std::string leaving = canonical_sender_locked(*st, hostname);
        SEDS_TRY_ASSIGN(const bool removed, remove_discovery_peer_locked(*st, leaving));
        if (removed) {
            note_discovery_topology_change_locked(*st, now_ms);
            SEDS_TRY(reconcile_end_to_end_reliable_destinations_locked(*st));
        }
        owners.push_back(sender_hash(leaving));
        if (auto it = st->address_book.find(leaving); it != st->address_book.end()) {
            owners.push_back(static_cast<uint64_t>(it->second->address));
        }
    }
    return retire_owners_from_pending(owners, false);
}

// After a segment proxy's Ordered frame exhausted: remove the owners that
// missed it from the later frames of the same stream it still holds, and
// drop a frame owed to those owners alone. The remaining frames are released
// in order by `release_ordered_successors`.
void Router::retire_ordered_gap_owners_locked(RouterInner& st,
                                              std::span<const std::pair<uint32_t, std::vector<uint64_t>>> gaps) {
    auto& end_to_end_reliable_tx = st.end_to_end_reliable_tx;
    auto& reliable_exhausted = st.reliable_exhausted;
    for (auto it = end_to_end_reliable_tx.begin(); it != end_to_end_reliable_tx.end();) {
        EndToEndReliableSent& sent = *it->second;
        const std::vector<uint64_t>* owners = nullptr;
        if (sent.ordered_type) {
            for (const auto& [gap_ty, gap_owners] : gaps) {
                if (gap_ty == *sent.ordered_type) {
                    owners = &gap_owners;
                    break;
                }
            }
        }
        bool keep = true;
        if (owners != nullptr) {
            const size_t before = sent.pending_destinations.size();
            for (uint64_t owner : *owners) sent.pending_destinations.erase(owner);
            const uint64_t removed = static_cast<uint64_t>(before - sent.pending_destinations.size());
            if (removed != 0) {
                auto& c = reliable_exhausted;
                c.silent_owner_retired_ordered = sat_add_u64(c.silent_owner_retired_ordered, removed);
                if (sent.pending_destinations.empty()) {
                    if (static_cast<uint64_t>(frozen_owner_count(sent.data)) > removed) {
                        c.silent_owner_completed_ordered = sat_add_u64(c.silent_owner_completed_ordered, 1);
                    }
                    keep = false;
                }
            }
        }
        if (keep) {
            ++it;
        } else {
            it = end_to_end_reliable_tx.erase(it);
        }
    }
}

// Retires `owners` from every pending end-to-end frame: a frame then
// completes once its remaining owners acknowledge it, and one owed to no one
// else completes now. An ABORT or urgent frame is never completed this way
// (as with complete_reliable): it keeps such an owner while no one else still
// owes it, and retries out its own span. Returns the number of frames retired
// from.
Result<size_t> Router::retire_owners_from_pending(std::span<const uint64_t> owners, bool silent) const {
    auto contains = [&](uint64_t owner) { return std::find(owners.begin(), owners.end(), owner) != owners.end(); };
    size_t retired = 0;
#if SEDSNET_FEATURE_STD
    std::vector<std::tuple<uint64_t, std::unique_ptr<EndToEndReliableSent>, uint64_t>> finished;
#endif
    {
        auto st = state.lock();
        std::vector<uint64_t> completed;
        auto& reliable_exhausted = st->reliable_exhausted;
        for (auto& [packet_id, sent_box] : st->end_to_end_reliable_tx) {
            EndToEndReliableSent& sent = *sent_box;
            bool is_protected = false;
            if (auto ty = item_data_type(sent.data); ty.is_ok()) {
                is_protected = type_is_urgent(*ty) || ty->as_str().view() == "ABORT";
            }
            // A silent owner stays owed every Ordered, ABORT and urgent
            // frame: only the application decides to forget a peer from
            // those.
            if (silent && (is_protected || sent.ordered_type.has_value())) continue;
            if (is_protected) {
                bool all_owned = true;
                for (const auto& [owner, side] : sent.pending_destinations) {
                    (void)side;
                    if (!contains(owner)) {
                        all_owned = false;
                        break;
                    }
                }
                if (all_owned) continue;
            }
            const size_t before = sent.pending_destinations.size();
            for (uint64_t owner : owners) sent.pending_destinations.erase(owner);
            const uint64_t removed = static_cast<uint64_t>(before - sent.pending_destinations.size());
            if (removed != 0) {
                retired += 1;
                const bool done = sent.pending_destinations.empty();
                if (done) completed.push_back(packet_id);
                if (silent) {
                    auto& c = reliable_exhausted;
                    const bool ordered = sent.ordered_type.has_value();
                    uint64_t& owners_n = ordered ? c.silent_owner_retired_ordered : c.silent_owner_retired_unordered;
                    uint64_t& frames_n =
                        ordered ? c.silent_owner_completed_ordered : c.silent_owner_completed_unordered;
                    owners_n = sat_add_u64(owners_n, removed);
                    // Completed for owners that acknowledged it, not a frame
                    // owed to the silent owner alone.
                    if (done && static_cast<uint64_t>(frozen_owner_count(sent.data)) > removed) {
                        frames_n = sat_add_u64(frames_n, 1);
                    }
                }
            }
        }
        for (uint64_t packet_id : completed) {
#if SEDSNET_FEATURE_STD
            auto it = st->end_to_end_reliable_tx.find(packet_id);
            if (it != st->end_to_end_reliable_tx.end()) {
                std::unique_ptr<EndToEndReliableSent> sent = std::move(it->second);
                st->end_to_end_reliable_tx.erase(it);
                finished.emplace_back(packet_id, std::move(sent), serial());
            }
#else
            st->end_to_end_reliable_tx.erase(packet_id);
#endif
        }
    }
    SEDS_TRY(release_ordered_successors());
#if SEDSNET_FEATURE_STD
    for (auto& [packet_id, sent, cutoff] : finished) retire_completed_writes(packet_id, *sent, cutoff);
#endif
    return retired;
}

// Queue a discovery advertisement if the adaptive cadence says one is due.
Result<bool> Router::poll_discovery() const {
    // Keep ordinary route/liveness cadence independent of schema pressure.
    SEDS_TRY_ASSIGN(bool emitted, poll_discovery_announce());
    // Find the sides whose schema response may be due under one lock; only
    // those take poll_schema_response_on_side (which re-checks). Idle, this
    // is one lock per poll instead of two per side.
    size_t next = 0;
    while (true) {
        std::optional<RouterSideId> due;
        {
            auto st = state.lock();
            std::optional<uint64_t> now;
            const auto& sides = st->sides.get();
            for (size_t side = next; side < sides.size(); ++side) {
                if (!sides[side]) continue;
                if (schema_response_may_be_due_locked(*st, side, [&]() -> uint64_t {
                        if (!now) now = clock->now_ms();
                        return *now;
                    })) {
                    due = side;
                    break;
                }
            }
        }
        if (!due) break;
        SEDS_TRY_ASSIGN(const bool side_emitted, poll_schema_response_on_side(*due));
        emitted = emitted || side_emitted;
        next = *due + 1;
    }
    return emitted;
}

Result<void> Router::request_topology() const {
    const SharedStr sender = sender_arc();
    SEDS_TRY_ASSIGN(Packet pkt, discovery::build_discovery_topology_request(sender.view(), clock->now_ms()));
    return tx_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))});
}

Result<void> Router::request_schema() const {
    const SharedStr sender = sender_arc();
    SEDS_TRY_ASSIGN(Packet pkt, discovery::build_discovery_schema_request(sender.view(), clock->now_ms()));
    return tx_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt))});
}

// Mark a data type as a network-managed variable.
//
// The router caches the latest packet for this type when it is locally
// transmitted or received from the network. Peers can request the latest
// cached value and the router will replay the original value packet, so user
// endpoint handlers see the same API shape as a normal update.
Result<void> Router::enable_managed_variable(DataType ty) const {
    return enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE);
}

}  // namespace sedsnet::router
