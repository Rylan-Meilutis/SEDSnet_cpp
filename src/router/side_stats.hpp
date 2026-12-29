// Port of the types of src/router/side_stats.rs: per-side link models for
// path scheduling, destination path latency and per-side runtime counters.
// Methods are implemented in router/side_stats.cpp.
#pragma once

#include "small_map.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "../config.hpp"
#include "diagnostics.hpp"
#include "router/common.hpp"
#include "type_stats.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_PATH_ESTIMATION
/// Measured path state (`PathEstimate`, `path-estimation`).
struct PathEstimate {
    /// Bytes handed over in the current refusal window (refusal-clocked rate).
    uint64_t accepted_since_refusal = 0;
    uint64_t refusal_window_ms = 0;
    uint64_t last_refusal_ms = 0;
    uint64_t last_rx_ms = 0;
    /// After a down link is heard again, a backup copy continues until here.
    uint64_t recovering_until_ms = 0;
    uint64_t last_probe_ms = 0;
    uint64_t latency_window_ms = 0;
    /// Windowed minimum of one-way samples: this window's.
    uint32_t latency_window_min = 0;
    uint32_t latency_samples = 0;
    /// Smoothed gap between received frames, ms (0: unknown).
    uint32_t rx_gap_ms = 0;
    /// Loss estimate, 1/1024 units, as of `loss_at_ms` (halves every
    /// `LOSS_HALF_LIFE_MS` without new evidence).
    uint16_t loss = 0;
    uint64_t loss_at_ms = 0;
    /// Smoothed handed-over frame size, bytes.
    uint16_t frame_bytes = 0;
    /// Consecutive hop retransmit timeouts without an ACK.
    uint8_t hop_timeouts = 0;

    // ---- router/side_stats.rs ----
    uint16_t loss_at(uint64_t now_ms) const;
};
#endif

/// Link health for selection (`LinkHealth`).
enum class LinkHealth {
    Healthy,
    Suspect,
    Down,
};

#if SEDSNET_FEATURE_PATH_ESTIMATION
/// Silence longer than this many smoothed RX gaps makes a chatty link suspect.
inline constexpr uint64_t SUSPECT_GAPS = 4;
/// ... and longer than this many makes it down.
inline constexpr uint64_t DOWN_GAPS = 16;
inline constexpr uint64_t SUSPECT_MIN_MS = 250;
inline constexpr uint64_t DOWN_MIN_MS = 1'500;
/// Links whose peers talk less often than this are judged by leases only.
inline constexpr uint32_t CHATTY_GAP_MS = 1'000;
/// A link back from down keeps a backup copy on another path this long.
inline constexpr uint64_t RECOVERY_HOLD_MS = 500;
/// A down link gets one probe copy this often.
inline constexpr uint64_t DOWN_PROBE_INTERVAL_MS = 1'000;
#endif
/// Backlog beyond this is not modelled (a driver that never refuses).
inline constexpr uint64_t MAX_BACKLOG_US = 30'000'000;
#if SEDSNET_FEATURE_PATH_ESTIMATION
/// A hop retry timer starts at most this long after the handoff.
inline constexpr uint64_t MAX_DEPARTURE_WAIT_MS = 5'000;
/// Loss evidence halves this often without new evidence.
inline constexpr uint64_t LOSS_HALF_LIFE_MS = 5'000;
/// Refusals further apart than this end a saturation episode.
inline constexpr uint64_t REFUSAL_CLOCK_MS = 500;
/// Latency minimum window (see `note_round_trip`).
inline constexpr uint64_t LATENCY_WINDOW_MS = 10'000;
/// A refusal-clocked rate sample spans at least this long.
inline constexpr uint64_t REFUSAL_WINDOW_MS = 200;
/// Hop timeouts in a row that make a link suspect.
inline constexpr uint8_t SUSPECT_HOP_TIMEOUTS = 2;
#endif

/// `bytes_per_second`.
uint64_t bytes_per_second(uint64_t bytes, uint64_t ms);

/// One side's link model for path scheduling (`AdaptiveRouteStats`,
/// `#[derive(Clone, Default)]`).
struct AdaptiveRouteStats {
    /// Serialization rate estimate, bytes/s (0: unknown).
    uint64_t estimated_bandwidth_bps = 0;
    uint64_t peak_bandwidth_bps = 0;
    uint64_t last_observed_ms = 0;
    uint64_t last_slow_observed_ms = 0;
    uint64_t window_started_ms = 0;
    uint64_t peak_usage_bps = 0;
    /// When the frames already handed to this side finish serializing, us.
    uint64_t free_at_us = 0;
    /// Bytes in the current one-second usage window.
    uint32_t window_bytes = 0;
    /// One-way latency estimate, us (0: unknown).
    uint32_t latency_us = 0;
    uint32_t sample_count = 0;
    /// Rate provenance: 0 none, 1 non-blocking handler floor, 2 measured, 3 configured.
    uint8_t rate_source = 0;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    PathEstimate est;
#endif

