// Port of src/router/state.rs: the shared router state (`RouterInner`) and
// the managed-variable cache entries. `RouterInner` methods are spread over
// several upstream files, like upstream's `impl RouterInner` blocks; each
// declaration group below names the upstream file, and its bodies go in
// the matching router/<file>.cpp.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../config.hpp"
#include "config/registry.hpp"
#include "diagnostics.hpp"
#include "discovery.hpp"
#include "lib.hpp"
#include "packet.hpp"
#include "peer_record.hpp"
#include "queue.hpp"
#include "router/admission.hpp"
#include "router/batch_tx.hpp"
#include "router/common.hpp"
#include "router/discovery_state.hpp"
#include "router/fec_side.hpp"
#include "router/handlers.hpp"
#include "router/p2p_types.hpp"
#include "router/queue_items.hpp"
#include "router/reliable_state.hpp"
#include "router/replay_window.hpp"
#include "router/route_plan.hpp"
#include "router/side_stats.hpp"
#include "router/side_transport.hpp"

namespace sedsnet::router {

/// `ManagedVariableCacheEntry` (`#[derive(Clone)]`).
struct ManagedVariableCacheEntry {
    Packet packet;
    uint32_t sender_address = 0;
    // `packet` was written, seeded or sent by this router (not received).
    bool packet_is_own = false;
    // This router's own latest value while `packet` is a received one. None
    // when `packet` is its own or it never wrote one. A writer answers
    // requests with its own value, never with a value it received.
    Box<Packet> own;
    uint64_t cached_at_ms = 0;
    // First actual ingress for this logical observation (`Option<NonZeroUsize>`:
    // the side index + 1; never 0 when set).
    std::optional<size_t> upstream;

    /// `own_packet`.
    const Packet* own_packet() const { return packet_is_own ? &packet : own.get(); }
    /// `own_after`: (packet_is_own, own) once `packet` replaces this entry's
    /// packet. The same packet seen again keeps its provenance either way.
    std::pair<bool, Box<Packet>> own_after(const Packet& incoming, bool local) const;
};

/// One writer's managed-variable update `new` is older than `current`: by
/// time-base epoch first, then timestamp (`managed_stamp_is_older`).
inline bool managed_stamp_is_older(const Packet& incoming, const Packet& current) {
    return std::make_pair(incoming.time_epoch(), incoming.timestamp()) <
           std::make_pair(current.time_epoch(), current.timestamp());
}

/// `NetworkVariableUpdateHandler` (`Arc<dyn Fn(&Packet) -> TelemetryResult<()>>`).
struct NetworkVariableUpdateHandler {
    ArcFn<Result<void>(const Packet&)> handler;
};

/// Local permission policy for a network-managed variable
/// (`NetworkVariablePermissions`).
struct NetworkVariablePermissions {
    bool read = false;
    bool write = false;

    static const NetworkVariablePermissions NONE;
    static const NetworkVariablePermissions READ_ONLY;
    static const NetworkVariablePermissions WRITE_ONLY;
    static const NetworkVariablePermissions READ_WRITE;

    friend constexpr bool operator==(const NetworkVariablePermissions&, const NetworkVariablePermissions&) = default;
};
inline constexpr NetworkVariablePermissions NetworkVariablePermissions::NONE{false, false};
inline constexpr NetworkVariablePermissions NetworkVariablePermissions::READ_ONLY{true, false};
inline constexpr NetworkVariablePermissions NetworkVariablePermissions::WRITE_ONLY{false, true};
inline constexpr NetworkVariablePermissions NetworkVariablePermissions::READ_WRITE{true, true};

/// `RouterQueueKind`.
enum class RouterQueueKind {
    Received,
    Transmit,
};

}  // namespace sedsnet::router

// state.rs's managed-variable types above are what `LocalServicesState`
// (services_state.rs) holds; `RouterInner` below holds that.
#include "router/services_state.hpp"

