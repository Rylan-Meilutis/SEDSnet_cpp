// Port of src/diagnostics.rs: runtime statistics snapshots the router
// exports. Plain data; the router fills them.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config.hpp"
#include "lib.hpp"

namespace sedsnet::diagnostics {

struct RuntimeTypeStats {
    DataType data_type;
    uint64_t tx_packets = 0;
    uint64_t tx_bytes = 0;
    uint64_t rx_packets = 0;
    uint64_t rx_bytes = 0;
    uint64_t relayed_tx_packets = 0;
    uint64_t relayed_tx_bytes = 0;
    uint64_t relayed_rx_packets = 0;
    uint64_t relayed_rx_bytes = 0;
    uint64_t tx_retries = 0;
    uint64_t handler_failures = 0;
    bool operator==(const RuntimeTypeStats&) const = default;
};

struct AdaptiveLinkStats {
    bool auto_balancing_enabled = false;
    uint64_t estimated_capacity_bps = 0;
    uint64_t peak_capacity_bps = 0;
    uint64_t current_usage_bps = 0;
    uint64_t peak_usage_bps = 0;
    uint64_t available_headroom_bps = 0;
    uint64_t effective_weight = 0;
    uint64_t last_observed_ms = 0;
    uint64_t sample_count = 0;
    /// Where `estimated_capacity_bps` comes from: 0 unknown, 1 a lower bound
    /// from non-blocking handler calls, 2 measured (blocking calls, probes,
    /// refusal-clocked drain), 3 declared by `set_side_link_estimate`.
    uint8_t capacity_source = 0;
    /// One-way latency estimate, microseconds (0: unknown). Learned from hop
    /// ACK, time-sync and receipt round trips, or declared.
    uint64_t latency_us = 0;
    uint64_t latency_samples = 0;
    /// Loss estimate from hop retransmits, in 1/1024 units.
    uint16_t loss_per_1024 = 0;
    /// Modelled time until frames already handed to the side finish
    /// serializing, microseconds.
    uint64_t backlog_us = 0;
    /// Smoothed gap between frames received from peers on the side, ms.
    uint64_t rx_gap_ms = 0;
    uint64_t last_rx_ms = 0;
    /// "healthy", "suspect" (also copied onto another path) or "down".
    const char* health = "";
    friend bool operator==(const AdaptiveLinkStats& a, const AdaptiveLinkStats& b) {
        return a.auto_balancing_enabled == b.auto_balancing_enabled &&
               a.estimated_capacity_bps == b.estimated_capacity_bps && a.peak_capacity_bps == b.peak_capacity_bps &&
               a.current_usage_bps == b.current_usage_bps && a.peak_usage_bps == b.peak_usage_bps &&
               a.available_headroom_bps == b.available_headroom_bps && a.effective_weight == b.effective_weight &&
               a.last_observed_ms == b.last_observed_ms && a.sample_count == b.sample_count &&
               a.capacity_source == b.capacity_source && a.latency_us == b.latency_us &&
               a.latency_samples == b.latency_samples && a.loss_per_1024 == b.loss_per_1024 &&
               a.backlog_us == b.backlog_us && a.rx_gap_ms == b.rx_gap_ms && a.last_rx_ms == b.last_rx_ms &&
               std::string_view(a.health) == std::string_view(b.health);
    }
};

/// One board's path estimate over one first-hop side
/// (`Router::export_destination_paths`, hosted builds).
struct DestinationPathStats {
    /// The board's sender hash.
    uint64_t destination = 0;
    /// The board's sender ID when a sample carried it.
    std::optional<std::string> sender_id;
    size_t side_id = 0;
    std::string side_name;
    /// One-way latency estimate, microseconds (half the smoothed, min-biased
    /// round trip).
    uint64_t latency_us = 0;
    uint64_t samples = 0;
    uint64_t last_sample_ms = 0;
    /// The first-hop side's capacity estimate, bytes/s (0: unknown).
    uint64_t first_hop_capacity_bps = 0;
    /// "receipt" (end-to-end acknowledgement) or "timesync" (exchange).
    const char* source = "";
    friend bool operator==(const DestinationPathStats& a, const DestinationPathStats& b) {
        return a.destination == b.destination && a.sender_id == b.sender_id && a.side_id == b.side_id &&
               a.side_name == b.side_name && a.latency_us == b.latency_us && a.samples == b.samples &&
               a.last_sample_ms == b.last_sample_ms && a.first_hop_capacity_bps == b.first_hop_capacity_bps &&
               std::string_view(a.source) == std::string_view(b.source);
    }
};

struct RuntimeSideStats {
    size_t side_id = 0;
    std::string side_name;
    bool reliable_enabled = false;
    bool link_local_enabled = false;
    bool header_template_enabled = false;
    size_t max_frame_bytes = 0;
    size_t compact_header_target_bytes = 0;
    const char* side_transport_profile = "";
    bool ingress_enabled = false;
    bool egress_enabled = false;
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
    /// Incomplete transfers reclaimed under pressure, expiry or the per-link cap.
    uint64_t side_transport_chunk_reclaims = 0;
    uint64_t side_transport_raw_bytes = 0;
    uint64_t side_transport_wire_bytes = 0;
    uint64_t side_transport_bytes_saved = 0;
    std::optional<size_t> side_transport_min_compact_overhead_bytes;
    std::optional<size_t> side_transport_max_compact_overhead_bytes;
    uint64_t side_transport_compact_target_misses = 0;
    uint64_t side_transport_template_evictions = 0;
    size_t side_transport_tx_template_count = 0;
    size_t side_transport_rx_template_count = 0;
    size_t max_side_transport_templates = 0;
    AdaptiveLinkStats adaptive;
    std::vector<RuntimeTypeStats> data_types;
    friend bool operator==(const RuntimeSideStats& a, const RuntimeSideStats& b) {
        return a.side_id == b.side_id && a.side_name == b.side_name && a.reliable_enabled == b.reliable_enabled &&
               a.link_local_enabled == b.link_local_enabled &&
               a.header_template_enabled == b.header_template_enabled && a.max_frame_bytes == b.max_frame_bytes &&
               a.compact_header_target_bytes == b.compact_header_target_bytes &&
               std::string_view(a.side_transport_profile) == std::string_view(b.side_transport_profile) &&
               a.ingress_enabled == b.ingress_enabled && a.egress_enabled == b.egress_enabled &&
               a.tx_packets == b.tx_packets && a.tx_bytes == b.tx_bytes && a.rx_packets == b.rx_packets &&
               a.rx_bytes == b.rx_bytes && a.relayed_tx_packets == b.relayed_tx_packets &&
               a.relayed_tx_bytes == b.relayed_tx_bytes && a.relayed_rx_packets == b.relayed_rx_packets &&
               a.relayed_rx_bytes == b.relayed_rx_bytes && a.local_delivery_packets == b.local_delivery_packets &&
               a.tx_retries == b.tx_retries && a.tx_handler_failures == b.tx_handler_failures &&
               a.local_handler_failures == b.local_handler_failures &&
               a.total_handler_retries == b.total_handler_retries &&
               a.side_transport_full_frames == b.side_transport_full_frames &&
               a.side_transport_compact_frames == b.side_transport_compact_frames &&
               a.side_transport_compact_delta_frames == b.side_transport_compact_delta_frames &&
               a.side_transport_compact_omitted_timestamp_frames ==
                   b.side_transport_compact_omitted_timestamp_frames &&
               a.side_transport_chunk_frames == b.side_transport_chunk_frames &&
               a.side_transport_chunk_reclaims == b.side_transport_chunk_reclaims &&
               a.side_transport_raw_bytes == b.side_transport_raw_bytes &&
               a.side_transport_wire_bytes == b.side_transport_wire_bytes &&
               a.side_transport_bytes_saved == b.side_transport_bytes_saved &&
               a.side_transport_min_compact_overhead_bytes == b.side_transport_min_compact_overhead_bytes &&
               a.side_transport_max_compact_overhead_bytes == b.side_transport_max_compact_overhead_bytes &&
               a.side_transport_compact_target_misses == b.side_transport_compact_target_misses &&
               a.side_transport_template_evictions == b.side_transport_template_evictions &&
               a.side_transport_tx_template_count == b.side_transport_tx_template_count &&
               a.side_transport_rx_template_count == b.side_transport_rx_template_count &&
               a.max_side_transport_templates == b.max_side_transport_templates && a.adaptive == b.adaptive &&
               a.data_types == b.data_types;
    }
};

struct RouteModeStats {
    std::optional<size_t> src_side_id;
    std::optional<RouteSelectionMode> selection_mode;
    uint64_t cursor = 0;
    bool operator==(const RouteModeStats&) const = default;
};

struct RouteOverrideStats {
    std::optional<size_t> src_side_id;
    size_t dst_side_id = 0;
    bool enabled = false;
    bool operator==(const RouteOverrideStats&) const = default;
};

struct TypedRouteOverrideStats {
    std::optional<size_t> src_side_id;
    DataType data_type;
    size_t dst_side_id = 0;
    bool enabled = false;
    bool operator==(const TypedRouteOverrideStats&) const = default;
};

struct RouteWeightStats {
    std::optional<size_t> src_side_id;
    size_t dst_side_id = 0;
    uint32_t weight = 0;
    bool operator==(const RouteWeightStats&) const = default;
};

struct RoutePriorityStats {
    std::optional<size_t> src_side_id;
    size_t dst_side_id = 0;
    uint32_t priority = 0;
    bool operator==(const RoutePriorityStats&) const = default;
};

struct QueueRuntimeStats {
    size_t rx_len = 0;
    size_t rx_bytes = 0;
    size_t tx_len = 0;
    size_t tx_bytes = 0;
    size_t replay_len = 0;
    size_t replay_bytes = 0;
    size_t recent_rx_len = 0;
    size_t recent_rx_bytes = 0;
    size_t reliable_rx_buffered_len = 0;
    size_t reliable_rx_buffered_bytes = 0;
    size_t shared_queue_bytes_used = 0;
    bool operator==(const QueueRuntimeStats&) const = default;
};

/// Anti-replay windows over application frames, best-effort and reliable
/// (one per source; see `wire_format::ReliableOrigin`). Counts are since the
/// router started.
struct AntiReplayStats {
    /// This router's own boot epoch, carried by every application frame it
    /// originates.
    uint16_t origin_epoch = 0;
    /// Sources currently tracked.
    size_t sources = 0;
    /// Copies of an accepted frame not delivered or forwarded again (a
    /// reliable one is receipted).
    uint64_t duplicates = 0;
    /// Frames below a source's window or from its previous boot epoch,
    /// dropped without delivery or receipt.
    uint64_t stale = 0;
    /// Frames from a new source judged by packet ID instead (every source
    /// slot was in use).
    uint64_t deferred = 0;
    /// Sources seen restarting (a new boot epoch, or `epoch_reuses`).
    uint64_t restarts = 0;
    /// Restarts recognised by timestamp: the source came back with its
    /// previous epoch (no boot entropy, see `set_boot_entropy`).
    uint64_t epoch_reuses = 0;
    /// This router's own frames received back (loops, reflections), dropped.
    uint64_t echoes = 0;
    /// Idle sources whose window was given to a new source.
    uint64_t forgotten = 0;
    bool operator==(const AntiReplayStats&) const = default;
};

/// Reliable deliveries given up after the last retry, by path and mode.
struct ReliableExhaustionCounts {
    uint64_t end_to_end_ordered = 0;
    uint64_t end_to_end_unordered = 0;
    uint64_t hop_ordered = 0;
    uint64_t hop_unordered = 0;
    /// Owners retired from end-to-end frames after missing every retry of one
    /// (a silent station), counted per frame, by the frame's mode.
    uint64_t silent_owner_retired_ordered = 0;
    uint64_t silent_owner_retired_unordered = 0;
    /// End-to-end frames completed only because a silent owner was retired
    /// (every other owner had acknowledged them).
    uint64_t silent_owner_completed_ordered = 0;
    uint64_t silent_owner_completed_unordered = 0;
    bool operator==(const ReliableExhaustionCounts&) const = default;
};

struct ReliableRuntimeStats {
    size_t reliable_return_route_count = 0;
    size_t end_to_end_pending_count = 0;
    size_t end_to_end_pending_destination_count = 0;
    size_t end_to_end_acked_cache_count = 0;
    /// Reliable deliveries that ran out of retries since the router started.
    ReliableExhaustionCounts exhausted;
    /// Duplicate suppression of application frames by origin.
    AntiReplayStats anti_replay;
    bool operator==(const ReliableRuntimeStats&) const = default;
};

/// One reliable delivery given up after its last retry (std builds keep the
/// most recent few for `Router::take_exhausted_reliable`).
struct ExhaustedReliable {
    /// None when the retained delivery's type is not known without decoding.
    std::optional<DataType> data_type;
    /// The end-to-end packet ID; hop deliveries carry their hop sequence.
    uint64_t packet_id = 0;
    bool ordered = false;
    bool end_to_end = false;
    bool operator==(const ExhaustedReliable&) const = default;
};

/// Fixed-size, allocation-free pending-delivery summary for constrained diagnostics
/// (`#[repr(C)]`). `pending_owners` contains at most four hashes;
/// `pending_count` is the total. Flags: bit 0 queued, bit 1 waiting for
/// predecessor, bit 2 proxy contract, bit 3 tracks explicit destination
/// owners. Unused rows/owners are zeroed.
struct ReliablePendingRow {
    uint64_t packet_id = 0;
    uint64_t last_send_ms = 0;
    uint32_t data_type = 0;
    uint32_t pending_count = 0;
    uint32_t retries = 0;
    uint32_t flags = 0;
    std::array<uint64_t, 4> pending_owners{};
    bool operator==(const ReliablePendingRow&) const = default;
};
static_assert(sizeof(ReliablePendingRow) == 64, "ReliablePendingRow is #[repr(C)] upstream");

/// On-demand metadata for an outstanding reliable transmission. Payloads are
/// neither decoded nor copied; destination identifiers are sender hashes.
struct ReliablePendingStats {
    uint64_t packet_id = 0;
    DataType data_type;
    std::vector<uint64_t> pending_destinations;
    uint32_t retries = 0;
    bool queued = false;
    bool waiting_for_predecessor = false;
    uint64_t last_send_ms = 0;
    bool operator==(const ReliablePendingStats&) const = default;
};

struct DiscoveryRuntimeStats {
    size_t route_count = 0;
    size_t announcer_count = 0;
    std::optional<uint64_t> current_announce_interval_ms;
    std::optional<uint64_t> next_announce_ms;
    bool operator==(const DiscoveryRuntimeStats&) const = default;
};

struct RuntimeStatsSnapshot {
    std::vector<RuntimeSideStats> sides;
    std::vector<RouteModeStats> route_modes;
    std::vector<RouteOverrideStats> route_overrides;
    std::vector<TypedRouteOverrideStats> typed_route_overrides;
    std::vector<RouteWeightStats> route_weights;
    std::vector<RoutePriorityStats> route_priorities;
    QueueRuntimeStats queues;
    ReliableRuntimeStats reliable;
    DiscoveryRuntimeStats discovery;
    uint64_t total_handler_failures = 0;
    uint64_t total_handler_retries = 0;
    /// Time sync exchanges rejected because their round trip measured below
    /// the path's physical minimum (proof of a wrong stamp).
    uint64_t timesync_sub_minimum_rejects = 0;
    bool operator==(const RuntimeStatsSnapshot&) const = default;
};

}  // namespace sedsnet::diagnostics