    // ---- router/side_stats.rs ----
    void observe(size_t bytes, uint64_t duration_ms, uint64_t now_ms);
    void rate_sample(uint64_t sample_bps, uint64_t now_ms, uint8_t source);
    void probe_sample(size_t bytes, uint64_t duration_ms, uint64_t now_ms);
    void configure(uint64_t rate_bps, uint32_t latency_us, uint64_t now_ms);
    void queue_bytes(uint64_t bytes, uint64_t now_ms);
    uint64_t serialization_us(uint64_t bytes) const;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    void note_refusal(uint64_t now_ms);
    void note_round_trip(uint64_t rtt_us, uint64_t now_ms);
    void note_hop_loss(uint64_t now_ms);
    void note_rx(uint64_t now_ms);
#endif
    LinkHealth health(uint64_t now_ms) const;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    uint64_t departure_ms(uint64_t bytes, uint64_t now_ms) const;
    uint64_t backlog_us(uint64_t now_ms) const;
    bool in_flight(uint64_t now_ms) const;
#endif
    bool take_probe(uint64_t now_ms);
    uint16_t loss(uint64_t now_ms) const;
    uint64_t expected_arrival_us(uint64_t bytes, uint64_t pinned, uint64_t now_ms) const;
    uint64_t current_usage_bps(uint64_t now_ms) const;
    diagnostics::AdaptiveLinkStats snapshot(uint64_t now_ms, bool auto_balancing_enabled) const;
};

#if SEDSNET_FEATURE_STD
/// Latency to one board over one first-hop side (`DestinationPathState`,
/// hosted builds).
struct DestinationPathState {
    std::optional<std::string> sender;
    uint32_t latency_us = 0;
    uint32_t samples = 0;
    uint64_t last_sample_ms = 0;
    /// `&'static str`.
    const char* source = "";
};

inline constexpr size_t MAX_DESTINATION_PATHS = 64;
#endif

/// `SideRuntimeStatsInner` (`#[derive(Clone, Default)]`).
struct SideRuntimeStatsInner {
    uint64_t tx_packets = 0;
    uint64_t tx_bytes = 0;
    uint64_t rx_packets = 0;
    uint64_t rx_bytes = 0;
    uint64_t relayed_tx_packets = 0;
    uint64_t relayed_tx_bytes = 0;
    uint64_t relayed_rx_packets = 0;
    uint64_t relayed_rx_bytes = 0;
    uint64_t local_delivery_packets = 0;
    uint64_t tx_retries = 0;
    uint64_t tx_handler_failures = 0;
    uint64_t local_handler_failures = 0;
    uint64_t total_handler_retries = 0;
    uint64_t side_transport_full_frames = 0;
    uint64_t side_transport_compact_frames = 0;
    uint64_t side_transport_compact_delta_frames = 0;
    uint64_t side_transport_compact_omitted_timestamp_frames = 0;
    uint64_t side_transport_chunk_frames = 0;
    uint64_t side_transport_raw_bytes = 0;
    uint64_t side_transport_wire_bytes = 0;
    uint64_t side_transport_bytes_saved = 0;
    std::optional<size_t> side_transport_min_compact_overhead_bytes;
    std::optional<size_t> side_transport_max_compact_overhead_bytes;
    uint64_t side_transport_compact_target_misses = 0;
    uint64_t side_transport_template_evictions = 0;
    OrdMap<uint32_t, type_stats::TypeRuntimeStatsInner> data_types;

    // ---- router/side_stats.rs ----
    type_stats::TypeRuntimeStatsInner& type_stats_mut(DataType ty);
    void note_tx(DataType ty, size_t bytes, bool relayed, size_t retries);
    void note_rx(DataType ty, size_t bytes, bool relayed);
    void note_local_delivery(DataType ty);
    void note_local_handler_failure(DataType ty, size_t retries);
    void note_tx_failure(DataType ty, size_t retries);
    void note_side_transport_full(size_t raw_bytes, size_t wire_bytes);
    void note_side_transport_compact(size_t raw_bytes, size_t wire_bytes, size_t compact_overhead_bytes,
                                     bool used_timestamp_delta, bool omitted_timestamp);
    void note_side_transport_chunks(size_t chunks);
    void note_side_transport_bytes(size_t raw_bytes, size_t wire_bytes);
    void note_side_transport_compact_target_miss();
    void note_side_transport_template_eviction();
};

}  // namespace sedsnet::router