namespace sedsnet::router {

/// Internal mutable state of the Router, protected by `RouterMutex`
/// (`RouterInner`). Field order and defaults as upstream; construct.rs
/// (router/construct.cpp) fills every field.
struct RouterInner {
#if SEDSNET_FEATURE_STD
    uint64_t p2p_revision = 0;
#endif

    size_t codec_reserved_bytes = 0;
    config::RuntimeMemoryConfig memory;
    Tracked<std::vector<std::optional<RouterSide>>> sides;
    Tracked<RouteOverrides> route_overrides;
    Tracked<TypedRouteOverrides> typed_route_overrides;
    std::map<std::pair<std::optional<RouterSideId>, RouterSideId>, uint32_t> route_weights;
    std::map<std::pair<std::optional<RouterSideId>, RouterSideId>, uint32_t> route_priorities;
    std::map<std::optional<RouterSideId>, RouteSelectionMode> source_route_modes;
    std::map<std::optional<RouterSideId>, uint64_t> route_selection_cursors;
    std::map<RouterSideId, AdaptiveRouteStats> adaptive_route_stats;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    /// The path each Ordered type currently keeps among redundant paths.
    std::map<uint32_t, RouterSideId> ordered_paths;
#endif
#if SEDSNET_FEATURE_STD
    /// Hosted builds: one-way latency to individual boards per first-hop
    /// side, from receipts and time-sync exchanges (bounded).
    std::map<std::pair<uint64_t, RouterSideId>, DestinationPathState> destination_paths;
#endif
    // Own each large side value once and keep sparse index entries pointer-sized.
    std::map<RouterSideId, std::unique_ptr<SideRuntimeStatsInner>> side_runtime_stats;
    std::map<RouterSideId, std::unique_ptr<SideTransportState>> side_transport;
#if SEDSNET_FEC_RX
    std::map<RouterSideId, std::unique_ptr<FecSideState>> fec;
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    /// Delta batches waiting per side (`batch-delta`).
    std::map<RouterSideId, PendingBatch> batch_tx;
#endif
    std::unique_ptr<LocalServicesState> local_services;
    AddressBookEntry local_address;
    peer_record::PeerMap<AddressBookEntry> address_book;
    std::map<NodeAddress, std::string> address_by_value;
    BoundedDeque<RouterRxItem> received_queue;
    BoundedDeque<TxQueued> transmit_queue;
#if SEDSNET_FEATURE_STD
    std::array<std::pair<uint32_t, uint32_t>, ACTIVE_QUEUED_TYPE_SLOTS> active_queued_types{};
#endif
    uint8_t tx_priority_burst = 0;
    uint8_t tx_policy_flags = 0;
    /// Some accepted original is parked because no side could reach it.
    bool unroutable_parked = false;
    /// Sides (bit per id below 64) whose handler failed a frame since a TX
    /// pass last looked; see `PassBusySides`.
    uint64_t tx_failed_sides = 0;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    uint8_t latest_turn_phase = 0;
    int32_t latest_turn_credit = 0;
    uint32_t latest_service_seq = 0;
#endif
    uint32_t ordered_claim_seq = 0;
    /// Last order number given to a side retry of an Ordered type (see
    /// `RouterInner::ordered_side_retry`); never zero once used.
    uint32_t ordered_side_seq = 0;
    uint8_t rx_priority_burst = 0;
    BoundedDeque<uint64_t> recent_rx;
    /// Reliable end-to-end packets delivered within the senders' retry
    /// window: (id, receive ms).
    VecDeque<std::pair<uint64_t, uint64_t>> e2e_rx_seen;
    /// Reliable end-to-end types without an origin: the last
    /// `ORDERED_RX_HISTORY` packet ids delivered per type. Allocated only
    /// when such frames arrive.
    std::vector<std::pair<uint32_t, std::array<uint64_t, config::ORDERED_RX_HISTORY>>> ordered_rx_last;
    /// Per-source anti-replay windows over application frame origins.
    ReplayTable rx_replay;
    std::map<std::pair<RouterSideId, uint32_t>, ReliableTxState> reliable_tx;
    std::map<std::pair<RouterSideId, uint32_t>, ReliableRxState> reliable_rx;
    std::map<uint64_t, ReliableReturnRouteState> reliable_return_routes;
    uint64_t local_admission_sequence = 0;
    VecDeque<uint64_t> reliable_return_route_order;
    Tracked<std::unique_ptr<ForwardedReceiptCache>> forwarded_receipts;
    /// `Router::sender_hash` of the current sender, kept with the core state
    /// so route plans can depend on it.
    uint64_t local_sender_hash = 0;
    /// Wire source address of this router's sender (its own frames are not
    /// judged by an anti-replay window).
    uint32_t own_source = 0;
    std::map<uint64_t, std::unique_ptr<EndToEndReliableSent>> end_to_end_reliable_tx;
    VecDeque<uint64_t> end_to_end_reliable_tx_order;
    uint64_t total_handler_failures = 0;
    uint64_t total_handler_retries = 0;
    diagnostics::ReliableExhaustionCounts reliable_exhausted;
#if SEDSNET_FEATURE_STD
    VecDeque<diagnostics::ExhaustedReliable> exhausted_recent;
#endif
    DiscoveryRoutes discovery_routes;
    RoutePlanCache route_plans;
    discovery::DiscoveryCadenceState discovery_cadence;
    std::map<RouterSideId, DiscoverySideThrottleState> discovery_side_throttle;
    /// Per side, filled only once data is heard there (see upstream).
    std::vector<std::pair<RouterSideId, HeardSenderState>> discovery_heard;
    uint64_t schema_response_sequence = 0;
    std::optional<SharedStr> preferred_discovery_master;
#if SEDSNET_FEATURE_TIMESYNC
    std::map<RouterSideId, TimeSyncSideThrottleState> timesync_side_throttle;
#endif

