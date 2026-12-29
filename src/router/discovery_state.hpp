// Port of src/router/discovery_state.rs: per-sender and per-side discovery
// state and throttles. Out-of-line bodies are in router/discovery_state.cpp.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "discovery.hpp"
#include "peer_record.hpp"
#include "router/common.hpp"
#include "router/rust_sizes.hpp"

namespace sedsnet::router {

/// `DiscoverySenderState` (`#[derive(Clone, Default, PartialEq)]`).
struct DiscoverySenderState {
    /// Rust `size_of::<DiscoverySenderState>()`, charged by `peer_record`.
    static constexpr size_t RUST_SIZE = rust_size::DISCOVERY_SENDER_STATE;
    /// Numeric identity advertised for this hostname. Compact frames may carry
    /// this address instead of the hostname, so routing must accept either.
    std::optional<uint32_t> advertised_address;
    std::vector<DataEndpoint> reachable;
    std::vector<DataEndpoint> advertised_reachable;
    std::vector<DataType> reachable_network_variables;
    std::vector<std::string> reachable_timesync_sources;
    std::vector<std::string> advertised_reachable_timesync_sources;
    std::optional<discovery::LinkCapabilities> link_capabilities;
    /// `Arc<Vec<TopologyBoardNode>>`: never null (`Default` is an empty
    /// vector); compared by contents like the Rust `PartialEq`.
    std::shared_ptr<std::vector<discovery::TopologyBoardNode>> topology_boards =
        std::make_shared<std::vector<discovery::TopologyBoardNode>>();
    bool has_full_topology = false;
    bool has_schema = false;
    /// Times this node's chunk receive budget refused this peer's catalog,
    /// and the earliest time a missing-schema request may name it again.
    uint8_t schema_refusals = 0;
    uint64_t schema_retry_at_ms = 0;
    // Only a validated, nonforwardable hop-local advertisement proves an
    // immediate peer. Its age must not be renewed by forwarded traffic.
    bool has_hop_local_evidence = false;
    uint64_t last_hop_local_ms = 0;
    uint64_t last_seen_ms = 0;

    /// `observe_hop_local`.
    void observe_hop_local(uint64_t now_ms) {
        has_hop_local_evidence = true;
        last_hop_local_ms = now_ms;
    }
    /// `has_live_hop_local_evidence`.
    bool has_live_hop_local_evidence(uint64_t now_ms) const {
        return has_hop_local_evidence && (now_ms - last_hop_local_ms) <= discovery::DISCOVERY_ROUTE_TTL_MS;
    }

    friend bool operator==(const DiscoverySenderState& a, const DiscoverySenderState& b);
};

/// One bounded hop-send grant per requested variable and ingress segment
/// (`ManagedVariableSubscription`).
struct ManagedVariableSubscription {
    uint64_t last_seen_ms = 0;
    uint64_t next_refresh_ms = 0;
    uint64_t request_id = 0;
    uint64_t value_id = 0;
    RouterSideId upstream = 0;
    DataType ty;
    uint32_t requester = 0;
    uint32_t writer = 0;
    bool refresh_pending = false;

    friend bool operator==(const ManagedVariableSubscription&, const ManagedVariableSubscription&) = default;
};

/// `reserve_managed_subscriptions`: admission-checked growth of a
/// subscription list.
Result<void> reserve_managed_subscriptions(std::vector<ManagedVariableSubscription>& requests, size_t additional);

/// `DiscoverySideState` (`#[derive(Clone, Default, PartialEq)]`; the copy
/// constructor deep-copies the boxed announcers like the derived `Clone`).
struct DiscoverySideState {
    std::vector<DataEndpoint> reachable;
    std::vector<DataType> reachable_network_variables;
    std::vector<ManagedVariableSubscription> requested_network_variables;
    std::vector<std::string> reachable_timesync_sources;
    uint64_t last_seen_ms = 0;
    peer_record::PeerMap<DiscoverySenderState> announcers;

