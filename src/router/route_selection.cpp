// Port of src/router/route_selection.rs: route permission, control-RX
// draining and adaptive route selection.
#include "router.hpp"

#include <algorithm>

#include "memory_admission.hpp"
#include "message_meta.hpp"
#include "small_sort.hpp"

namespace sedsnet::router {

namespace {

// `cfg!(feature = "std")` / `cfg!(feature = "path-estimation")`.
#if SEDSNET_FEATURE_STD
constexpr bool STD_BUILD = true;
#else
constexpr bool STD_BUILD = false;
#endif
#if SEDSNET_FEATURE_PATH_ESTIMATION
constexpr bool PATH_ESTIMATION_BUILD = true;
#else
constexpr bool PATH_ESTIMATION_BUILD = false;
#endif

}  // namespace

std::span<const DataEndpoint> ScoringEndpoints::as_slice() const {
    if (const auto* borrowed = std::get_if<std::span<const DataEndpoint>>(&v)) return *borrowed;
    return std::get<EndpointList>(v).as_slice();
}

bool Router::route_allowed_locked(const RouterInner& st, std::optional<RouterSideId> src, std::optional<DataType> ty,
                                  RouterSideId dst) const {
    const auto& sides = st.sides.get();
    if (dst >= sides.size() || !sides[dst]) return false;
    const RouterSide& dst_side = *sides[dst];
    if (!dst_side.opts.egress_enabled) return false;
    if (src) {
        if (*src >= sides.size() || !sides[*src]) return false;
        if (!sides[*src]->opts.ingress_enabled) return false;
    }
    bool base_allowed;
    const auto& overrides = st.route_overrides.get();
    if (auto it = overrides.find(std::make_pair(src, dst)); it != overrides.end()) {
        base_allowed = it->second;
    } else {
        base_allowed = default_route_enabled(src, dst);
    }
    if (!base_allowed) return false;

    if (!ty) return true;
    if (has_typed_route_overrides_locked(st, src, *ty)) {
        const auto& typed = st.typed_route_overrides.get();
        auto it = typed.find(std::make_tuple(src, ty->as_u32(), dst));
        return it != typed.end() ? it->second : false;
    }
    return true;
}

bool Router::has_typed_route_overrides_locked(const RouterInner& st, std::optional<RouterSideId> src, DataType ty) {
    for (const auto& [key, enabled] : st.typed_route_overrides.get()) {
        (void)enabled;
        if (std::get<0>(key) == src && std::get<1>(key) == ty.as_u32()) return true;
    }
    return false;
}

ScoringEndpoints Router::preferred_scoring_endpoints(std::span<const DataEndpoint> eps, bool prefer_nonlocal) const {
    bool all_nonlocal = true;
    for (DataEndpoint ep : eps) {
        if (cfg.is_local_endpoint(ep)) {
            all_nonlocal = false;
            break;
        }
    }
    if (!prefer_nonlocal || all_nonlocal) return ScoringEndpoints{eps};
    EndpointList nonlocal;
    for (DataEndpoint ep : eps) {
        if (!cfg.is_local_endpoint(ep)) nonlocal.push(ep);
    }
    if (nonlocal.empty()) return ScoringEndpoints{eps};
    return ScoringEndpoints{std::move(nonlocal)};
}

// Take the next queued control item (receipts; discovery with local
// services). With `timeouts_at`, when there is none, also serve the pass's
// reliable timeouts under the same lock if nothing is pending (see
// `process_queue_pass_timeouts`), setting `timeouts_done`. `expire_at`: first
// expire abandoned chunk transfers at that time, under the same lock
// (`expire_side_chunks`).
Result<std::optional<RouterRxItem>> Router::pop_next_queued_control_rx_item_or_timeouts(
    std::optional<uint64_t> expire_at, std::optional<uint64_t> timeouts_at, bool& timeouts_done) const {
    if (isr_rx_queue) {
        std::optional<std::optional<RouterRxItem>> taken;
        {
            SEDS_TRY_ASSIGN(IsrRxQueueGuard isr_rx, isr_rx_queue->try_lock());
            std::optional<size_t> idx;
            size_t i = 0;
            for (const RouterRxItem& item : isr_rx->iter()) {
                if (queued_rx_item_is_control(item)) {
                    idx = i;
                    break;
                }
                ++i;
            }
            if (idx) taken = isr_rx->remove_pos(*idx);
        }
        if (taken) {
            if (expire_at) {
                auto st = state.lock();
                expire_side_chunks_locked(*st, *expire_at);
            }
            return std::move(*taken);
        }
    }

    auto st = state.lock();
    if (expire_at) expire_side_chunks_locked(*st, *expire_at);
    // The queue is in descending priority order and control items are in the
    // network-control band or above: a lower head means none exists.
    const uint8_t control_band =
        std::min(transport_priority(DataType::MANAGED_VARIABLE_VALUE), transport_priority(DataType::RELIABLE_ACK));
    std::optional<size_t> idx;
    const RouterRxItem* head = st->received_queue.iter().front();
    if (head != nullptr && head->priority >= control_band) {
        size_t i = 0;
        for (const RouterRxItem& item : st->received_queue.iter()) {
            if (queued_rx_item_is_control(item)) {
                idx = i;
                break;
            }
            ++i;
        }
    }
    if (idx) return st->received_queue.remove_pos(*idx);
    if (timeouts_at) {
        SEDS_TRY_ASSIGN(timeouts_done, idle_pass_timeouts_locked(*st, *timeouts_at));
    }
    return std::optional<RouterRxItem>();
}

// The pass's reliable timeout service when nothing is pending: only
// discovery route pruning remains. `false`: something is pending; run
// `process_queue_pass_timeouts`. Hosted builds also collect leased-write
// progress first, so they always take the full service.
Result<bool> Router::idle_pass_timeouts_locked(RouterInner& st, uint64_t now) const {
    if (STD_BUILD || !st.reliable_tx.empty() || !st.end_to_end_reliable_tx.empty()) return false;
    if (prune_discovery_routes_locked(st, now)) {
        note_discovery_topology_change_locked(st, now);
        SEDS_TRY(memory_admission::allow_drain(reconcile_end_to_end_reliable_destinations_locked(st)));
    }
    return true;
}

bool Router::queued_rx_item_is_control(const RouterRxItem& item) const {
    // The forwarding facade historically predrains only receipts. Other
    // ingress remains ordinary RX work, whose admission refusal must reach the
    // caller rather than be treated as background maintenance.
    if (!routing_config::local_services(cfg.role) && item.priority < transport_priority(DataType::RELIABLE_ACK)) {
        return false;
    }
    // Admission computes and retains the reserved service band once. Bulk
    // queues can contain hundreds of entries: do not reparse every packed
    // header just to rediscover that none is a control packet.
    if (item.priority < transport_priority(DataType::MANAGED_VARIABLE_VALUE)) return false;
    // Registered managed values keep their application type on the wire, but
    // their queued service class must match their transmission class.
    if (item.priority == transport_priority(DataType::MANAGED_VARIABLE_VALUE)) return true;
    std::optional<DataType> ty;
    if (const Packet* pkt = item.data.as_packet()) {
        ty = pkt->data_type();
    } else {
        const std::span<const uint8_t> bytes(*item.data.as_packed());
        if (bytes.size() <= 128) {
            auto frame = wire_format::peek_routing_frame_info_unchecked(bytes);
            if (frame.is_ok() && frame->ack_only()) return true;
        }
        ty = wire_format::scheduling_type(bytes);
    }
    if (!ty) return false;
    if (*ty == DataType::RELIABLE_ACK || *ty == DataType::RELIABLE_PARTIAL_ACK ||
        *ty == DataType::RELIABLE_PACKET_REQUEST) {
        return true;
    }
    return routing_config::local_services(cfg.role) && discovery::is_discovery_type(*ty);
}

Result<bool> Router::drain_queued_control_rx_before_tx(uint64_t start, uint32_t timeout_ms) const {
    bool done = false;
    return drain_queued_control_rx_or_timeouts(start, timeout_ms, std::nullopt, std::nullopt, done);
}

// `drain_queued_control_rx_before_tx`; with `timeouts_at`, a pass that finds
// no control item at all serves its idle reliable timeouts under the same
// lock (`timeouts_done`).
Result<bool> Router::drain_queued_control_rx_or_timeouts(uint64_t start, uint32_t timeout_ms,
                                                         std::optional<uint64_t> expire_at,
                                                         std::optional<uint64_t> timeouts_at,
                                                         bool& timeouts_done) const {
    bool did_any = false;
    while (true) {
        const std::optional<uint64_t> expire = std::exchange(expire_at, std::nullopt);
        const std::optional<uint64_t> timeouts = did_any ? std::nullopt : timeouts_at;
        SEDS_TRY_ASSIGN(std::optional<RouterRxItem> item,
                        pop_next_queued_control_rx_item_or_timeouts(expire, timeouts, timeouts_done));
        if (!item) break;
        SEDS_TRY(process_rx_queue_item(std::move(*item)));
        did_any = true;
        // Receipts precede retry exhaustion; discovery precedes routing. A
        // control burst still shares the caller's bounded deadline.
        if (timeout_ms != 0 && clock->now_ms() - start >= static_cast<uint64_t>(timeout_ms)) break;
    }
    return did_any;
}

std::vector<RouterSideId> Router::eligible_side_ids_locked(const RouterInner& st, std::optional<RouterSideId> src,
                                                           std::optional<DataType> ty,
                                                           bool restrict_link_local) const {
    std::vector<RouterSideId> out;
    const auto& sides = st.sides.get();
    for (RouterSideId side_id = 0; side_id < sides.size(); ++side_id) {
        if (!sides[side_id]) continue;
        if (restrict_link_local && !sides[side_id]->opts.link_local_enabled) continue;
        if (route_allowed_locked(st, src, ty, side_id)) out.push_back(side_id);
    }
    return out;
}

std::vector<RouterSideId> Router::apply_route_selection_locked(RouterInner& st, std::optional<RouterSideId> src,
                                                               std::vector<RouterSideId> sides,
                                                               RouteSelectionOrigin origin) const {
    if (sides.size() <= 1) return sides;

    std::optional<RouteSelectionMode> selection_mode;
    if (auto it = st.source_route_modes.find(src); it != st.source_route_modes.end()) selection_mode = it->second;
    if (!selection_mode && origin.discovered) {
        return apply_adaptive_discovery_selection_locked(st, std::move(sides), *origin.discovered);
    }

    auto weight_of = [&](RouterSideId side) -> uint64_t {
        auto it = st.route_weights.find(std::make_pair(src, side));
        return static_cast<uint64_t>(it != st.route_weights.end() ? it->second : 1);
    };
    switch (selection_mode.value_or(RouteSelectionMode::Fanout)) {
        case RouteSelectionMode::Fanout:
            return sides;
        case RouteSelectionMode::Weighted: {
            small_sort::sort(std::span<RouterSideId>(sides));
            uint64_t total_weight = 0;
            for (RouterSideId side : sides) total_weight += weight_of(side);
            if (total_weight == 0) return {};
            uint64_t& cursor = st.route_selection_cursors[src];
            const uint64_t pick = cursor % total_weight;
            cursor = cursor + 1;
            uint64_t remaining = pick;
            for (RouterSideId side : sides) {
                const uint64_t weight = weight_of(side);
                if (remaining < weight) return {side};
                remaining -= weight;
            }
            return {};
        }
        case RouteSelectionMode::Failover: {
            // Only the minimum survives. Preserve the exact priority/ID key
            // and the existing Vec allocation without sorting losers. With
            // `path-estimation`, a side judged down yields to a live one
            // before its lease expires.
            auto priority = [&](RouterSideId side) {
                auto it = st.route_priorities.find(std::make_pair(src, side));
                return std::make_pair(it != st.route_priorities.end() ? it->second : 0u, side);
            };
#if SEDSNET_FEATURE_PATH_ESTIMATION
            const uint64_t now_ms = clock->now_ms();
            auto key = [&](RouterSideId side) {
                auto it = st.adaptive_route_stats.find(side);
                const bool down = it != st.adaptive_route_stats.end() && it->second.health(now_ms) == LinkHealth::Down;
                return std::make_pair(down, priority(side));
            };
#else
            auto key = [&](RouterSideId side) { return priority(side); };
#endif
            // `min_by_key` keeps the first minimum.
            RouterSideId best = sides[0];
            auto best_key = key(best);
            for (size_t i = 1; i < sides.size(); ++i) {
                auto k = key(sides[i]);
                if (k < best_key) {
                    best = sides[i];
                    best_key = k;
                }
            }
            sides[0] = best;
            sides.resize(1);
            return sides;
        }
    }
    return sides;
}

// Earliest-expected-delivery path scheduling among redundant discovered
// paths. Each side's cost is when this frame would arrive over it: its
// modelled backlog drains, the frame serializes at the side's rate and then
// propagates for the side's one-way latency (plus a loss penalty). Because
// backlogs only grow as frames are assigned, consecutive frames get
// non-decreasing arrival estimates: a burst fills the fast path first and
// spills to a slow path only the frames that arrive no later over it, so an
// in-order consumer is not stalled behind the slow path.
//
// Urgent traffic goes on every live path, fastest first. A suspect side (a
// chatty peer gone quiet, or hop retransmit timeouts) keeps its traffic but
// each frame is also offered on the best healthy side; a down side gets one
// probe copy per interval until RX proves it back. Ordered types keep one
// path and move only once the old path has no frame in flight, so the
// receiver's per-link ordering stays global.
std::vector<RouterSideId> Router::apply_adaptive_discovery_selection_locked(RouterInner& st,
                                                                            std::vector<RouterSideId> sides,
                                                                            FrameHint hint) const {
    using Row = std::tuple<uint64_t, RouterSideId, LinkHealth>;
    const uint64_t now_ms = clock->now_ms();
    const uint64_t bytes = hint.bytes();
    // One row per candidate (beyond the first few, sides are ignored):
    // (expected arrival, side, health). Frames refused by a full driver wait
    // in the router pinned to their side and add to its backlog.
    std::array<Row, MAX_SCHEDULED_SIDES> rows;
    rows.fill(Row{UINT64_MAX, SIZE_MAX, LinkHealth::Down});
    const size_t count = std::min(sides.size(), MAX_SCHEDULED_SIDES);
    std::array<uint64_t, MAX_SCHEDULED_SIDES> pinned{};
    // Embedded builds without `path-estimation` model the driver backlog
    // only (no queue scan per scheduled frame). The scan is bounded: under
    // deep saturation the pinned backlog is a lower bound, which is enough to
    // steer new frames elsewhere.
#if SEDSNET_FEATURE_PATH_ESTIMATION
    {
        size_t scanned = 0;
        for (const TxQueued& queued : st.transmit_queue.iter()) {
            if (scanned >= MAX_PINNED_SCAN) break;
            ++scanned;
            if (const RouterTxItem::ToSide* to_side = queued.item.as_to_side()) {
                for (size_t index = 0; index < count; ++index) {
                    if (sides[index] == to_side->dst) {
                        pinned[index] += FrameHint::wire_bytes(to_side->data);
                        break;
                    }
                }
            }
        }
    }
#endif
    std::optional<RouterSideId> probe;
    for (size_t index = 0; index < count; ++index) {
        const RouterSideId side = sides[index];
        auto it = st.adaptive_route_stats.find(side);
        if (it != st.adaptive_route_stats.end()) {
            AdaptiveRouteStats& stats = it->second;
            const LinkHealth health = stats.health(now_ms);
            if (health == LinkHealth::Down && !probe && stats.take_probe(now_ms)) probe = side;
            const uint64_t cost = stats.expected_arrival_us(bytes, pinned[index], now_ms);
            rows[index] = Row{cost, side, health};
        } else {
            rows[index] = Row{sat_mul_u64(now_ms, 1'000), side, LinkHealth::Healthy};
        }
    }
    // Fastest first (insertion sort: a handful of rows).
    for (size_t i = 1; i < count; ++i) {
        size_t j = i;
        while (j > 0 && std::make_pair(std::get<0>(rows[j]), std::get<1>(rows[j])) <
                            std::make_pair(std::get<0>(rows[j - 1]), std::get<1>(rows[j - 1]))) {
            std::swap(rows[j], rows[j - 1]);
            j -= 1;
        }
    }
    const std::span<const Row> view(rows.data(), count);
    sides.clear();
    auto live = [](const Row& row) { return std::get<2>(row) != LinkHealth::Down; };
    if (hint.urgent()) {
        // Every path, live ones fastest first: a path judged down may only be
        // idle, and an urgent frame must never depend on that.
#if SEDSNET_FEATURE_PATH_ESTIMATION
        for (const Row& row : view) {
            if (live(row)) sides.push_back(std::get<1>(row));
        }
#endif
        for (const Row& row : view) {
            if (!PATH_ESTIMATION_BUILD || !live(row)) sides.push_back(std::get<1>(row));
        }
        return sides;
    }
#if !SEDSNET_FEATURE_PATH_ESTIMATION
    // Without estimation every side is live: the fastest.
    (void)probe;
    (void)live;
    sides.push_back(std::get<1>(view[0]));
#else
    {
        const Row* best = nullptr;
        for (const Row& row : view) {
            if (live(row)) {
                best = &row;
                break;
            }
        }
        if (best == nullptr) {
            // Every path looks down: keep the frame moving on the fastest.
            sides.push_back(std::get<1>(view[0]));
            return sides;
        }
        const std::optional<DataType> ordered = hint.ordered();
        const RouterSideId chosen =
            ordered ? sticky_ordered_path_locked(st, *ordered, std::get<1>(*best), view, now_ms) : std::get<1>(*best);
        sides.push_back(chosen);
        std::optional<LinkHealth> chosen_health;
        for (const Row& row : view) {
            if (std::get<1>(row) == chosen) {
                chosen_health = std::get<2>(row);
                break;
            }
        }
        // The backup is the best healthy other path, else the best other live
        // one: a path whose peer is merely quiet looks suspect too, and it
        // still beats leaving the frame on a failing path alone. A backup path
        // already backlogged is not loaded further: a quiet (idle) chosen path
        // is usually fine, and copies there would only delay the backup
        // path's own frames.
        if (chosen_health != LinkHealth::Healthy) {
            const Row* backup = nullptr;
            for (const Row& row : view) {
                if (std::get<2>(row) == LinkHealth::Healthy) {
                    backup = &row;
                    break;
                }
            }
            if (backup == nullptr) {
                for (const Row& row : view) {
                    if (std::get<1>(row) != chosen && live(row)) {
                        backup = &row;
                        break;
                    }
                }
            }
            if (backup != nullptr && std::get<1>(*backup) != chosen) {
                auto it = st.adaptive_route_stats.find(std::get<1>(*backup));
                if (it == st.adaptive_route_stats.end() || it->second.backlog_us(now_ms) <= MAX_BACKUP_BACKLOG_US) {
                    sides.push_back(std::get<1>(*backup));
                }
            }
        }
        if (probe && !ordered) sides.push_back(*probe);
    }
#endif
    return sides;
}

#if SEDSNET_FEATURE_PATH_ESTIMATION
// The path an Ordered type keeps: its current one while that is live and the
// stream has frames in flight on it; otherwise `best`.
RouterSideId Router::sticky_ordered_path_locked(RouterInner& st, DataType ty, RouterSideId best,
                                                std::span<const std::tuple<uint64_t, RouterSideId, LinkHealth>> rows,
                                                uint64_t now_ms) const {
    std::optional<RouterSideId> current;
    if (auto it = st.ordered_paths.find(ty.as_u32()); it != st.ordered_paths.end()) current = it->second;
    if (current && *current != best) {
        const std::tuple<uint64_t, RouterSideId, LinkHealth>* row = nullptr;
        for (const auto& r : rows) {
            if (std::get<1>(r) == *current) {
                row = &r;
                break;
            }
        }
        if (row != nullptr) {
            const bool live = std::get<2>(*row) != LinkHealth::Down;
            bool in_flight = false;
            if (auto it = st.reliable_tx.find(reliable_key(*current, ty)); it != st.reliable_tx.end()) {
                in_flight = !it->second.sent.empty();
            }
            if (!in_flight) {
                auto it = st.adaptive_route_stats.find(*current);
                in_flight = it != st.adaptive_route_stats.end() && it->second.in_flight(now_ms);
            }
            if (live && in_flight) return *current;
        }
    }
    if (current != best) st.ordered_paths.insert_or_assign(ty.as_u32(), best);
    return best;
}
#endif

void Router::record_side_tx_sample(RouterSideId side, size_t bytes, uint64_t started_ms, uint64_t ended_ms) const {
    auto st = state.lock();
    st->adaptive_route_stats[side].probe_sample(bytes, sat_sub_u64(ended_ms, started_ms), ended_ms);
}

void Router::record_side_tx_sample_locked(RouterInner& st, RouterSideId side, size_t bytes, uint64_t started_ms,
                                          uint64_t ended_ms) {
    st.adaptive_route_stats[side].observe(bytes, sat_sub_u64(ended_ms, started_ms), ended_ms);
}

// Seed adaptive route selection with a transport-measured link probe.
//
// Call this after a side-specific bring-up probe, or whenever the transport
// already knows the duration for a frame. The router does not emit synthetic
// probe frames by itself.
Result<void> Router::note_side_link_probe_sample(RouterSideId side, size_t bytes, uint64_t duration_ms) const {
    {
        auto st = state.lock();
        if (side_ref(*st, side).is_err()) return Err(TelemetryError::BadArg());
    }
    const uint64_t ended_ms = clock->now_ms();
    record_side_tx_sample(side, bytes, sat_sub_u64(ended_ms, duration_ms), ended_ms);
    return Ok();
}

// Declare a side's link: its serialization rate in bytes per second and its
// one-way latency in microseconds. Either may be zero to leave it to
// learning. Path scheduling uses these until measurement refines them (with
// `path-estimation`, refusal-clocked drain can lower a declared rate and hop
// ACK and time-sync round trips refine the latency).
Result<void> Router::set_side_link_estimate(RouterSideId side, uint64_t rate_bps, uint32_t latency_us) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (side_ref(*st, side).is_err()) return Err(TelemetryError::BadArg());
    st->adaptive_route_stats[side].configure(rate_bps, latency_us, now_ms);
    return Ok();
}

Result<size_t> Router::router_item_wire_len(const RouterItem& data) {
    if (const Packet* pkt = data.as_packet()) return wire_format::packet_wire_size(*pkt);
    return data.as_packed()->len();
}

// Extract the logical packet ID targeted by an end-to-end reliable ACK item.
//
// Router TX and replay queues can carry either decoded `Packet` values or
// packed frames. This helper normalizes both forms so ACK-routing code can
// reason about them uniformly.
//
// Only router-generated end-to-end `ReliableAck` packets qualify here.
// Ordinary application traffic and hop-level reliable control frames return
// `Ok(None)`.
Result<std::optional<uint64_t>> Router::reliable_control_target_packet_id(const RouterItem& data) {
    if (const Packet* pkt = data.as_packet()) {
        if (!is_end_to_end_ack_packet(*pkt)) return std::optional<uint64_t>();
        SEDS_TRY_ASSIGN(const uint64_t id, decode_end_to_end_reliable_ack(pkt->payload()));
        return std::optional<uint64_t>(id);
    }
    const std::span<const uint8_t> bytes(*data.as_packed());
    {
        auto frame = wire_format::peek_routing_frame_info_unchecked(bytes);
        if (frame.is_ok() && (frame->envelope.ty != DataType::RELIABLE_ACK || frame->ack_only())) {
            return std::optional<uint64_t>();
        }
    }
    SEDS_TRY_ASSIGN(const Packet pkt, wire_format::unpack_packet(bytes));
    if (!is_end_to_end_ack_packet(pkt)) return std::optional<uint64_t>();
    SEDS_TRY_ASSIGN(const uint64_t id, decode_end_to_end_reliable_ack(pkt.payload()));
    return std::optional<uint64_t>(id);
}

}  // namespace sedsnet::router
