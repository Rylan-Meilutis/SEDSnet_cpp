// Port of src/router/sides.rs: side registration, removal and per-side
// settings.
#include "router.hpp"

namespace sedsnet::router {

namespace {

// The shared body of the `add_side_*` registrations: reuse the first free
// slot, else append, then create the side's runtime records.
RouterSideId register_side(const Router& router, RouterInner& st, RouterSide side) {
    auto& sides = st.sides.get_mut();
    RouterSideId id = sides.size();
    for (RouterSideId i = 0; i < sides.size(); ++i) {
        if (!sides[i]) {
            id = i;
            break;
        }
    }
    if (id < sides.size()) {
        sides[id] = std::move(side);
    } else {
        sides.push_back(std::move(side));
    }
    st.side_runtime_stats.insert_or_assign(id, std::make_unique<SideRuntimeStatsInner>());
    router.fec_side_added(st, id);
    st.side_transport.insert_or_assign(id, std::make_unique<SideTransportState>());
    Router::note_discovery_topology_change_locked(st, router.clock->now_ms());
    return id;
}

bool rx_commit_busy(const RouterInner& st, RouterSideId side) {
    for (const auto& [id, route] : st.reliable_return_routes) {
        (void)id;
        if (route.side == side && route.local_admission_token != 0 && route.admission_committing) return true;
    }
    return false;
}

// `matches!(item, ToSide { dst, .. } | ReliableReplay { dst, .. } if dst == side)`.
bool queued_for_side(const TxQueued& queued, RouterSideId side) {
    if (const RouterTxItem::ToSide* to_side = queued.item.as_to_side()) return to_side->dst == side;
    if (const RouterTxItem::ReliableReplay* replay = queued.item.as_reliable_replay()) return replay->dst == side;
    return false;
}

}  // namespace

// Register a side whose TX callback consumes packed packet bytes.
RouterSideId Router::add_side_packed(std::string_view name, ArcFn<Result<void>(std::span<const uint8_t>)> tx) const {
    return add_side_packed_with_options(name, std::move(tx), RouterSideOptions{});
}

// Register a packed side with the compact small-packet transport preset
// enabled. `max_frame_bytes == 0` keeps header-template reuse enabled without
// chunking.
RouterSideId Router::add_side_packed_small_packets(std::string_view name,
                                                   ArcFn<Result<void>(std::span<const uint8_t>)> tx,
                                                   size_t max_frame_bytes) const {
    return add_side_packed_with_options(name, std::move(tx),
                                        RouterSideOptions{}.with_small_packet_transport(max_frame_bytes));
}

// Register a packed-output side with explicit side options.
RouterSideId Router::add_side_packed_with_options(std::string_view name,
                                                  ArcFn<Result<void>(std::span<const uint8_t>)> tx,
                                                  RouterSideOptions opts) const {
    auto st = state.lock();
    RouterSide side{SharedStr(name), RouterTxHandlerFn::Packed(std::move(tx)), std::move(opts)};
    return register_side(*this, *st, std::move(side));
}

// Register a packed-output side whose callback also receives SEDSNet's
// logical scheduler priority for the frame.
RouterSideId Router::add_side_packed_with_priority_and_options(
    std::string_view name, ArcFn<Result<void>(std::span<const uint8_t>, uint8_t)> tx, RouterSideOptions opts) const {
    auto st = state.lock();
    RouterSide side{SharedStr(name), RouterTxHandlerFn::PackedWithPriority(std::move(tx)), std::move(opts)};
    return register_side(*this, *st, std::move(side));
}

// Register a side whose TX callback receives decoded `Packet` values.
RouterSideId Router::add_side_packet(std::string_view name, ArcFn<Result<void>(const Packet&)> tx) const {
    return add_side_packet_with_options(name, std::move(tx), RouterSideOptions{});
}

// Register a packet-output side with explicit side options.
RouterSideId Router::add_side_packet_with_options(std::string_view name, ArcFn<Result<void>(const Packet&)> tx,
                                                  RouterSideOptions opts) const {
    auto st = state.lock();
    RouterSide side{SharedStr(name), RouterTxHandlerFn::Packet(std::move(tx)), std::move(opts)};
    return register_side(*this, *st, std::move(side));
}

// Remove a side while keeping existing side IDs stable. Removed side IDs are
// tombstoned rather than renumbered so cached IDs for the remaining sides stay
// valid.
Result<void> Router::remove_side(RouterSideId side) const {
    const uint64_t now_ms = clock->now_ms();
    {
#if !SEDSNET_FEATURE_STD
        if (side_tx_gate.is_active()) return Err(TelemetryError::Io("side tx busy"));
#endif
        auto st = state.lock();
        if (rx_commit_busy(*st, side)) return Err(TelemetryError::Io("side rx commit busy"));

#if SEDSNET_FEATURE_STD
        if (auto it = st->side_transport.find(side);
            it != st->side_transport.end() && it->second->tx_callback_gate->is_active()) {
            return Err(TelemetryError::Io("side tx busy"));
        }
#endif
        {
            // `st.sides.get_mut(side)` (DerefMut).
            auto& sides = st->sides.get_mut();
            if (side >= sides.size()) return Err(TelemetryError::BadArg());
            if (!sides[side]) return Err(TelemetryError::BadArg());
#if SEDSNET_FEATURE_STD
            invalidate_retry_side(side);
#endif
            sides[side].reset();
        }
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        if (st->latest_side() == side) {
            st->latest_turn_phase = 0;
            st->latest_turn_credit = 0;
            st->tx_policy_flags &= 1;
        }
#endif
        while (!st->sides.get().empty() && !st->sides.get().back()) st->sides.get_mut().pop_back();
        // Keep the small side table allocation for reuse. Embedded links can
        // disappear and return frequently; shrinking here turned every tail
        // remove/add cycle into a free/allocation pair. The retained capacity
        // remains owned by the router and is released when the router drops.
        std::erase_if(st->route_overrides.get_mut(), [&](const auto& entry) {
            return entry.first.first == side || entry.first.second == side;
        });
        std::erase_if(st->typed_route_overrides.get_mut(), [&](const auto& entry) {
            return std::get<0>(entry.first) == side || std::get<2>(entry.first) == side;
        });
        std::erase_if(st->route_weights, [&](const auto& entry) {
            return entry.first.first == side || entry.first.second == side;
        });
        std::erase_if(st->route_priorities, [&](const auto& entry) {
            return entry.first.first == side || entry.first.second == side;
        });
        st->source_route_modes.erase(std::optional<RouterSideId>(side));
        st->route_selection_cursors.erase(std::optional<RouterSideId>(side));
        st->adaptive_route_stats.erase(side);
#if SEDSNET_FEATURE_PATH_ESTIMATION
        std::erase_if(st->ordered_paths, [&](const auto& entry) { return entry.second == side; });
#endif
#if SEDSNET_FEATURE_STD
        std::erase_if(st->destination_paths, [&](const auto& entry) { return entry.first.second == side; });
#endif
        st->discovery_side_throttle.erase(side);
#if SEDSNET_FEATURE_TIMESYNC
        st->timesync_side_throttle.erase(side);
#endif
        st->side_runtime_stats.erase(side);
        st->side_transport.erase(side);
        fec_side_removed(*st, side);
#if SEDSNET_FEATURE_BATCH_DELTA
        {
            st->batch_tx.erase(side);
            batch_note_waiting_locked(*st);
        }
#endif
        for (auto it = st->reliable_return_routes.begin(); it != st->reliable_return_routes.end();) {
            ReliableReturnRouteState& route = it->second;
            if (route.side != side) {
                ++it;
            } else if (route.local_admission_token != 0) {
                route.admission_cancelled = true;
                ++it;
            } else {
                it = st->reliable_return_routes.erase(it);
            }
        }
        while (true) {
            std::optional<uint32_t> ty;
            for (const TxQueued& queued : st->transmit_queue.iter()) {
                const RouterTxItem::ToSide* to_side = queued.item.as_to_side();
                if (RouterInner::local_ordered_side(queued) && to_side != nullptr && to_side->dst == side) {
                    ty = queued.accepted_type;
                    break;
                }
            }
            if (!ty) break;
            st->cancel_accepted_type(*ty);
        }
        st->refresh_retry_hint();
        st->retain_transmit([&](const TxQueued& queued) { return !queued_for_side(queued, side); });
        st->received_queue.retain([&](const RouterRxItem& queued) { return queued.src != side; });
        std::erase_if(st->reliable_tx, [&](const auto& entry) { return entry.first.first == side; });
        std::erase_if(st->reliable_rx, [&](const auto& entry) { return entry.first.first == side; });
        {
            st->cancel_managed_refresh_side(side);
            st->discovery_routes.get_mut().erase(side);
            note_discovery_topology_change_locked(*st, now_ms);
        }
    }
    if (isr_rx_queue) {
        SEDS_TRY_ASSIGN(IsrRxQueueGuard isr_rx, isr_rx_queue->try_lock());
        isr_rx->retain([&](const RouterRxItem& queued) { return queued.src != side; });
    }
    return Ok();
}

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
// Opt one packed egress into newest-pending best-effort reports (default
// disabled). One side per router, IDs 0..126; None disables.
Result<void> Router::set_latest_value_side(std::optional<RouterSideId> side) const {
    auto st = state.lock();
    uint8_t encoded = 0;
    if (side) {
        if (*side >= 127) return Err(TelemetryError::BadArg());
        auto entry = side_ref(*st, *side);
        if (entry.is_err()) return Err(TelemetryError::BadArg());
        if ((*entry)->tx_handler.as_packet() != nullptr) return Err(TelemetryError::BadArg());
        encoded = static_cast<uint8_t>((static_cast<uint8_t>(*side) + 1) << 1);
    }
    if (encoded != 0 && st->latest_service_seq == UINT32_MAX) return Err(TelemetryError::BadArg());
    if (st->latest_service_seq < UINT32_MAX) st->latest_service_seq += 1;
    st->tx_policy_flags = static_cast<uint8_t>((st->tx_policy_flags & 1) | encoded);
    st->latest_turn_phase = 0;
    st->latest_turn_credit = 0;
    st->clear_canonical_turn_flags();
    return Ok();
}
#endif

// Enable or disable ingress processing for a registered side. When disabled,
// ingress is rejected before local delivery, discovery learning, or
// forwarding.
Result<void> Router::set_side_ingress_enabled(RouterSideId side, bool enabled) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (!enabled && rx_commit_busy(*st, side)) return Err(TelemetryError::Io("side rx commit busy"));