    DiscoverySideState() = default;
    DiscoverySideState(const DiscoverySideState& other);
    DiscoverySideState& operator=(const DiscoverySideState& other);
    DiscoverySideState(DiscoverySideState&&) noexcept = default;
    DiscoverySideState& operator=(DiscoverySideState&&) noexcept = default;

    /// `try_clone`: a refused new record leaves the authoritative route
    /// unchanged.
    Result<DiscoverySideState> try_clone() const;

    friend bool operator==(const DiscoverySideState& a, const DiscoverySideState& b);
};

/// `SchemaResponsePhase` (`#[repr(u8)]`).
enum class SchemaResponsePhase : uint8_t {
    Idle,
    PrefixBuilding,
    CatalogWaiting,
    CatalogBuilding,
    Owned,
};

inline constexpr uint8_t HEARD_REQUESTS_MAX = 3;

/// `HeardSenderState`.
struct HeardSenderState {
    std::optional<std::pair<uint64_t, uint64_t>> undescribed;
    /// Topology requests made for `undescribed`: it stops arming after
    /// HEARD_REQUESTS_MAX (a sender that never announces must not keep asking).
    uint8_t heard_requests = 0;
    std::pair<uint32_t, uint64_t> described{0, 0};
    /// The next topology-request interval on this side while something stays
    /// undescribed: 1 s, 2 s, 4 s, then 5 s; back to 1 s once described.
    uint32_t retry_ms = 0;
};

/// `heard_slot`: this side's heard-sender record, created on first use.
HeardSenderState& heard_slot(std::vector<std::pair<RouterSideId, HeardSenderState>>& heard, RouterSideId side);

/// `DiscoverySideThrottleState`.
struct DiscoverySideThrottleState {
    uint64_t next_topology_request_ms = 0;
    uint64_t next_schema_request_ms = 0;
    // Bounded per-side rotation; advance only after query admission.
    uint32_t schema_request_cursor = 0;
    // Request bursts share one active catalog and one fresh pending generation.
    uint64_t next_schema_response_ms = 0;
    uint64_t schema_response_packet_id = 0;
    SchemaResponsePhase schema_response_phase = SchemaResponsePhase::Idle;
    uint8_t flags = 0;
    uint64_t next_ping_ms = 0;
    // Scheduled and accepted sends differ when a constrained link is backed up.
    uint64_t last_liveness_tx_ms = 0;
    uint8_t incremental_retries_remaining = 0;
    std::vector<discovery::TopologyBoardNode> last_topology;

    bool flag(uint8_t mask) const { return (flags & mask) != 0; }
    void set_flag(uint8_t mask, bool value) {
        if (value) {
            flags |= mask;
        } else {
            flags &= static_cast<uint8_t>(~mask);
        }
    }
    bool schema_response_active() const { return flag(1 << 0); }
    void set_schema_response_active(bool value) { set_flag(1 << 0, value); }
    bool schema_response_started() const { return flag(1 << 1); }
    void set_schema_response_started(bool value) { set_flag(1 << 1, value); }
    bool schema_response_pending() const { return flag(1 << 2); }
    void set_schema_response_pending(bool value) { set_flag(1 << 2, value); }
    bool pending_incremental() const { return flag(1 << 3); }
    void set_pending_incremental(bool value) { set_flag(1 << 3, value); }
    bool has_sent_full() const { return flag(1 << 4); }
    void set_has_sent_full(bool value) { set_flag(1 << 4, value); }

    /// `liveness_due`.
    bool liveness_due(uint64_t now_ms) const {
        return now_ms >= next_ping_ms &&
               sat_sub_u64(now_ms, last_liveness_tx_ms) >= discovery::DISCOVERY_SLOW_LINK_PING_INTERVAL_MS;
    }
};

#if SEDSNET_FEATURE_TIMESYNC
/// `TimeSyncSideThrottleState`.
struct TimeSyncSideThrottleState {
    uint64_t next_allowed_ms = 0;
};
#endif

/// `DiscoveryAdvertiseLevel`.
enum class DiscoveryAdvertiseLevel {
    MinimalPing,
    Incremental,
    Full,
};

}  // namespace sedsnet::router
