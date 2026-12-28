// Port of src/router/side_stats.rs: adaptive route statistics and per-side
// runtime counters.
#include "router.hpp"

#include <algorithm>

#include "wide_div.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_PATH_ESTIMATION
/// The loss estimate at `now_ms`, decayed since its last evidence.
uint16_t PathEstimate::loss_at(uint64_t now_ms) const {
    const uint64_t halvings = sat_sub_u64(now_ms, loss_at_ms) / LOSS_HALF_LIFE_MS;
    return static_cast<uint16_t>(loss >> std::min<uint64_t>(halvings, 15));
}
#endif

/// `bytes * 1000 / ms` (saturating at u64::MAX), the rate of `bytes` sent
/// over `ms` milliseconds. 64-bit division unless the scaled count
/// overflows u64, which takes the shared wide division.
uint64_t bytes_per_second(uint64_t bytes, uint64_t ms) {
    if (bytes <= UINT64_MAX / 1000) {
        return (bytes * 1000) / ms;
    }
    // u128::from(bytes) * 1000, split into high and low words.
    const uint64_t lo_part = (bytes & 0xFFFF'FFFFu) * 1000;
    const uint64_t hi_part = (bytes >> 32) * 1000;
    const uint64_t lo = lo_part + (hi_part << 32);
    const uint64_t carry = lo < lo_part ? 1 : 0;
    const uint64_t hi = (hi_part >> 32) + carry;
    const auto q = wide_div::div_wide(hi, lo, ms);
    return q ? q->first : UINT64_MAX;
}

/// A completed handoff of `bytes` whose handler call took `duration_ms`.
void AdaptiveRouteStats::observe(size_t bytes_in, uint64_t duration_ms, uint64_t now_ms) {
    const uint64_t bytes = static_cast<uint64_t>(bytes_in);
    // A call shorter than the clock tick only bounds the rate from below (a
    // queueing driver): it seeds an unknown link for the stats and nothing
    // more, so embedded builds skip that per-frame division.
    const uint8_t source = duration_ms >= 2 ? 2 : 1;
#if SEDSNET_FEATURE_STD
    constexpr bool kStd = true;
#else
    constexpr bool kStd = false;
#endif
    if (source >= rate_source && (source == 2 || kStd)) {
        rate_sample(bytes_per_second(bytes, std::max<uint64_t>(duration_ms, 1)), now_ms, source);
    }
    last_observed_ms = now_ms;
    sample_count = sample_count == UINT32_MAX ? UINT32_MAX : sample_count + 1;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    {
        PathEstimate& e = est;
        e.accepted_since_refusal = sat_add_u64(e.accepted_since_refusal, bytes);
        const uint16_t size = static_cast<uint16_t>(std::min<uint64_t>(bytes, UINT16_MAX));
        e.frame_bytes = e.frame_bytes == 0
                            ? size
                            : static_cast<uint16_t>((static_cast<uint32_t>(e.frame_bytes) * 7 + static_cast<uint32_t>(size)) / 8);
    }
#endif
    // A rate known only as a non-blocking call's lower bound models no
    // backlog: it would be about one clock tick per frame, all noise.
    if (rate_source >= 2) {
        queue_bytes(bytes, now_ms);
    }
    if (window_started_ms == 0 || sat_sub_u64(now_ms, window_started_ms) > 1'000) {
        // Peak usage is taken once per window, not per frame.
        peak_usage_bps = std::max(peak_usage_bps, current_usage_bps(now_ms));
        window_started_ms = now_ms;
        window_bytes = 0;
    }
    const uint32_t add = static_cast<uint32_t>(std::min<uint64_t>(bytes, UINT32_MAX));
    window_bytes = add > UINT32_MAX - window_bytes ? UINT32_MAX : window_bytes + add;
}

void AdaptiveRouteStats::rate_sample(uint64_t sample_bps, uint64_t now_ms, uint8_t source) {
    const uint64_t current = estimated_bandwidth_bps;
    // A better-sourced sample replaces the estimate; same-source samples are
    // smoothed, rising faster than falling (each term is divided first).
    if (current == 0 || source > rate_source) {
        estimated_bandwidth_bps = sample_bps;
    } else if (sample_bps >= current) {
        estimated_bandwidth_bps = current / 8 * 3 + sample_bps / 8 * 5;
    } else {
        estimated_bandwidth_bps = current / 8 * 7 + sample_bps / 8;
    }
    rate_source = std::max(rate_source, source);
    peak_bandwidth_bps = std::max(peak_bandwidth_bps, sample_bps);
    if (sample_bps > 0 && sample_bps <= CONTROL_SLOW_LINK_CAPACITY_BPS) {
        last_slow_observed_ms = now_ms;
    }
}

/// A transport-measured probe (`note_side_link_probe_sample`).
void AdaptiveRouteStats::probe_sample(size_t bytes, uint64_t duration_ms, uint64_t now_ms) {
    const uint64_t sample = bytes_per_second(static_cast<uint64_t>(bytes), std::max<uint64_t>(duration_ms, 1));
    rate_sample(sample, now_ms, 2);
    last_observed_ms = now_ms;
    sample_count = sample_count == UINT32_MAX ? UINT32_MAX : sample_count + 1;
}

/// Application-declared link estimate; zero leaves a field to learning.
void AdaptiveRouteStats::configure(uint64_t rate_bps, uint32_t latency, uint64_t now_ms) {
    if (rate_bps != 0) {
        rate_source = 0;
        rate_sample(rate_bps, now_ms, 3);
        sample_count = std::max<uint32_t>(sample_count, 1);
        last_observed_ms = now_ms;
    }
    if (latency != 0) {
        latency_us = latency;
#if SEDSNET_FEATURE_PATH_ESTIMATION
        est.latency_window_min = latency;
        est.latency_window_ms = now_ms;
        est.latency_samples = std::max<uint32_t>(est.latency_samples, 1);
#endif
    }
}

// Model arithmetic wraps rather than saturates (upstream): every operand is a
// millisecond clock times 1000 or a frame-sized byte count.
void AdaptiveRouteStats::queue_bytes(uint64_t bytes, uint64_t now_ms) {
    const uint64_t now_us = now_ms * 1'000;
    const uint64_t ser = serialization_us(bytes);
    free_at_us = std::min(std::max(free_at_us, now_us) + ser, now_us + MAX_BACKLOG_US);
}

uint64_t AdaptiveRouteStats::serialization_us(uint64_t bytes) const {
    const uint64_t rate = estimated_bandwidth_bps;
    if (rate == 0) return 0;
    return (bytes * 1'000'000) / rate;
}

#if SEDSNET_FEATURE_PATH_ESTIMATION
/// The side refused a frame: its driver queue is full. While refusals keep
/// coming the driver is never idle, so the bytes it accepted over a window
/// of them is its real drain rate.
void AdaptiveRouteStats::note_refusal(uint64_t now_ms) {
    PathEstimate& e = est;
    uint64_t sample = 0;
    if (e.last_refusal_ms == 0 || sat_sub_u64(now_ms, e.last_refusal_ms) > REFUSAL_CLOCK_MS) {
        // A new saturation episode.
        e.refusal_window_ms = now_ms;
        e.accepted_since_refusal = 0;
    } else {
        const uint64_t window = sat_sub_u64(now_ms, e.refusal_window_ms);
        if (window >= REFUSAL_WINDOW_MS) {
            sample = bytes_per_second(e.accepted_since_refusal, window);
            e.refusal_window_ms = now_ms;
            e.accepted_since_refusal = 0;
        }
    }
    e.last_refusal_ms = now_ms;
    const uint64_t frame = static_cast<uint64_t>(std::max<uint16_t>(e.frame_bytes, 16));
    // A window's accepted bytes can only under-read the drain rate: it never
    // lowers a declared rate and, below the estimate, moves it slowly.
    if (sample > 0 && rate_source < 3) {
        const uint64_t current = estimated_bandwidth_bps;
        if (current == 0 || rate_source < 2) {
            estimated_bandwidth_bps = sample;
        } else if (sample >= current) {
            estimated_bandwidth_bps = current / 8 * 3 + sample / 8 * 5;
        } else {
            estimated_bandwidth_bps = current / 8 * 7 + sample / 8;
        }
        rate_source = 2;
    }
    // Full now: at least one more frame's wait.
    const uint64_t now_us = sat_mul_u64(now_ms, 1'000);
    free_at_us = std::max(free_at_us, sat_add_u64(now_us, serialization_us(frame)));
}

/// A round trip over this side (hop ACK, time sync, receipt), us, at
/// `now_ms`; the estimate is the minimum over the current and previous
/// window.
void AdaptiveRouteStats::note_round_trip(uint64_t rtt_us, uint64_t now_ms) {
    const uint32_t sample = static_cast<uint32_t>(std::clamp<uint64_t>(rtt_us / 2, 1, UINT32_MAX));
    PathEstimate& e = est;
    if (e.latency_samples == 0) {
        e.latency_window_min = sample;
        e.latency_window_ms = now_ms;
        latency_us = sample;
    } else {
        if (sat_sub_u64(now_ms, e.latency_window_ms) >= LATENCY_WINDOW_MS) {
            // The finished window's minimum becomes the floor of the next.
            latency_us = e.latency_window_min;
            e.latency_window_min = sample;
            e.latency_window_ms = now_ms;
        } else {
            e.latency_window_min = std::min(e.latency_window_min, sample);
        }
        latency_us = std::min(latency_us, e.latency_window_min);
    }
    e.latency_samples = e.latency_samples == UINT32_MAX ? UINT32_MAX : e.latency_samples + 1;
    e.hop_timeouts = 0;
    e.loss = e.loss_at(now_ms);
    e.loss = static_cast<uint16_t>(e.loss - e.loss / 16);
    e.loss_at_ms = now_ms;
}

/// A hop retransmit timeout on this side. While modelled frames are still
/// draining it is queueing, not loss.
void AdaptiveRouteStats::note_hop_loss(uint64_t now_ms) {
    if (in_flight(now_ms)) {
        return;
    }
    PathEstimate& e = est;
    e.loss = e.loss_at(now_ms);
    e.loss = static_cast<uint16_t>(e.loss + (1024 - e.loss) / 16);
    e.loss_at_ms = now_ms;
    e.hop_timeouts = e.hop_timeouts == UINT8_MAX ? UINT8_MAX : static_cast<uint8_t>(e.hop_timeouts + 1);
}

/// A frame received from a known peer on this side.
void AdaptiveRouteStats::note_rx(uint64_t now_ms) {
    if (est.last_rx_ms != 0) {
        if (health(now_ms) == LinkHealth::Down) {
            // Back from down: keep a backup copy elsewhere for a while.
            est.recovering_until_ms = sat_add_u64(now_ms, RECOVERY_HOLD_MS);
        }
        PathEstimate& e = est;
        const uint64_t gap = sat_sub_u64(now_ms, e.last_rx_ms);
        if (e.rx_gap_ms == 0) {
            e.rx_gap_ms = static_cast<uint32_t>(std::clamp<uint64_t>(gap, 1, 60'000));
        } else {
            // One outage must not make the link look quiet.
            const uint32_t g = static_cast<uint32_t>(std::min<uint64_t>(gap, 2 * static_cast<uint64_t>(e.rx_gap_ms) + 50));
            e.rx_gap_ms = std::max<uint32_t>((e.rx_gap_ms * 7 + g) / 8, 1);
        }
    }
    est.last_rx_ms = now_ms;
}
#endif

#if !SEDSNET_FEATURE_PATH_ESTIMATION
LinkHealth AdaptiveRouteStats::health(uint64_t) const { return LinkHealth::Healthy; }
#else
LinkHealth AdaptiveRouteStats::health(uint64_t now_ms) const {
    const PathEstimate& e = est;
    const uint64_t quiet = sat_sub_u64(now_ms, e.last_rx_ms);
    const bool chatty = e.last_rx_ms != 0 && e.rx_gap_ms != 0 && e.rx_gap_ms < CHATTY_GAP_MS;
    const uint64_t gap = static_cast<uint64_t>(e.rx_gap_ms);
    if (chatty && quiet > std::max(DOWN_GAPS * gap, DOWN_MIN_MS)) {
        return LinkHealth::Down;
    }
    if ((chatty && quiet > std::max(SUSPECT_GAPS * gap, SUSPECT_MIN_MS)) || e.hop_timeouts >= SUSPECT_HOP_TIMEOUTS ||
        now_ms < e.recovering_until_ms) {
        return LinkHealth::Suspect;
    }
    return LinkHealth::Healthy;
}

/// When a `bytes` frame handed over now finishes serializing, ms: after the
/// modelled backlog (bounded to `MAX_DEPARTURE_WAIT_MS`).
uint64_t AdaptiveRouteStats::departure_ms(uint64_t bytes, uint64_t now_ms) const {
    const uint64_t now_us = now_ms * 1'000;
    const uint64_t done_us = std::max(free_at_us, now_us) + serialization_us(bytes);
    return now_ms + std::min<uint64_t>((done_us - now_us) / 1'000, MAX_DEPARTURE_WAIT_MS);
}

/// How long frames already handed to the side take to serialize, us.
uint64_t AdaptiveRouteStats::backlog_us(uint64_t now_ms) const {
    return sat_sub_u64(free_at_us, sat_mul_u64(now_ms, 1'000));
}

/// Frames handed to the side may still be on their way.
bool AdaptiveRouteStats::in_flight(uint64_t now_ms) const {
    return sat_add_u64(free_at_us, static_cast<uint64_t>(latency_us)) > sat_mul_u64(now_ms, 1'000);
}
#endif

#if SEDSNET_FEATURE_PATH_ESTIMATION
/// `true` once per probe interval for a down link.
bool AdaptiveRouteStats::take_probe(uint64_t now_ms) {
    if (sat_sub_u64(now_ms, est.last_probe_ms) >= DOWN_PROBE_INTERVAL_MS) {
        est.last_probe_ms = now_ms;
        return true;
    }
    return false;
}
#else
bool AdaptiveRouteStats::take_probe(uint64_t) { return false; }
#endif

uint16_t AdaptiveRouteStats::loss(uint64_t now_ms) const {
#if SEDSNET_FEATURE_PATH_ESTIMATION
    return est.loss_at(now_ms);
#else
    (void)now_ms;
    return 0;
#endif
}

/// Expected delivery of a `bytes` frame handed over now, us since the
/// clock's epoch (wrapping arithmetic, as upstream).
uint64_t AdaptiveRouteStats::expected_arrival_us(uint64_t bytes, uint64_t pinned, uint64_t now_ms) const {
    const uint64_t now_us = now_ms * 1'000;
    const uint64_t eta = std::max(free_at_us, now_us) + serialization_us(bytes + pinned) + static_cast<uint64_t>(latency_us);
    return eta + ((static_cast<uint64_t>(loss(now_ms)) * 1'000'000) >> 10);
}

uint64_t AdaptiveRouteStats::current_usage_bps(uint64_t now_ms) const {
    if (window_started_ms == 0) {
        return 0;
    }
    const uint64_t elapsed_ms = std::max<uint64_t>(sat_sub_u64(now_ms, window_started_ms), 1);
    return bytes_per_second(static_cast<uint64_t>(window_bytes), elapsed_ms);
}

diagnostics::AdaptiveLinkStats AdaptiveRouteStats::snapshot(uint64_t now_ms, bool auto_balancing_enabled) const {
    const uint64_t current_usage = current_usage_bps(now_ms);
    const uint64_t estimated_capacity_bps = std::max<uint64_t>(estimated_bandwidth_bps, 1);
    const uint64_t peak_capacity_bps = std::max(peak_bandwidth_bps, estimated_capacity_bps);
    const uint64_t available_headroom_bps = sat_sub_u64(estimated_capacity_bps, current_usage);
#if SEDSNET_FEATURE_PATH_ESTIMATION
    const uint64_t latency_samples = static_cast<uint64_t>(est.latency_samples);
    const uint64_t rx_gap_ms = static_cast<uint64_t>(est.rx_gap_ms);
    const uint64_t last_rx_ms = est.last_rx_ms;
#else
    const uint64_t latency_samples = latency_us != 0 ? 1 : 0;
    const uint64_t rx_gap_ms = 0;
    const uint64_t last_rx_ms = 0;
#endif
    diagnostics::AdaptiveLinkStats out;
    out.auto_balancing_enabled = auto_balancing_enabled;
    out.estimated_capacity_bps = estimated_capacity_bps;
    out.peak_capacity_bps = peak_capacity_bps;
    out.current_usage_bps = current_usage;
    out.peak_usage_bps = std::max(peak_usage_bps, current_usage);
    out.available_headroom_bps = available_headroom_bps;
    out.effective_weight = std::max<uint64_t>(available_headroom_bps, 1);
    out.last_observed_ms = last_observed_ms;
    out.sample_count = static_cast<uint64_t>(sample_count);
    out.capacity_source = rate_source;
    out.latency_us = static_cast<uint64_t>(latency_us);
    out.latency_samples = latency_samples;
    out.loss_per_1024 = loss(now_ms);
    out.backlog_us = sat_sub_u64(free_at_us, sat_mul_u64(now_ms, 1'000));
    out.rx_gap_ms = rx_gap_ms;
    out.last_rx_ms = last_rx_ms;
    switch (health(now_ms)) {
        case LinkHealth::Healthy: out.health = "healthy"; break;
        case LinkHealth::Suspect: out.health = "suspect"; break;
        case LinkHealth::Down: out.health = "down"; break;
    }
    return out;
}

#if SEDSNET_FEATURE_STD
/// One round trip to the board `dest` over `side`.
void Router::note_destination_round_trip_locked(RouterInner& st, uint64_t dest, std::optional<std::string_view> sender,
                                                RouterSideId side, uint64_t rtt_us, uint64_t now_ms,
                                                std::string_view source) {
    const auto key = std::make_pair(dest, side);
    if (st.destination_paths.find(key) == st.destination_paths.end() &&
        st.destination_paths.size() >= MAX_DESTINATION_PATHS) {
        // `min_by_key` keeps the first minimum in iteration order.
        auto oldest = st.destination_paths.end();
        for (auto it = st.destination_paths.begin(); it != st.destination_paths.end(); ++it) {
            if (oldest == st.destination_paths.end() || it->second.last_sample_ms < oldest->second.last_sample_ms) {
                oldest = it;
            }
        }
        if (oldest != st.destination_paths.end()) {
            st.destination_paths.erase(oldest);
        }
    }
    DestinationPathState& row = st.destination_paths[key];
    const uint32_t sample = static_cast<uint32_t>(std::min<uint64_t>(rtt_us / 2, UINT32_MAX));
    if (row.samples == 0 || sample <= row.latency_us) {
        row.latency_us = row.samples == 0
                             ? sample
                             : static_cast<uint32_t>((static_cast<uint64_t>(row.latency_us) + static_cast<uint64_t>(sample)) / 2);
    } else {
        row.latency_us = row.latency_us + (sample - row.latency_us) / 16;
    }
    row.samples = row.samples == UINT32_MAX ? UINT32_MAX : row.samples + 1;
    row.last_sample_ms = now_ms;
    // `&'static str`: callers pass string literals ("receipt", "timesync").
    row.source = source.data();
    if (!row.sender.has_value() && sender.has_value()) {
        row.sender = std::string(*sender);
    }
}

/// Per-board path estimates: for each board heard from through receipts or
/// time sync, its one-way latency over each first-hop side, with that
/// side's capacity estimate.
std::vector<diagnostics::DestinationPathStats> Router::export_destination_paths() const {
    auto st = state.lock();
    std::vector<diagnostics::DestinationPathStats> out;
    out.reserve(st->destination_paths.size());
    for (const auto& [key, row] : st->destination_paths) {
        const auto [destination, side_id] = key;
        diagnostics::DestinationPathStats item;
        item.destination = destination;
        item.sender_id = row.sender;
        item.side_id = side_id;
        const auto& sides = st->sides.get();
        if (side_id < sides.size() && sides[side_id].has_value()) {
            item.side_name = sides[side_id]->name.to_string();
        }
        item.latency_us = static_cast<uint64_t>(row.latency_us);
        item.samples = static_cast<uint64_t>(row.samples);
        item.last_sample_ms = row.last_sample_ms;
        auto stats = st->adaptive_route_stats.find(side_id);
        item.first_hop_capacity_bps = stats == st->adaptive_route_stats.end() ? 0 : stats->second.estimated_bandwidth_bps;
        item.source = row.source;
        out.push_back(std::move(item));
    }
    return out;
}
#endif

type_stats::TypeRuntimeStatsInner& SideRuntimeStatsInner::type_stats_mut(DataType ty) {
    return data_types[ty.as_u32()];
}

void SideRuntimeStatsInner::note_tx(DataType ty, size_t bytes, bool relayed, size_t retries) {
    tx_packets = sat_add_u64(tx_packets, 1);
    tx_bytes = sat_add_u64(tx_bytes, static_cast<uint64_t>(bytes));
    tx_retries = sat_add_u64(tx_retries, static_cast<uint64_t>(retries));
    total_handler_retries = sat_add_u64(total_handler_retries, static_cast<uint64_t>(retries));
    if (relayed) {
        relayed_tx_packets = sat_add_u64(relayed_tx_packets, 1);
        relayed_tx_bytes = sat_add_u64(relayed_tx_bytes, static_cast<uint64_t>(bytes));
    }
    type_stats_mut(ty).tx(static_cast<uint64_t>(bytes), relayed, static_cast<uint64_t>(retries));
}

void SideRuntimeStatsInner::note_rx(DataType ty, size_t bytes, bool relayed) {
    rx_packets = sat_add_u64(rx_packets, 1);
    rx_bytes = sat_add_u64(rx_bytes, static_cast<uint64_t>(bytes));
    if (relayed) {
        relayed_rx_packets = sat_add_u64(relayed_rx_packets, 1);
        relayed_rx_bytes = sat_add_u64(relayed_rx_bytes, static_cast<uint64_t>(bytes));
    }
    type_stats_mut(ty).rx(static_cast<uint64_t>(bytes), relayed);
}

void SideRuntimeStatsInner::note_local_delivery(DataType ty) {
    local_delivery_packets = sat_add_u64(local_delivery_packets, 1);
    type_stats_mut(ty).rx(0, false);
}

void SideRuntimeStatsInner::note_local_handler_failure(DataType ty, size_t retries) {
    local_handler_failures = sat_add_u64(local_handler_failures, 1);
    total_handler_retries = sat_add_u64(total_handler_retries, static_cast<uint64_t>(retries));
    type_stats_mut(ty).failure(0);
}

void SideRuntimeStatsInner::note_tx_failure(DataType ty, size_t retries) {
    tx_handler_failures = sat_add_u64(tx_handler_failures, 1);
    total_handler_retries = sat_add_u64(total_handler_retries, static_cast<uint64_t>(retries));
    tx_retries = sat_add_u64(tx_retries, static_cast<uint64_t>(retries));
    type_stats_mut(ty).failure(static_cast<uint64_t>(retries));
}

void SideRuntimeStatsInner::note_side_transport_full(size_t raw_bytes, size_t wire_bytes) {
    side_transport_full_frames = sat_add_u64(side_transport_full_frames, 1);
    note_side_transport_bytes(raw_bytes, wire_bytes);
}

void SideRuntimeStatsInner::note_side_transport_compact(size_t raw_bytes, size_t wire_bytes,
                                                        size_t compact_overhead_bytes, bool used_timestamp_delta,
                                                        bool omitted_timestamp) {
    side_transport_compact_frames = sat_add_u64(side_transport_compact_frames, 1);
    if (used_timestamp_delta) {
        side_transport_compact_delta_frames = sat_add_u64(side_transport_compact_delta_frames, 1);
    }
    if (omitted_timestamp) {
        side_transport_compact_omitted_timestamp_frames =
            sat_add_u64(side_transport_compact_omitted_timestamp_frames, 1);
    }
    note_side_transport_bytes(raw_bytes, wire_bytes);
    side_transport_min_compact_overhead_bytes =
        side_transport_min_compact_overhead_bytes
            ? std::min(*side_transport_min_compact_overhead_bytes, compact_overhead_bytes)
            : compact_overhead_bytes;
    side_transport_max_compact_overhead_bytes =
        side_transport_max_compact_overhead_bytes
            ? std::max(*side_transport_max_compact_overhead_bytes, compact_overhead_bytes)
            : compact_overhead_bytes;
}

void SideRuntimeStatsInner::note_side_transport_chunks(size_t chunks) {
    side_transport_chunk_frames = sat_add_u64(side_transport_chunk_frames, static_cast<uint64_t>(chunks));
}

void SideRuntimeStatsInner::note_side_transport_bytes(size_t raw_bytes, size_t wire_bytes) {
    side_transport_raw_bytes = sat_add_u64(side_transport_raw_bytes, static_cast<uint64_t>(raw_bytes));
    side_transport_wire_bytes = sat_add_u64(side_transport_wire_bytes, static_cast<uint64_t>(wire_bytes));
    if (raw_bytes > wire_bytes) {
        side_transport_bytes_saved = sat_add_u64(side_transport_bytes_saved, static_cast<uint64_t>(raw_bytes - wire_bytes));
    }
}

void SideRuntimeStatsInner::note_side_transport_compact_target_miss() {
    side_transport_compact_target_misses = sat_add_u64(side_transport_compact_target_misses, 1);
}

void SideRuntimeStatsInner::note_side_transport_template_eviction() {
    side_transport_template_evictions = sat_add_u64(side_transport_template_evictions, 1);
}

}  // namespace sedsnet::router