    {
        // `st.sides.get_mut(side)` (DerefMut).
        auto& sides = st->sides.get_mut();
        if (side >= sides.size() || !sides[side]) return Err(TelemetryError::BadArg());
        sides[side]->opts.ingress_enabled = enabled;
    }
    if (!enabled) {
        for (auto& [id, route] : st->reliable_return_routes) {
            (void)id;
            if (route.side == side && route.local_admission_token != 0) route.admission_cancelled = true;
        }
    }
    if (!enabled) st->cancel_managed_refresh_side(side);
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

// Declare a registered side point to point (or not).
Result<void> Router::set_side_point_to_point(RouterSideId side, bool enabled) const {
    auto st = state.lock();
    auto& sides = st->sides.get_mut();
    if (side >= sides.size() || !sides[side]) return Err(TelemetryError::BadArg());
    sides[side]->opts.point_to_point = enabled;
    return Ok();
}

#if SEDSNET_FEATURE_COMPACT_BUNDLE
// Switch a registered side to (or from) compact bundles.
Result<void> Router::set_side_compact_bundle(RouterSideId side, bool enabled) const {
    auto st = state.lock();
    auto& sides = st->sides.get_mut();
    if (side >= sides.size() || !sides[side]) return Err(TelemetryError::BadArg());
    sides[side]->opts.compact_bundle = enabled;
    return Ok();
}

// Whether the writer for `side` sends compact bundles.
bool Router::side_compact_bundle_active(RouterSideId side) const {
    auto st = state.lock();
    const auto& sides = st->sides.get();
    return side < sides.size() && sides[side] && sides[side]->opts.compact_bundle;
}
#endif

// Enable or disable egress toward a registered side. When `enabled` is
// `false`, the router keeps the side but stops routing packets toward it.
Result<void> Router::set_side_egress_enabled(RouterSideId side, bool enabled) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    bool changed;
    {
        const auto& sides = st->sides.get();
        if (side >= sides.size() || !sides[side]) return Err(TelemetryError::BadArg());
        changed = sides[side]->opts.egress_enabled != enabled;
    }
    if (!enabled && changed && rx_commit_busy(*st, side)) return Err(TelemetryError::Io("side rx commit busy"));

    {
        auto& sides = st->sides.get_mut();
        if (side >= sides.size() || !sides[side]) return Err(TelemetryError::BadArg());
        sides[side]->opts.egress_enabled = enabled;
    }
    if (!enabled) {
        st->cancel_managed_refresh_side(side);
        // Reasserting an unchanged receive-only policy is not a side
        // lifecycle event. Preserve revocation for an actual transition.
        if (changed) {
            for (auto& [id, route] : st->reliable_return_routes) {
                (void)id;
                if (route.side == side && route.local_admission_token != 0) route.admission_cancelled = true;
            }
        }
    }
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (changed && st->latest_side() == side) {
        if (st->latest_service_seq < UINT32_MAX) {
            st->latest_service_seq += 1;
        } else {
            st->tx_policy_flags &= 1;
        }
        st->latest_turn_phase = 0;
        st->latest_turn_credit = 0;
        st->clear_canonical_turn_flags();
    }
#endif
    if (!enabled) st->retain_transmit([&](const TxQueued& queued) { return !queued_for_side(queued, side); });
    note_discovery_topology_change_locked(*st, now_ms);
    return Ok();
}

}  // namespace sedsnet::router