    /// Builds the three bounded queues from `memory` exactly as
    /// `Router::new_with_clock` does (router/construct.cpp); every other
    /// field starts at its default and construct.cpp sets the rest.
    explicit RouterInner(const config::RuntimeMemoryConfig& memory);
    RouterInner(RouterInner&&) noexcept = default;
    RouterInner& operator=(RouterInner&&) noexcept = default;
    RouterInner(const RouterInner&) = delete;
    RouterInner& operator=(const RouterInner&) = delete;

    // ---- router/latest.rs ----
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    std::optional<RouterSideId> latest_side() const;
    bool latest_data_eligible(const RouterItem& data, uint8_t priority) const;
    bool latest_entry_eligible(const TxQueued& item) const;
    bool canonical_catalog_owner(const TxQueued& queued) const;
    bool independently_streaming_catalog(const TxQueued& queued, uint64_t _now_ms) const;
    void clear_canonical_turn_flags();
    uint8_t latest_dispatch_tag(const TxQueued& queued) const;
    bool canonical_cursor_available(const TxQueued& queued, uint64_t now_ms) const;
    std::optional<size_t> latest_turn_selection(bool fresh_allowed, uint64_t now_ms);
    std::optional<RouterSideId> latest_blocked_side(uint64_t now_ms) const;
    Result<bool> replace_latest_pending(TxQueued& incoming);
#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS

    // ---- router/local_ordered.rs ----
    static bool local_ordered_side(const TxQueued& row);
    static std::optional<uint64_t> local_side_anchor(const TxQueued& row);
    void anchor_local_ordered_group(uint32_t ty, uint64_t first);
    void promote_local_ordered_tail(uint32_t ty);

    // ---- router/prepared_p2p.rs ----
#if SEDSNET_FEATURE_STD
    size_t prepared_shared_queue_bytes_used(const config::PreparedSchemaGuard& schema) const;
    void invalidate_prepared_p2p();
#endif  // SEDSNET_FEATURE_STD

    // ---- router/prepared_queue/accounting.rs ----
#if SEDSNET_FEATURE_STD
    static size_t topology_board_byte_cost_saturated(const discovery::TopologyBoardNode& board);
    static size_t discovery_sender_byte_cost_saturated(std::string_view sender, const DiscoverySenderState& state);
    static size_t discovery_route_byte_cost_saturated(RouterSideId side, const DiscoverySideState& route);
    size_t discovery_bytes_used_saturated() const;
    size_t queued_packet_budget_used(const config::PreparedSchemaGuard& schema) const;
#endif  // SEDSNET_FEATURE_STD

    // ---- router/state_fairness.rs ----
    bool is_managed_variable(uint32_t ty) const;
    size_t local_cache_bytes() const;
    std::pair<size_t, size_t> replay_counters() const;
    size_t local_cache_len() const;
    bool reclaim_codec_metadata();
    void prepare_codec_queue_owner(std::optional<size_t> side, RouterItem& data);
    static std::optional<std::pair<RouterSideId, uint64_t>> schema_response_owner(const RouterTxItem& item);
    static void schema_response_owner_lost(std::map<RouterSideId, DiscoverySideThrottleState>& responses, std::optional<std::pair<RouterSideId, uint64_t>> owner);
    void retain_transmit(DynFnMut<bool(const TxQueued&)> keep);
    std::optional<size_t> claim_index(uint32_t token) const;
    void wake_unroutable_parked();
    void refresh_retry_hint();
    void cancel_accepted_type(uint32_t ty);
    std::optional<bool> replay_is_queued(ReplayMarkerKey key) const;
    static void set_replay_queued(std::map<std::pair<RouterSideId, uint32_t>, ReliableTxState>& hop, std::map<uint64_t, std::unique_ptr<EndToEndReliableSent>>& end, ReplayMarkerKey key, bool queued);
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static std::optional<uint32_t> fair_bulk_owner(const RouterItem& data, uint8_t priority);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static std::optional<uint32_t> tx_bulk_owner(const TxQueued& item);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static std::optional<uint32_t> bulk_stream(const RouterItem& data);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static std::optional<uint32_t> tx_bulk_stream(const TxQueued& item);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static queue::ItemTag rx_fair_tag(const RouterRxItem& item);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static queue::ItemTag tx_fair_tag(const TxQueued& item);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    bool tag_fair_queues(bool allocate);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    admission_fairness::Loads bulk_loads(uint8_t priority);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    admission_fairness::Loads bulk_loads_with(uint8_t priority, bool allocate);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    std::pair<std::optional<uint32_t>, std::optional<QueueSummaries>> bulk_scan_victim(uint8_t priority, std::optional<uint32_t> incoming);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    std::optional<QueueSummaries> bulk_loads_scan(uint8_t priority, admission_fairness::Loads& loads);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static std::optional<std::optional<uint32_t>> single_owner_stream(const BulkVictimScan& scan, std::optional<uint32_t> incoming_stream);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    bool remove_bulk_victim(std::optional<std::pair<RouterQueueKind, size_t>> selected);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    admission_fairness::Loads bulk_loads_untagged(uint8_t priority) const;
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    void bulk_loads_untagged_into(uint8_t priority, admission_fairness::Loads& loads) const;
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    std::optional<uint32_t> competing_bulk_owner(uint32_t incoming, uint8_t priority);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    bool reclaim_bulk_from(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    bool reclaim_bulk_from_with(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream, bool allocate);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    std::optional<std::pair<RouterQueueKind, size_t>> bulk_victim(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    std::optional<std::pair<RouterQueueKind, size_t>> bulk_victim_with(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream, bool allocate);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    std::optional<std::pair<RouterQueueKind, size_t>> bulk_victim_tagged(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream) const;
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    static std::optional<std::pair<RouterQueueKind, size_t>> pick_bulk_victim(std::optional<std::pair<size_t, uint8_t>> rx, std::optional<std::pair<size_t, uint8_t>> tx);
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    std::optional<std::pair<RouterQueueKind, size_t>> bulk_victim_untagged(uint32_t owner, uint8_t priority, std::optional<uint32_t> incoming_stream) const;
#endif

    // ---- router/state_memory.rs ----
    static size_t topology_board_byte_cost(const discovery::TopologyBoardNode& board);
    static size_t discovery_sender_byte_cost(std::string_view sender, const DiscoverySenderState& state);
    static size_t discovery_route_byte_cost(RouterSideId side, const DiscoverySideState& route);
    size_t discovery_bytes_used() const;
    size_t reliable_rx_buffered_bytes() const;
    size_t reliable_rx_buffer_len() const;
    size_t side_chunk_bytes_used() const;
    bool discard_side_chunk(RouterSideId side, uint32_t id);
    bool reclaim_oldest_side_chunk(std::optional<std::pair<RouterSideId, uint32_t>> keep);
    bool reclaim_unannounced_incomplete_chunk();
    size_t side_chunk_admission_budget(size_t protected_bytes) const;
    Result<void> make_side_chunk_room(RouterSideId side, uint32_t id, uint16_t index, uint16_t total, size_t payload_len);
    size_t first_offer_bytes_used() const;
    size_t protected_metadata_bytes_used() const;
#if SEDSNET_FEATURE_STD
    size_t protected_metadata_bytes_with_schema(DynFnMut<size_t()> schema_bytes) const;
#endif
    size_t shared_queue_bytes_used() const;
    static bool classify_transmit_disposable(const TxQueued& item);
    static std::optional<size_t> transmit_eviction_candidate(const BoundedDeque<TxQueued>& queue);
    bool pop_shared_queue_item(RouterQueueKind preferred);
    std::optional<RouterQueueKind> lower_priority_shared_queue(uint8_t incoming_priority) const;
    Result<void> make_shared_queue_room(size_t incoming_cost, uint8_t incoming_priority, const RouterItem* _incoming);
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    Result<void> make_shared_queue_room_classified(size_t incoming_cost, uint8_t incoming_priority, const RouterItem* _incoming, std::optional<std::optional<uint32_t>> incoming_owner);
#endif
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
    Result<void> make_shared_queue_room_inner(size_t incoming_cost, uint8_t incoming_priority, const RouterItem* _incoming, std::optional<std::optional<uint32_t>> incoming_owner);
#else
    Result<void> make_shared_queue_room_inner(size_t incoming_cost, uint8_t incoming_priority, const RouterItem* _incoming);
#endif

    // ---- router/state_queues.rs ----
    size_t schema_growth_budget() const;
    void cancel_managed_refresh_side(RouterSideId side);
    Result<void> commit_discovery_route(RouterSideId side, DiscoverySideState route);
    void fit_discovery_budget();
    static std::optional<DataType> reliable_original_type(const TxQueued& item);
    static std::optional<DataType> ordered_original_type(const TxQueued& item);
    static std::optional<std::tuple<RouterSideId, uint32_t, uint32_t>> ordered_side_retry(const TxQueued& item);
    static bool ordered_side_retry_waits(const VecDeque<TxQueued>& queue, const TxQueued& item);
    bool ordered_side_retry_queued(RouterSideId side, uint32_t ty) const;
    std::optional<RouterRxItem> pop_received_fair();
    Result<void> push_received(RouterRxItem item);
    Result<void> push_transmit(TxQueued item);
    Result<void> push_transmit_classified(TxQueued item, std::optional<bool> disposable);
    void forget_rx_id(uint64_t id);
    Result<void> push_recent_rx(uint64_t id);
    Result<void> buffer_reliable_rx(RouterSideId side, DataType ty, uint32_t seq, SharedBytes bytes);

    // ---- router/state.rs (`impl payload_codec::QueueBudget for RouterInner`) ----
    size_t& codec_reserved();
    size_t codec_used() const;
    size_t codec_limit() const;

};

}  // namespace sedsnet::router
