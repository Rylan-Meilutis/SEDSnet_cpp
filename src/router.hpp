// Port of src/router.rs: the telemetry Router.
//
// Router with internal named sides (like Relay), plus local processing:
// - Sides are registered with per-side TX handlers (packed or packet).
// - RX is tagged by source side; route rules decide whether it is forwarded.
// - Local endpoint handlers process packets as before (no side parameter).
// - De-duplication remains packet-id based and side-agnostic.
//
// This header is the public face of the whole router (src/router.rs and
// src/router/**): it includes every router type header in dependency order
// and declares every `impl Router` method, grouped by the upstream file that
// defines it (`// ---- router/<file>.rs ----`). The body of a method from
// upstream src/router/<file>.rs goes in src/router/<file>.cpp; router.rs's
// own items are in src/router.cpp. See docs/ROUTER_PORT.md for the file map
// and the conventions (locking, callbacks, ownership).
#pragma once

#include "small_map.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "config.hpp"
#include "diagnostics.hpp"
#include "discovery.hpp"
#include "dyn_fn.hpp"
#include "endpoint_list.hpp"
#include "error.hpp"
#include "fec.hpp"
#include "lib.hpp"
#include "lock.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "payload_codec.hpp"
#include "queue.hpp"
#include "routing_config.hpp"
#include "side_transport.hpp"
#include "side_transport/frame.hpp"
#include "side_transport/template.hpp"
#include "wire_format.hpp"
#if SEDSNET_FEATURE_TIMESYNC
#include "timesync.hpp"
#include "timesync/network_time.hpp"
#include "timesync/status.hpp"
#include "timesync_discipline.hpp"
#endif

// The router type headers are complete only with this macro defined: the
// external headers above (routing_config.hpp) include router/side_transport.hpp
// for its profile types alone, before it.
#ifndef SEDSNET_ROUTER_TYPES
#define SEDSNET_ROUTER_TYPES 1
#endif

#include "router/common.hpp"
#include "router/constants.hpp"
#include "router/rust_sizes.hpp"
#include "router/side_transport.hpp"
#include "router/p2p_types.hpp"
#include "router/queue_items.hpp"
#include "router/handlers.hpp"
#include "router/reliable_state.hpp"
#include "router/bound_control.hpp"
#include "router/discovery_state.hpp"
#include "router/route_plan.hpp"
#include "router/side_stats.hpp"
#include "router/replay_window.hpp"
#include "router/admission.hpp"
#include "router/fec_side.hpp"
#include "router/batch_tx.hpp"
#include "router/isr_queue.hpp"
#include "router/timesync_v2.hpp"
#include "router/timesync_service.hpp"
#include "router/completion.hpp"
#include "router/state.hpp"
#include "router/config.hpp"
#include "router/e2e_backpressure.hpp"
#include "router/local_ordered.hpp"
#include "router/latest.hpp"
#include "router/logging.hpp"
#include "router/route_selection.hpp"
#include "router/prepared_managed.hpp"
#include "router/prepared_p2p.hpp"
#include "router/prepared_queue.hpp"
#include "router/targeted_packet.hpp"

namespace sedsnet::router {

/// `CONTROL_SLOW_LINK_CAPACITY_BPS`.
inline constexpr uint64_t CONTROL_SLOW_LINK_CAPACITY_BPS = 512;

/// `ROUTER_INSTANCE_SEQ`: per-process router instance counter, from 1.
inline std::atomic<uint32_t> ROUTER_INSTANCE_SEQ{1};

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
/// `#[cfg(all(test, feature = "std"))] fair_tag_test_switch`: makes victim
/// selection on this thread classify every queued item on the spot, for
/// differential tests of the tagged selection.
namespace fair_tag_test_switch {
inline thread_local bool DISABLED = false;
inline bool disabled() { return DISABLED; }
inline void set_disabled(bool disabled) { DISABLED = disabled; }
}  // namespace fair_tag_test_switch
#endif

#if SEDSNET_TEST_HOOKS
/// `#[cfg(test)] test_dispatch_counter`: queued transmit items handed to
/// dispatch on this thread.
namespace test_dispatch_counter {
inline thread_local uint64_t COUNT = 0;
inline void bump() { COUNT += 1; }
inline uint64_t take() {
    const uint64_t n = COUNT;
    COUNT = 0;
    return n;
}
}  // namespace test_dispatch_counter
#endif

/// `RemoteSidePlan`: `Target(Vec<RouterSideId>)` (its only variant).
struct RemoteSidePlan {
    std::vector<RouterSideId> target;
};

/// `DiscoveryCandidateMatch`.
struct DiscoveryCandidateMatch {
    RouterSideId side = 0;
    size_t overlap = 0;
    friend bool operator==(const DiscoveryCandidateMatch&, const DiscoveryCandidateMatch&) = default;
};

// ---- router.rs free functions (src/router.cpp) ----

/// `discovery_is_hop_local_advertisement`.
bool discovery_is_hop_local_advertisement(DataType ty, bool transparent);
/// Check if any of the provided endpoints require remote forwarding when
/// discovery is unavailable (`has_nonlocal_endpoint`).
bool has_nonlocal_endpoint(std::span<const DataEndpoint> eps, const ActiveRoutingConfig& cfg);
/// `force_remote_for_type`.
bool force_remote_for_type(DataType ty);
/// `is_internal_control_type`.
bool is_internal_control_type(DataType ty);
/// Helper function to call a handler with retries and error handling
/// (`with_retries`).
Result<void> with_retries(const Router& self, DataEndpoint dest, const RouterItem& data, const Packet* pkt_for_ctx,
                          const wire_format::TelemetryEnvelope* env_for_ctx, bool called_from_queue,
                          DynFnMut<Result<void>()> run);

/// Telemetry Router for handling incoming and outgoing telemetry packets
/// (`Router`). Supports queuing, processing, and dispatching to local
/// endpoint handlers. Thread-safe via internal locking.
///
/// Every `&self` method is a `const` member: the router's mutable state sits
/// behind its `RouterMutex`es and atomics (interior mutability), exactly as
/// upstream. Fields are public so the router's helper types (guards,
/// `RouterInner` code) can reach them like upstream's module-private fields.
class Router {
public:
    Router(const Router&) = delete;
    Router& operator=(const Router&) = delete;
    Router(Router&&) = delete;
    Router& operator=(Router&&) = delete;
    ~Router();

    // ---- router/side_events.rs (associated constants) ----
    static constexpr std::string_view END_TO_END_ACK_SENDER = "E2EACK";
    static constexpr std::string_view END_TO_END_ACK_PREFIX = "E2EACK:";

    // ======================== fields (router.rs) ========================
#if SEDSNET_FEATURE_STD
    lock::RouterMutex<std::vector<std::weak_ptr<TrackerInner>>> retry_trackers;
#endif
    /// `sender` (renamed: the name is taken by the public `sender()`).
    lock::RouterMutex<SharedStr> sender_;
    ActiveRoutingConfig cfg;
    lock::RouterMutex<RouterInner> state;
    std::unique_ptr<IsrRxQueue> isr_rx_queue;
#if !SEDSNET_FEATURE_STD
    mutable lock::ReentryGate side_tx_gate;
#else
    mutable lock::SideTxActivity side_tx_activity;
    mutable std::atomic<size_t> active_queued_tx{0};
#endif
    std::shared_ptr<Clock> clock;
    /// Lock-free view of the managed-variable registry (see `ManagedTypes`).
    std::shared_ptr<std::atomic<uint32_t>> managed_filter;
#if SEDSNET_FEATURE_TIMESYNC
    std::unique_ptr<lock::RouterMutex<TimeSyncRuntime>> timesync;
    /// Side and transmit-mark slot of a time sync frame being handed to a
    /// side callback (`side << 8 | slot + 1`), 0 when none.
    mutable std::atomic<size_t> timesync_tx_arm{0};
    /// Network time-base epoch, mirrored from the time sync runtime for
    /// stamping packets without its lock.
    std::shared_ptr<std::atomic<uint16_t>> timesync_epoch;
    /// Newest plausible-UTC stamp heard on any received packet, for judging
    /// stamps while this node has no network time of its own.
    HeardStamp timesync_heard;
#endif
#if SEDSNET_FEC_RX
    /// Sides sending FEC repairs and sides receiving them.
    mutable FecSideFlags fec_flags;
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    /// Whether any side has a delta batch waiting (one load per pass).
    mutable std::atomic<bool> batch_pending{false};
    /// Bit `type id % 32` set while a frame of that type may wait in some
    /// side's batch.
    mutable std::atomic<uint32_t> batch_types{0};
#endif
    /// Boot epoch stamped on every reliable frame this router originates.
    uint16_t origin_epoch = 0;
    /// Last origin sequence stamped (see `wire_format::ReliableOrigin`).
    mutable std::atomic<uint32_t> origin_seq{0};

    // ======================== methods ========================
    // ---- router/addressing.rs ----
    static Result<uint64_t> decode_end_to_end_reliable_ack(std::span<const uint8_t> payload);
    static uint64_t sender_hash(std::string_view sender);
    static NodeAddress fallback_address_for_hostname(std::string_view hostname);
    static std::string canonical_sender_locked(const RouterInner& st, std::string_view sender);
    static std::optional<std::string> hostname_for_address_locked(const RouterInner& st, NodeAddress address);
    static std::optional<std::string_view> hostname_for_address_borrowed_locked(const RouterInner& st, NodeAddress address);
    static AddressAssignmentMode address_mode_from_code(uint8_t mode, NodeAddress requested);
    static std::tuple<uint8_t, uint64_t, uint64_t> address_winner_pref(const AddressBookEntry& entry);
    static std::pair<uint64_t, uint64_t> identity_winner_pref(const AddressBookEntry& entry);
    static NodeAddress allocate_free_address_locked(const RouterInner& st, NodeAddress seed);
    static std::string unique_hostname_locked(const RouterInner& st, std::string_view base, uint64_t owner_hash);
    Result<AddressChange> update_local_identity_locked(RouterInner& st, AddressBookEntry local, AddressChangeReason reason, std::unique_ptr<AddressBookEntry> spare) const;
    Result<void> notify_address_change(AddressChange change) const;
    discovery::AddressAdvertisement local_address_advertisement(std::vector<DataEndpoint> reachable_endpoints, std::vector<DataType> reachable_network_variables, std::vector<std::string> reachable_timesync_sources, discovery::LinkCapabilities link_capabilities, uint8_t state) const;
    static Result<PreparedAddressRecords> prepare_address_record(const RouterInner& st, const discovery::AddressAdvertisement& ad, uint64_t now_ms);
#if (SEDSNET_FEATURE_TIMESYNC && SEDSNET_TEST_HOOKS)
    Result<bool> ingest_address_advertisement(discovery::AddressAdvertisement ad) const;
#endif
    Result<bool> ingest_prepared_address(discovery::AddressAdvertisement ad, PreparedAddressRecords prepared) const;
    static bool is_end_to_end_ack_sender(std::string_view sender);
    static std::optional<uint64_t> decode_end_to_end_ack_sender_hash(std::string_view sender);
    static std::optional<uint64_t> end_to_end_ack_sender_hash(const Packet& pkt);
    static bool is_end_to_end_ack_packet(const Packet& pkt);
    std::string encode_end_to_end_ack_sender() const;
    bool is_end_to_end_destination_sender(std::string_view sender) const;

    // ---- router/batch_tx.rs ----
#if SEDSNET_FEATURE_BATCH_DELTA
    bool batch_wanted(const SideTxAdmission& admission, DataType ty, uint8_t priority, EgressService service) const;
    Result<void> batch_before_direct(const SideTxAdmission& admission, const RouterTxHandlerFn& handler, DataType ty) const;
    Result<void> batch_flush_for_type(const SideTxAdmission& admission, const RouterTxHandlerFn& handler, DataType ty) const;
    PackedFrameOutcome batch_or_offer(const SideTxAdmission& admission, const RouterTxHandlerFn& handler, SharedBytes frame, PackedFrameOffer offer, bool& admitted) const;
    Result<bool> batch_offer(const SideTxAdmission& admission, const RouterTxHandlerFn& handler, const SharedBytes& frame, DataType ty, uint8_t priority) const;
    Result<void> batch_flush_side(const SideTxAdmission& admission, const RouterTxHandlerFn& handler) const;
    void batch_note_waiting_locked(const RouterInner& st) const;
    Expected<void, std::pair<TelemetryError, size_t>> batch_send(const SideTxAdmission& admission, const RouterTxHandlerFn& handler, const PendingBatch& pending) const;
    void batch_flush_due() const;
    void batch_flush_matching(bool all) const;
    void flush_side_batches() const;
    size_t side_batch_pending(RouterSideId side) const;
    std::optional<uint64_t> next_batch_deadline_ms() const;
#endif  // SEDSNET_FEATURE_BATCH_DELTA

    // ---- router/bound_control.rs ----
    static bool same_control_side_owner(const RouterTxHandlerFn& left, const RouterTxHandlerFn& right);
    uint64_t bound_schema_publisher_hash(std::string_view sender) const;
    Result<uint64_t> reserve_bound_control_mode(RouterSideId side, DataType ty, const RouterTxHandlerFn& binding) const;
    Result<void> receive_bound_control(RouterSideId side, DataType ty, const SharedBytes& bytes, bool called_from_queue, const RouterTxHandlerFn& binding) const;
    Result<void> commit_bound_control_receipt(RouterSideId side, DataType ty, uint64_t token, const RouterTxHandlerFn& binding, RouterItem ack, uint8_t priority) const;
    Result<bool> retire_bound_control_hop_receipt(RouterSideId side, const Packet& receipt, uint64_t packet_id) const;
    Result<bool> retire_bound_control_hop_type(RouterSideId side, DataType ty, uint64_t publisher, uint64_t packet_id) const;

    // ---- router/completion.rs ----
#if SEDSNET_FEATURE_STD
    Result<std::pair<RouterSideId, RetryTracker>> add_side_packed_leased_with_priority_and_options(std::string_view name, ArcFn<Result<void>(PackedWriteLease, uint8_t)> tx, RouterSideOptions options, RetryTrackerLimits limits) const;
    uint64_t retry_birth() const;
    std::pair<std::vector<std::pair<uint64_t, uint64_t>>, std::vector<uint64_t>> retry_write_progress() const;
    IntentGuard retry_queued_intent(std::optional<TxClaim> claim) const;
    IntentGuard retry_intent(std::optional<uint64_t> parent, bool retry) const;
    void invalidate_retry_side(RouterSideId side) const;
    void retire_completed_writes(uint64_t id, const EndToEndReliableSent& completed, uint64_t cutoff) const;
#endif  // SEDSNET_FEATURE_STD

    // ---- router/construct.rs ----
    /// `Router::new_with_clock` as a constructor: the C++ `Router` is neither
    /// copyable nor movable (it owns mutexes and atomics), so construction
    /// happens in place.
    Router(RouterConfig cfg, std::unique_ptr<Clock> clock);
    /// Everything `new_with_clock` computes before building the router
    /// (defined in router/construct.cpp), so no lock is taken while
    /// constructing, as upstream.
    struct ConstructParts;
    explicit Router(ConstructParts&& parts);
#if SEDSNET_FEATURE_STD
    /// `Router::new`: a shared router with an internal monotonic clock
    /// (upstream owners hold `Arc<Router>`).
    static std::shared_ptr<Router> make(RouterConfig cfg);
#endif
    /// `Router::new_with_clock`, shared.
    static std::shared_ptr<Router> new_with_clock(RouterConfig cfg, std::unique_ptr<Clock> clock);

    // ---- router/discovery_announce.rs ----
    void note_heard_sender(std::string_view sender, std::optional<RouterSideId> src) const;
    void note_heard_address(uint32_t address, std::optional<RouterSideId> src) const;
    void note_heard_name(uint64_t name, std::optional<RouterSideId> src) const;
    Result<bool> poll_discovery_announce() const;
    Result<bool> learn_discovery_packet(const Packet& pkt, std::optional<RouterSideId> src, bool called_from_queue) const;

    // ---- router/discovery_keepalive.rs ----
    Result<bool> refresh_known_discovery_liveness(const Packet& pkt, RouterSideId side) const;
    Result<bool> refresh_known_address_payload(std::span<const uint8_t> payload, RouterSideId side, uint32_t observed_source) const;
    static void reconcile_unresolved_hop_alias_locked(RouterInner& st, RouterSideId side, std::tuple<std::string_view, uint32_t, uint64_t> identity, uint32_t observed_source, uint64_t now, const RouterTxHandlerFn& binding);
    Result<void> queue_pressure_keepalives(std::optional<RouterSideId> requested_side) const;
    Result<void> emit_discovery_snapshot(bool called_from_queue, bool include_schema, bool include_topology, bool skip_in_flight_sides) const;
    Result<void> emit_discovery_snapshot_on_side(bool called_from_queue, bool include_schema, bool include_topology, bool skip_in_flight_sides, std::optional<RouterSideId> requested_side) const;

    // ---- router/discovery_learn.rs ----
    Result<bool> learn_discovery_packet_with_get_admission(const Packet& pkt, std::optional<RouterSideId> src, bool called_from_queue, bool& get_admitted) const;

    // ---- router/discovery_snapshot.rs ----
    Result<void> emit_discovery_snapshot_on_side_claimed(bool called_from_queue, bool include_schema, bool include_topology, bool skip_in_flight_sides, std::optional<RouterSideId> requested_side, std::optional<uint64_t> prefix_claim) const;
    Result<void> emit_discovery_prefix_item(RouterTxItem item, bool ignore_local, bool called_from_queue, std::optional<std::pair<RouterSideId, uint64_t>> claim) const;
    Result<void> queue_discovery_announce(bool include_schema, bool skip_in_flight_sides) const;

    // ---- router/discovery_topology.rs ----
    std::vector<DataEndpoint> local_discovery_endpoints(const RouterInner& st) const;
#if !SEDSNET_FEATURE_TIMESYNC
    std::vector<std::string> local_discovery_timesync_sources(uint64_t _now_ms) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    std::vector<std::string> local_discovery_timesync_sources(uint64_t now_ms) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    Result<std::optional<std::string>> preferred_timesync_route_source(const RouterItem& data, DataType ty) const;
#endif
    static void note_discovery_topology_change_locked(RouterInner& st, uint64_t now_ms);
    static discovery::TopologyBoardNode& sender_topology_board_mut(DiscoverySenderState& sender_state, std::string_view sender_id);
    static void refresh_sender_topology_state(DiscoverySenderState& sender_state);
    static void recompute_discovery_side_state(DiscoverySideState& route);
    discovery::TopologyBoardNode local_discovery_topology_board(const RouterInner& st, uint64_t now_ms, bool link_local_enabled) const;
    std::vector<discovery::TopologyBoardNode> advertised_discovery_topology_for_link_locked(const RouterInner& st, uint64_t now_ms, bool link_local_enabled, std::optional<RouterSideId> exclude_side) const;
    static Result<bool> remove_discovery_peer_locked(RouterInner& st, std::string_view leaving);
    static bool prune_discovery_routes_locked(RouterInner& st, uint64_t now_ms);
    std::pair<std::vector<DataEndpoint>, std::vector<std::string>> advertised_summaries_from_topology_locked(const RouterInner& st, uint64_t now_ms, bool link_local_enabled, std::optional<RouterSideId> exclude_side, std::span<const discovery::TopologyBoardNode> topology) const;
    std::vector<DataEndpoint> advertised_discovery_endpoints_for_link_locked(const RouterInner& st, uint64_t now_ms, bool link_local_enabled, std::optional<RouterSideId> exclude_side) const;
    std::vector<std::string> advertised_discovery_timesync_sources_for_link_locked(const RouterInner& st, uint64_t now_ms, std::optional<RouterSideId> exclude_side) const;
    std::vector<DataType> advertised_network_variables_for_link_locked(const RouterInner& st, uint64_t now_ms, std::optional<RouterSideId> exclude_side) const;
    std::optional<std::string_view> preferred_discovery_master_present_locked(const RouterInner& st, uint64_t now_ms) const;
    std::string discovery_master_sender_locked(const RouterInner& st, uint64_t now_ms) const;
#if SEDSNET_FEATURE_TIMESYNC
    static bool side_is_slow_control_link_locked(const RouterInner& st, RouterSideId side_id, uint64_t now_ms);
#endif
    static std::optional<DiscoveryAdvertiseLevel> discovery_level_for_side_locked(RouterInner& st, RouterSideId side_id, uint64_t now_ms);
#if SEDSNET_FEATURE_TIMESYNC
    static bool is_timesync_type(DataType ty);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static bool timesync_allowed_for_side_locked(const RouterInner& st, RouterSideId side_id, DataType ty, uint64_t now_ms);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static std::vector<RouterSideId> filter_timesync_sides_locked(const RouterInner& st, DataType ty, uint64_t now_ms, std::vector<RouterSideId> sides);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static std::vector<DiscoveryCandidateMatch> filter_timesync_matches_locked(const RouterInner& st, DataType ty, uint64_t now_ms, std::vector<DiscoveryCandidateMatch> matches);
#endif

    // ---- router/e2e_ack.rs ----
    Result<void> release_ordered_successors() const;
    Result<void> reconcile_end_to_end_reliable_destinations_locked(RouterInner& st) const;
    OrdMap<uint64_t, RouterSideId> active_end_to_end_destinations_locked(const RouterInner& st) const;
    static bool side_supports_end_to_end_tracking_locked(const RouterInner& st, RouterSideId side);
    static size_t frozen_owner_count(const RouterItem& data);
    void filter_trackable_end_to_end_destinations_locked(const RouterInner& st, DataType ty, OrdMap<uint64_t, RouterSideId>& pending, bool frozen) const;
    bool side_has_multiple_announcers_locked(const RouterInner& st, RouterSideId side, uint64_t now_ms) const;
    Result<void> queue_end_to_end_reliable_ack_for_packet_id(uint64_t packet_id, std::string_view original_sender, bool called_from_queue) const;
    Result<RouterItem> build_end_to_end_ack_data(uint64_t packet_id, uint64_t original_sender_hash) const;
    Result<void> queue_admitted_end_to_end_ack(uint64_t packet_id, std::string_view original_sender, bool called_from_queue, const ReliableLocalAdmissionGuard* admission) const;
    Result<void> queue_end_to_end_reliable_ack_for_sender_hash(uint64_t packet_id, uint64_t original_sender_hash, bool called_from_queue) const;
    Result<void> emit_internal_tx(RouterTxItem item, bool ignore_local, bool called_from_queue) const;
    Result<void> emit_internal_tx_with_priority(RouterTxItem item, bool ignore_local, uint8_t priority, bool called_from_queue) const;
    Result<void> queue_end_to_end_reliable_retransmit(uint64_t packet_id) const;
    std::optional<std::tuple<RouterItem, std::vector<RouterSideId>, bool>> end_to_end_retransmit_sides(uint64_t packet_id) const;

    // ---- router/e2e_backpressure.rs ----
    std::optional<ParentLease> lease_e2e_send(std::optional<uint64_t> id) const;
    static bool e2e_child_owned(const BoundedDeque<TxQueued>& queue, size_t side, uint64_t parent);
    Result<void> enqueue_e2e_child(RouterTxItem item, uint8_t priority, uint64_t parent, std::optional<payload_codec::QueueReservation<RouterInner>>& reservation) const;
    Result<void> restore_e2e_child_claim(TxClaim claim) const;
    Result<void> finish_e2e_child_claim(TxClaim claim, uint64_t parent, const DispatchContext& context, bool ok) const;
    Result<void> prepare_e2e_child_for_send(TxClaim claim, size_t side, RouterItem& data) const;

    // ---- router/e2e_destinations.rs ----
    static void remember_end_to_end_reliable_tx_locked(RouterInner& st, uint64_t packet_id);
    Result<OrdMap<uint64_t, RouterSideId>> expected_end_to_end_destinations_locked(const RouterInner& st, const RouterItem& data, std::optional<RouterSideId> exclude, bool managed, bool resolve_proxy_segment) const;
    std::vector<DiscoveryCandidateMatch> discovered_route_candidates_locked(const RouterInner& st, std::optional<RouterSideId> exclude, DataType ty, std::span<const DataEndpoint> eps, wire_format::TargetSenderSet target_senders, bool prefer_nonlocal, std::optional<std::string_view> preferred_timesync_source) const;
    static void retain_shortest_discovery_candidates_locked(const RouterInner& st, std::vector<DiscoveryCandidateMatch>& matches, std::span<const DataEndpoint> endpoints, wire_format::TargetSenderSet target_senders, uint64_t now_ms);
    std::vector<RouterSideId> select_endpoint_role_sides_locked(RouterInner& st, std::optional<RouterSideId> exclude, std::span<const DataEndpoint> endpoints, std::span<const DiscoveryCandidateMatch> matches, uint64_t now_ms, FrameHint hint) const;
    std::vector<RouterSideId> select_discovered_candidate_sides_locked(RouterInner& st, std::pair<const RouterItem&, DataType> packet, std::optional<RouterSideId> exclude, wire_format::TargetSenderSet target_senders, bool prefer_best_overlap, std::vector<DiscoveryCandidateMatch> matches) const;
    static void note_end_to_end_acked_destination_locked(RouterInner& st, uint64_t packet_id, uint64_t sender_hash);

    // ---- router/fec_side.rs ----
#if !SEDSNET_FEATURE_FEC
    void fec_flush_due() const;
#endif
#if !SEDSNET_FEATURE_FEC
    FecReplayGuard fec_replay_guard(RouterSideId _side) const;
#endif
#if !SEDSNET_FEC_RX
    void fec_side_added(RouterInner& _st, RouterSideId _side) const;
#endif
#if !SEDSNET_FEC_RX
    void fec_side_removed(RouterInner& _st, RouterSideId _side) const;
#endif
#if !SEDSNET_FEC_RX
    void fec_note_peer_capabilities(RouterInner& _st, RouterSideId _side, uint32_t _flags) const;
#endif
#if !SEDSNET_FEATURE_FEC
    discovery::LinkCapabilities side_link_capabilities(const RouterSideOptions& opts) const;
#endif
#if SEDSNET_FEC_RX
    void fec_refresh_flags(const RouterInner& st, RouterSideId side) const;
#endif
#if SEDSNET_FEC_RX
    void fec_side_added(RouterInner& st, RouterSideId side) const;
#endif
#if SEDSNET_FEC_RX
    void fec_side_removed(RouterInner& st, RouterSideId side) const;
#endif
#if SEDSNET_FEC_RX
    void fec_note_peer_capabilities(RouterInner& st, RouterSideId side, uint32_t flags) const;
#endif
#if SEDSNET_FEC_RX
    void fec_arm_rx(RouterInner& st, RouterSideId side) const;
#endif
#if SEDSNET_FEC_RX
    bool fec_isr_rx(const RouterRxItem& item) const;
#endif
#if SEDSNET_FEC_RX
    bool fec_rx(RouterSideId side, std::span<const uint8_t> bytes, bool queued) const;
#endif
#if SEDSNET_FEC_RX
    bool fec_rx_slow(RouterSideId side, std::span<const uint8_t> bytes, bool queued) const;
#endif
#if SEDSNET_FEC_RX
    template <class T> Result<T> fec_side_locked(RouterSideId side, DynFnMut<T(RouterInner&, const RouterSideOptions&)> f) const;
#endif
#if SEDSNET_FEC_RX
    Result<fec::FecStats> fec_side_stats(RouterSideId side) const;
#endif
#if SEDSNET_FEATURE_FEC
    discovery::LinkCapabilities side_link_capabilities(const RouterSideOptions& opts) const;
#endif
#if SEDSNET_FEATURE_FEC
    std::optional<FecReplayGuard> fec_replay_guard(RouterSideId side) const;
#endif
#if SEDSNET_FEATURE_FEC
    std::optional<FecReplayGuard> fec_replay_mark(RouterSideId side) const;
#endif
#if SEDSNET_FEATURE_FEC
    void fec_after_tx(RouterSideId side, const RouterTxHandlerFn& handler, std::span<const uint8_t> bytes, uint8_t priority) const;
#endif
#if SEDSNET_FEATURE_FEC
    void fec_protect_locked(RouterInner& st, RouterSideId side, FecTx tx, std::span<const uint8_t> frame, uint64_t now, bool skip_replay, Repairs& out) const;
#endif
#if SEDSNET_FEATURE_FEC
    void fec_after_tx_slow(RouterSideId side, const RouterTxHandlerFn& handler, std::span<const uint8_t> bytes, uint8_t priority) const;
#endif
#if SEDSNET_FEATURE_FEC
    void fec_note_repair_sent(RouterSideId side, size_t bytes) const;
#endif
#if SEDSNET_FEATURE_FEC
    static Result<void> fec_send_raw(const RouterTxHandlerFn& handler, std::span<const uint8_t> bytes, uint8_t priority);
#endif
#if SEDSNET_FEATURE_FEC
    void fec_flush_due() const;
#endif
#if SEDSNET_FEATURE_FEC
    void fec_flush_due_slow() const;
#endif
#if SEDSNET_FEATURE_FEC
    void set_fec_enabled(bool enabled) const;
#endif
#if SEDSNET_FEATURE_FEC
    bool fec_enabled() const;
#endif
#if SEDSNET_FEATURE_FEC
    Result<void> set_side_fec(RouterSideId side, fec::FecParams params) const;
#endif
#if SEDSNET_FEATURE_FEC
    Result<fec::FecParams> side_fec(RouterSideId side) const;
#endif
#if SEDSNET_FEATURE_FEC
    Result<void> set_side_fec_loss_hint(RouterSideId side, std::optional<uint16_t> loss_permille) const;
#endif
#if SEDSNET_FEATURE_FEC
    Result<void> fec_protect_frame(RouterSideId side, std::span<const uint8_t> frame, DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const;
#endif
#if SEDSNET_FEATURE_FEC
    Result<void> fec_flush_side(RouterSideId side, bool force, DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const;
#endif

    // ---- router/forwarded_receipts.rs ----
    Result<void> replay_forwarded_receipts(const RouterItem& data, RouterSideId src, bool called_from_queue) const;
    bool relayed_frame_satisfied(RouterSideId side, std::span<const uint8_t> frame) const;
    bool relayed_copy_satisfied(RouterSideId side, const RouterItem& data, DataType ty) const;
    std::vector<RouterSideId> filter_end_to_end_satisfied_sides_locked(const RouterInner& st, const RouterItem& data, std::vector<RouterSideId> sides, std::span<const DataEndpoint> eps, DataType ty) const;
    void reconcile_forwarded_receipts_locked(RouterInner& st) const;
    Result<bool> register_end_to_end_reliable_tx(const RouterItem& data, std::optional<OrdMap<uint64_t, RouterSideId>> destinations) const;
#if SEDSNET_FEATURE_STD
    static bool is_urgent_item(const RouterItem& data);
#endif
    Result<bool> complete_reliable(uint64_t packet_id) const;

    // ---- router/hop_offer.rs ----
    Result<std::optional<SharedBytes>> encode_hop_owner(RouterItem data, DataType ty, uint8_t flags, uint32_t seq) const;
    Result<void> complete_hop_offer(RouterSideId side, DataType ty, uint32_t seq, const SharedBytes& bytes, const Result<void>& result, bool replay) const;
    Result<void> send_reliable_to_admitted_side_impl(const SideTxAdmission& admission, RouterItem data, bool relayed, bool& admitted, EgressService service) const;
    static bool same_hop_side_owner(const RouterTxHandlerFn& left, const RouterTxHandlerFn& right);
    template <class T> Result<T> run_side_chunk_transfer(RouterSideId side, uint64_t key, bool history_dependent, EgressService service, DynFnMut<Result<T>(size_t&)> send) const;
    PackedFrameOutcome offer_packed_side_frames(const SideTxAdmission& admission, const RouterTxHandlerFn& handler, side_transport::SideTransportFrames frames, PackedFrameOffer offer, bool& admitted) const;

    // ---- router/ingress.rs ----
    std::optional<wire_format::RoutingFrameInfo> refresh_ingress_peer_liveness(RouterSideId side, std::span<const uint8_t> bytes) const;
    void refresh_peer_liveness(RouterSideId side, uint32_t address) const;
    static void refresh_peer_liveness_locked(RouterInner& st, RouterSideId side, uint32_t address, uint64_t now);
    Result<bool> consume_known_packed_topology(RouterSideId side, std::span<const uint8_t> bytes) const;
#if !SEDSNET_FEATURE_STD
    Result<bool> consume_known_packed_schema(RouterSideId side, std::span<const uint8_t> bytes) const;
#endif
    template <class T> Result<T> decode_required_schema(DynFnMut<Result<T>()> decode) const;
#if !SEDSNET_FEATURE_STD
    Result<void> merge_schema_changes(std::span<const uint8_t> payload) const;
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_INGRESS_TARGET_FILTER)
    bool targets_only_ingress(RouterSideId side, const wire_format::RoutingFrameInfo& frame) const;
#endif
    Result<bool> cached_transit_ready(RouterSideId side, std::span<const uint8_t> bytes, const wire_format::RoutingFrameInfo* view) const;
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    bool reclaim_for_receive(std::span<const uint8_t> bytes, std::optional<std::pair<uint32_t, uint8_t>>& victim) const;
#endif
#if (SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION)
    bool reclaim_for_incoming(uint32_t incoming, uint8_t priority, std::optional<std::pair<uint32_t, uint8_t>>& victim) const;
#endif
    Result<void> admit_received_frame(RouterSideId side, std::span<const uint8_t> bytes) const;
    Result<void> admit_received_frame_with_view(RouterSideId side, std::span<const uint8_t> bytes, const wire_format::RoutingFrameInfo* view) const;
    Result<bool> consume_known_packed_discovery(RouterSideId side, std::span<const uint8_t> bytes) const;

    // ---- router/internal_packets.rs ----
    Result<bool> handle_internal_reliable_packet(const Packet& pkt, std::optional<RouterSideId> src, bool called_from_queue) const;
    Result<void> forward_requested_managed_observation(const RouterRxItem& item, bool duplicate, DataType ty) const;

    // ---- router/item_routing.rs ----
    static Result<std::pair<DataType, uint8_t>> item_type_priority(const RouterItem& data);
    static std::pair<DataType, uint8_t> packed_type_priority(std::span<const uint8_t> bytes, const wire_format::RoutingFrameInfo& frame);
    static Result<uint8_t> router_item_priority(const RouterItem& data);
    Result<std::pair<DataType, uint8_t>> item_service_type_priority(const RouterItem& data) const;
    Result<uint8_t> item_service_priority(const RouterItem& data) const;
    static uint8_t router_item_priority_bumped(DataType ty);
    static bool is_transient_tx_error(const TelemetryError& err);
#if SEDSNET_FEATURE_TIMESYNC
    static bool timesync_has_usable_time_locked(const TimeSyncRuntime& st, uint64_t now_mono_ns);
#endif
    Result<void> relay_send(RouterItem data, std::optional<RouterSideId> src, bool called_from_queue) const;
    Result<std::pair<EndpointList, DataType>> item_route_info(const RouterItem& data) const;
    Result<Packet> unpack_packet_for_role(std::span<const uint8_t> bytes) const;
    static Result<DataType> item_data_type(const RouterItem& data);
    bool e2e_crypto_supported() const;
    bool should_require_e2e_for_type(DataType ty) const;
    Result<void> ensure_e2e_policy_supported_for_type(DataType ty) const;
    Result<void> ensure_e2e_egress_supported(DataType ty, const RouterItem& data) const;
    std::optional<wire_format::E2eSealConfig> e2e_seal_config_for_type(DataType ty) const;
    Result<SharedBytes> pack_packet_for_router(const Packet& pkt, std::optional<wire_format::ReliableHeader> reliable) const;
    Result<SharedBytes> pack_packet_for_contract(const Packet& pkt, std::optional<wire_format::ReliableHeader> reliable, std::optional<MessageElement> shape, std::span<const uint64_t> target_senders) const;
    Result<SharedBytes> prepare_packed_for_remote(SharedBytes bytes, std::optional<std::optional<wire_format::ReliableHeader>> reliable_override) const;
    Result<bool> item_requires_end_to_end_tracking(const RouterItem& data, DataType ty) const;
    Result<wire_format::TargetSenderSet> item_target_senders(const RouterItem& data) const;
    Result<bool> item_targets_another_sender(const RouterItem& data) const;
    Result<bool> item_targets_local_sender(const RouterItem& data) const;
    Result<bool> item_targets_router_as_intermediate_hop(const RouterItem& data, std::span<const DataEndpoint> endpoints) const;
    Result<std::optional<RouterItem>> clear_intermediate_hop_targets(RouterItem data, bool called_from_queue) const;
    static bool side_matches_target_senders_locked(const RouterInner& st, RouterSideId side, wire_format::TargetSenderSet target_senders, uint64_t now_ms);
    Result<RouterItem> attach_wire_contract_to_item(RouterItem data, std::span<const uint64_t> target_senders) const;
    static bool endpoints_are_link_local_only(std::span<const DataEndpoint> eps);
    Result<bool> should_route_remote(const RouterItem& data, std::optional<RouterSideId> exclude) const;
    static bool has_explicit_route_policy_locked(const RouterInner& st, std::optional<RouterSideId> src, DataType ty);
    Result<RemoteSidePlan> remote_side_plan(const RouterItem& data, std::optional<RouterSideId> exclude) const;

    // ---- router/latest.rs ----
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    Result<bool> queue_latest_egress(RouterSideId side, std::optional<RouterSideId> src, const RouterItem& data) const;
    Result<bool> enqueue_latest_egress(RouterSideId side, std::optional<RouterSideId> src, const RouterItem& data) const;
#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS

    // ---- router/local_ordered.rs ----
    Result<bool> local_ordered_candidate(const RouterItem& data, DataType ty) const;
    static TelemetryError local_ordered_retired();
    Result<void> dispatch_local_side_work(RouterTxItem item, DispatchContext& context, bool called_from_queue) const;
    Result<void> dispatch_direct_local_ordered(RouterItem data, bool ignore_local) const;
    static size_t side_row_cost(const TxQueued& row);
    Result<std::optional<std::vector<std::pair<RouterTxItem, TxClaim>>>> admit_local_ordered_group(const RouterItem& data, std::span<const RouterSideId> sides, TxClaim claim, std::optional<uint64_t> since) const;
    Result<void> dispatch_local_ordered_group(RouterItem data, std::span<const RouterSideId> sides, DispatchContext& context, bool called_from_queue) const;
    Result<void> expire_local_ordered_claim(DataType ty, uint64_t since, TxClaim claim) const;
    Result<void> send_local_ordered_side(RouterSideId side, RouterItem data, DispatchContext& context, bool called_from_queue) const;
    Result<void> finish_local_ordered_claim(TxClaim claim, const DispatchContext& context, Result<void> result) const;

    // ---- router/memory_stats.rs ----
    bool has_queued_work() const;
    bool queues_empty() const;
    std::array<uint32_t, 16> queue_counters() const;
    std::array<uint32_t, 16> memory_counters() const;
    std::string export_memory_layout_json() const;
    static uint64_t get_hash(const RouterItem& item);
    void remove_pkt_id(const RouterItem& item) const;
    std::optional<RemoteOrigin> item_remote_origin(const RouterItem& item) const;
    Result<bool> is_duplicate_pkt(const RouterItem& item) const;
    Result<bool> is_duplicate_local_pkt(const RouterItem& item) const;
    Result<ReplayVerdict> rx_dedupe_with_origin(const RouterItem& item, std::optional<RemoteOrigin> remote) const;
    Result<bool> is_duplicate_packet_id(uint64_t id) const;
    static uint64_t e2e_rx_window_ms();
    Result<bool> is_duplicate_packet_id_windowed(uint64_t id, bool windowed) const;

    // ---- router/network_time.rs ----
#if SEDSNET_FEATURE_TIMESYNC
    uint64_t monotonic_now_ns() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    uint64_t monotonic_now_ms() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void refresh_timesync_state(uint64_t now_mono_ms) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static void timesync_steer_projected_locked(TimeSyncRuntime& st, const timesync::TimeSyncSource& remote, uint64_t now_mono_ms, uint64_t now_mono_ns);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void update_network_time_source(std::string_view source, uint64_t priority, timesync::PartialNetworkTime time, std::optional<uint64_t> ttl_ms) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_time(timesync::PartialNetworkTime time) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    Result<void> try_set_local_network_time(timesync::PartialNetworkTime time) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void clear_local_network_time() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_date(int32_t year, uint8_t month, uint8_t day) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_time_hm(uint8_t hour, uint8_t minute) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_time_hms(uint8_t hour, uint8_t minute, uint8_t second) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_time_hms_millis(uint8_t hour, uint8_t minute, uint8_t second, uint16_t millisecond) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_time_hms_nanos(uint8_t hour, uint8_t minute, uint8_t second, uint32_t nanosecond) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_datetime(int32_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute, uint8_t second) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_datetime_millis(int32_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute, uint8_t second, uint16_t millisecond) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_local_network_datetime_nanos(int32_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute, uint8_t second, uint32_t nanosecond) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void clear_network_time_source(std::string_view source) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    void set_timesync_config(std::optional<timesync::TimeSyncConfig> cfg) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    std::optional<timesync::NetworkTimeReading> network_time() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    std::optional<uint64_t> network_time_ms() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    uint64_t packet_timestamp_ms() const;
#endif
#if !SEDSNET_FEATURE_TIMESYNC
    uint64_t packet_timestamp_ms() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    std::pair<uint64_t, uint16_t> packet_stamp() const;
#endif
#if !SEDSNET_FEATURE_TIMESYNC
    std::pair<uint64_t, uint16_t> packet_stamp() const;
#endif
    uint16_t packet_epoch() const;
#if SEDSNET_FEATURE_TIMESYNC
    Result<void> queue_internal_timesync_request(uint64_t seq, uint64_t t1_mono_ms, bool called_from_queue, uint16_t epoch) const;
#endif

    // ---- router/network_variables.rs ----
    Result<void> enable_network_variable(DataType ty, NetworkVariablePermissions permissions) const;
    Result<void> on_network_variable_update(DataType ty, ArcFn<Result<void>(const Packet&)> f) const;
    void disable_managed_variable(DataType ty) const;
    bool invalidate_network_variable_cache(DataType ty) const;
    size_t clear_network_variable_caches() const;
    Result<void> seed_managed_variable(Packet pkt) const;
    std::optional<Packet> cached_managed_variable(DataType ty) const;
    Result<void> set_network_variable(Packet pkt) const;
    Result<std::optional<Packet>> get_network_variable(DataType ty, std::optional<uint64_t> stale_after_ms) const;
    Result<std::optional<Packet>> get_cached_network_variable(DataType ty) const;
    Result<void> request_managed_variable(DataType ty) const;
    Result<void> request_managed_variable_by_name(std::string_view ty_name) const;
    discovery::TopologySnapshot export_topology() const;

    // ---- router/p2p_api.rs ----
    SharedStr sender_arc() const;
    SharedStr sender() const;
    NodeAddress current_address() const;
    SharedStr hostname() const;
    void set_preferred_discovery_master(std::optional<std::string_view> hostname) const;
    std::optional<SharedStr> preferred_discovery_master() const;
    bool sender_matches_hostname(std::string_view sender, std::string_view expected_hostname) const;
    bool sender_matches_station(std::string_view sender, std::string_view station) const;
    static bool other_name_has_address_locked(const RouterInner& st, NodeAddress address, std::string_view station);
    std::vector<AddressBookEntry> address_book() const;
    std::optional<AddressBookEntry> resolve_hostname(std::string_view hostname) const;
    std::optional<AddressBookEntry> resolve_address(NodeAddress address) const;
    Result<void> bind_p2p_port(P2pPort port, ArcFn<Result<void>(P2pMessage)> f) const;
    void clear_p2p_port(P2pPort port) const;
    Result<void> bind_p2p_stream_port(P2pPort port, ArcFn<Result<void>(P2pStreamEvent)> f) const;
    void clear_p2p_stream_port(P2pPort port) const;
    Result<void> send_p2p_to_entry(AddressBookEntry dst, P2pPort dst_port, P2pPort src_port, std::span<const uint8_t> payload) const;
    Result<void> send_p2p_stream_to_entry(AddressBookEntry dst, P2pPort dst_port, P2pPort src_port, std::span<const uint8_t> section) const;
#if SEDSNET_TEST_HOOKS
    /// Send a raw stream section to a hostname (`#[cfg(test)]` upstream:
    /// tests forge stream frames).
    Result<void> send_p2p_stream_to_hostname(std::string_view hostname, P2pPort dst_port, P2pPort src_port, std::span<const uint8_t> section) const;
#endif
    Result<void> send_p2p_message_to_entry(AddressBookEntry dst, P2pPort dst_port, P2pPort src_port, std::span<const uint8_t> payload, bool stream_section) const;
    Result<void> send_p2p_to_hostname(std::string_view hostname, P2pPort dst_port, P2pPort src_port, std::span<const uint8_t> payload) const;
    Result<void> send_p2p_to_address(NodeAddress address, P2pPort dst_port, P2pPort src_port, std::span<const uint8_t> payload) const;
    Result<P2pStreamId> open_p2p_stream_to_entry(AddressBookEntry dst, P2pPort dst_port, P2pPort src_port) const;
    Result<P2pStreamId> open_p2p_stream_to_hostname(std::string_view hostname, P2pPort dst_port, P2pPort src_port) const;
    Result<P2pStreamId> open_p2p_stream_to_address(NodeAddress address, P2pPort dst_port, P2pPort src_port) const;
    Result<void> send_p2p_stream_control(P2pStreamId stream_id, uint8_t flags, std::span<const uint8_t> payload) const;
    Result<void> send_p2p_stream(P2pStreamId stream_id, std::span<const uint8_t> payload) const;
    Result<void> close_p2p_stream(P2pStreamId stream_id) const;
    Result<void> reset_p2p_stream(P2pStreamId stream_id) const;
    void set_sender(std::string_view sender) const;
    Result<AddressChange> set_address_assignment(AddressAssignmentMode mode) const;

    // ---- router/p2p.rs ----
    static Result<SharedBytes> encode_p2p_message(std::string_view src_hostname, NodeAddress src_address, P2pPort src_port, P2pPort dst_port, std::span<const uint8_t> payload, bool stream_section);
#if SEDSNET_TEST_HOOKS
    /// A plain (non-stream) P2P message (`#[cfg(test)]` upstream).
    static Result<SharedBytes> encode_p2p_payload(std::string_view src_hostname, NodeAddress src_address, P2pPort src_port, P2pPort dst_port, std::span<const uint8_t> payload);
#endif
#if (SEDSNET_TEST || SEDSNET_FEATURE_STD)
    static Result<SharedBytes> encode_p2p_stream_message(std::string_view src_hostname, NodeAddress src_address, P2pPort src_port, P2pPort dst_port, std::span<const uint8_t> section);
#endif
    static Result<P2pDecoded> decode_p2p_payload(std::span<const uint8_t> payload);
    static Result<SharedBytes> encode_p2p_stream_payload(uint8_t flags, P2pStreamId source_stream_id, P2pStreamId destination_stream_id, uint32_t sequence, std::span<const uint8_t> payload);
    static Result<std::optional<P2pStreamDecoded>> decode_p2p_stream_payload(const P2pDecoded& message);
    static P2pStreamId allocate_p2p_stream_id_locked(RouterInner& st);
    Result<void> dispatch_p2p_packet(const Packet& pkt) const;
    static std::optional<bool> p2p_target_address_bound_locked(const RouterInner& st, const AddressBookEntry& peer);
    static bool p2p_session_tuple_matches(const RouterInner& st, const P2pStreamSession& session, const P2pDecoded& message);
    Result<void> dispatch_p2p_stream_frame(const P2pDecoded& msg, const P2pStreamDecoded& frame) const;

    // ---- router/plain_tx.rs ----
    Result<void> tx_item_impl(RouterTxItem item, bool ignore_local, bool called_from_queue) const;
    std::optional<wire_format::RoutingFrameInfo> plain_side_frame(const SharedBytes& bytes) const;
    Result<std::optional<Result<void>>> send_plain_to_side(std::optional<RouterSideId> src, RouterSideId dst, const RouterItem& data, const SharedBytes& bytes, const wire_format::RoutingFrameInfo& frame, bool& admitted, EgressService service) const;
    Result<void> call_plain_side_handler(const SideTxAdmission& admission, const SharedBytes& bytes, const wire_format::RoutingFrameInfo& frame, bool seal, bool relayed, bool& admitted, EgressService service) const;
    Result<std::optional<std::pair<Result<void>, SideReservation>>> send_general_to_side(std::optional<RouterSideId> src, RouterSideId dst, RouterItem& data, bool ignore_local, bool called_from_queue, DispatchContext& context, EgressService egress_service) const;

    // ---- router/prepared_managed.rs ----
#if SEDSNET_FEATURE_STD
    Expected<PreparedManagedBatch, PrepareManagedBatchFailure> prepare_network_variable_batch(std::vector<Packet> originals, ManagedBatchPreparationLimits limits) const;
    Expected<void, TryManagedBatchError> refresh_network_variable_batch_cache_snapshot(PreparedManagedBatch& prepared) const;
    Expected<void, TryManagedBatchError> refresh_managed_snapshot(PreparedManagedBatch& prepared, bool initial) const;
    Expected<ManagedBatchAccepted, TryManagedBatchError> try_commit_network_variable_batch_unless_pending_type(PreparedManagedBatch& prepared, DataType blocked) const;
#endif  // SEDSNET_FEATURE_STD

    // ---- router/prepared_p2p.rs ----
#if SEDSNET_FEATURE_STD
    static std::optional<AddressBookEntry> prepared_p2p_target(const RouterInner& st, P2pTarget target);
    Result<RouterItem> prepared_p2p_frame(const AddressBookEntry& local, const AddressBookEntry& peer, const MessageMeta& meta, std::pair<P2pPort, P2pPort> ports, uint64_t timestamp, SharedBytes stream, size_t budget) const;
    Result<PreparedP2p> finish_p2p_preparation(AddressBookEntry local, AddressBookEntry peer, MessageMeta meta, uint64_t revision, uint32_t stream_id, uint32_t sequence, Action action, std::pair<uint16_t, uint16_t> ports, std::array<std::optional<SharedBytes>, 2> payloads, uint64_t timestamp, size_t budget) const;
    Result<PreparedP2p> prepare_p2p_stream_open(P2pTarget target, uint16_t peer_port, uint16_t local_port, std::optional<uint64_t> timestamp) const;
    Result<PreparedP2p> prepare_p2p_stream_control(uint32_t id, P2pStreamOperation operation, std::optional<uint64_t> timestamp) const;
    Expected<P2pAdmission, TryP2pError> try_queue_prepared_p2p(PreparedP2p& prepared) const;
#endif  // SEDSNET_FEATURE_STD

    // ---- router/prepared_queue.rs ----
#if SEDSNET_FEATURE_STD
    Expected<bool, TryPendingTypeError> try_has_pending_reliable_tx_type(DataType ty) const;
    Expected<PreparedQueuedPacket, PrepareQueuedPacketFailure> prepare_tx_queue(Packet packet) const;
    Expected<void, TryQueuedPacketError> try_tx_queue_unless_pending_reliable_type(PreparedQueuedPacket& prepared, DataType blocked) const;
#endif  // SEDSNET_FEATURE_STD

    // ---- router/public_io.rs ----
    Result<void> tx_item(RouterTxItem item) const;
    Result<void> rx_packed(std::span<const uint8_t> bytes) const;
    Result<void> rx(const Packet& pkt) const;
    Result<void> rx_from_side(const Packet& pkt, RouterSideId side) const;
    Result<void> rx_packed_from_side(std::span<const uint8_t> bytes, RouterSideId side) const;
    Result<void> rx_packed_from_side_frame(std::span<const uint8_t> bytes, RouterSideId side, bool crc_verified) const;
    void stamp_origin_epoch(Packet& pkt) const;
    static bool type_carries_origin(DataType ty);
    wire_format::ReliableOrigin next_reliable_origin() const;
    void stamp_reliable_origin(Packet& pkt) const;
    std::optional<wire_format::ReliableOrigin> logged_origin(DataType ty) const;
    Result<sedsnet::SharedSlice<uint8_t>> stamp_reliable_origin_packed(sedsnet::SharedSlice<uint8_t> bytes) const;
    Result<void> ensure_application_origin_allowed() const;
    Result<void> tx(Packet pkt) const;
    Result<void> tx_packed(sedsnet::SharedSlice<uint8_t> pkt) const;
    Result<void> tx_queue(Packet pkt) const;
#if SEDSNET_FEATURE_STD
    Result<void> try_tx_queue(Packet pkt) const;
#endif
    Result<void> tx_packed_queue(sedsnet::SharedSlice<uint8_t> data) const;
    template <class T> Result<void> log_dispatch(DataType ty, std::span<const T> data, std::optional<uint64_t> timestamp, bool queued) const;
    template <class T> Result<void> log(DataType ty, std::span<const T> data) const;
    template <class T> Result<void> log_queue(DataType ty, std::span<const T> data) const;
    template <class T> Result<void> log_ts(DataType ty, uint64_t timestamp, std::span<const T> data) const;
    template <class T> Result<void> log_queue_ts(DataType ty, uint64_t timestamp, std::span<const T> data) const;

    // ---- router/queue_processing.rs ----
    Result<void> handle_callback_error(const Packet& pkt, std::optional<DataEndpoint> dest, TelemetryError e, bool called_from_queue) const;
    Result<void> process_tx_queue() const;
    Result<void> process_all_queues() const;
    void clear_queues() const;
    void clear_rx_queue() const;
    void clear_tx_queue() const;
#if SEDSNET_TEST_HOOKS
    /// `#[cfg(test)] pop_transmit_queue_locked`.
    static std::optional<TxWork> pop_transmit_queue_locked(RouterInner& st, uint64_t now_ms, bool control_only);
#endif
    static std::optional<TxWork> pop_transmit_queue_skipping(RouterInner& st, uint64_t now_ms, bool control_only, PassBusySides& busy);
    Result<void> process_tx_queue_with_timeout_impl(uint32_t timeout_ms) const;
    Result<void> process_tx_queue_pass(uint32_t timeout_ms) const;
    Result<void> process_tx_queue_with_timeout(uint32_t timeout_ms) const;
    Result<void> dispatch_tx_queue_with_timeout(uint32_t timeout_ms) const;
    Result<void> process_rx_queue_item(RouterRxItem item) const;
    Result<void> process_rx_queue_with_timeout_impl(uint32_t timeout_ms) const;
    Result<void> process_rx_queue_with_timeout(uint32_t timeout_ms) const;
    Result<bool> process_one_queued_rx() const;
    Result<void> process_all_queues_with_timeout_impl(uint32_t timeout_ms) const;
    Result<void> process_all_queues_pass(uint32_t timeout_ms) const;
    Result<void> process_all_queues_with_timeout(uint32_t timeout_ms) const;
    Result<void> drain_queues_with_timeout(uint32_t timeout_ms) const;
    Result<void> periodic(uint32_t timeout_ms) const;
    Result<void> periodic_no_timesync(uint32_t timeout_ms) const;

    // ---- router/receipts.rs ----
    Result<void> queue_duplicate_proxy_edge_receipt(const RouterRxItem& item, uint64_t packet_id) const;
    static bool receipt_queued_locked(const RouterInner& state, RouterSideId side, uint64_t packet_id);
    static std::optional<bool> proxy_edge_receipt_state(const RouterInner& state, uint64_t packet_id, RouterSideId src);
    Result<void> queue_completed_proxy_edge_receipt(const RouterRxItem& item, RouterSideId src, uint64_t packet_id) const;
    Result<void> push_proxy_edge_receipt(RouterSideId src, uint64_t packet_id, uint64_t local_hash, uint64_t publisher_hash, bool pending) const;
    Result<std::optional<ReliableLocalAdmissionGuard>> begin_reliable_local_admission(RouterSideId side, uint64_t packet_id) const;
    Result<std::optional<ReliableLocalAdmissionGuard>> begin_reliable_local_admission_with_parent(RouterSideId side, uint64_t packet_id, const ReliableLocalAdmissionGuard* parent) const;
    static bool can_admit_reliable_return_route_growth_locked(const RouterInner& st, uint64_t packet_id);
    static bool remember_reliable_return_route_locked(RouterInner& st, uint64_t packet_id);

    // ---- router/reliable_timeouts.rs ----
    Result<void> process_reliable_timeouts_at(uint64_t now) const;
    Result<void> process_queue_pass_timeouts(uint64_t now) const;
    #if SEDSNET_FEATURE_STD
    Result<void> process_end_to_end_reliable_timeouts_at(uint64_t now, std::pair<std::vector<std::pair<uint64_t, uint64_t>>, std::vector<uint64_t>> progress) const;
#else
    Result<void> process_end_to_end_reliable_timeouts_at(uint64_t now) const;
#endif

    // ---- router/reliable_tx.rs ----
    static std::pair<RouterSideId, uint32_t> reliable_key(RouterSideId side, DataType ty);
    ReliableTxState& reliable_tx_state_mut(RouterInner& st, RouterSideId side, DataType ty) const;
    ReliableRxState& reliable_rx_state_mut(RouterInner& st, RouterSideId side, DataType ty) const;
    Result<Packet> reliable_control_packet(DataType control_ty, DataType ty, uint32_t seq) const;
    Result<void> queue_reliable_ack(RouterSideId side, DataType ty, uint32_t seq, bool called_from_queue) const;
    Result<void> queue_reliable_packet_request(RouterSideId side, DataType ty, uint32_t seq, bool called_from_queue) const;
    Result<void> queue_reliable_partial_ack(RouterSideId side, DataType ty, uint32_t seq, bool called_from_queue) const;
    void handle_reliable_ack(RouterSideId side, DataType ty, uint32_t ack) const;
    void handle_reliable_partial_ack(RouterSideId side, DataType ty, uint32_t seq) const;
    Result<void> queue_reliable_retransmit(RouterSideId side, DataType ty, uint32_t seq, bool called_from_queue) const;
    Result<void> send_reliable_raw_to_admitted_side(const SideTxAdmission& admission, SharedBytes bytes, bool relayed, bool& admitted) const;
#if SEDSNET_TEST_HOOKS
    /// `#[cfg(test)] send_queued_to_side`.
    std::pair<Result<void>, std::optional<payload_codec::QueueReservation<RouterInner>>> send_queued_to_side(RouterSideId side, RouterItem& data, bool relayed) const;
    /// `#[cfg(test)] send_reliable_to_side`.
    Result<void> send_reliable_to_side(RouterSideId side, RouterItem data, bool relayed) const;
    /// `#[cfg(test)] send_reliable_to_side_with_progress`.
    Result<void> send_reliable_to_side_with_progress(RouterSideId side, RouterItem data, bool relayed, bool& admitted) const;
    /// `#[cfg(test)] send_reliable_to_side_with_service`.
    Result<void> send_reliable_to_side_with_service(RouterSideId side, RouterItem data, bool relayed, bool& admitted, EgressService service) const;
#endif
    std::pair<Result<void>, std::optional<payload_codec::QueueReservation<RouterInner>>> send_queued_to_side_with_progress(RouterSideId side, RouterItem& data, bool relayed, bool& admitted) const;
    std::pair<Result<void>, std::optional<payload_codec::QueueReservation<RouterInner>>> send_queued_to_side_with_service(RouterSideId side, RouterItem& data, bool relayed, bool& admitted, EgressService service) const;
    Result<void> send_reliable_to_admitted_side_with_service(const SideTxAdmission& admission, RouterItem data, bool relayed, bool& admitted, EgressService service) const;

    // ---- router/route_plan.rs ----
    static std::optional<std::pair<RoutePlanKey, std::optional<uint64_t>>> route_plan_key(const RouterItem& data, std::optional<RouterSideId> exclude);
    static std::optional<RoutePlanKey> route_plan_key_for(const wire_format::RoutingEnvelope& env, std::optional<RouterSideId> exclude);
    static RoutePlanFingerprint route_plan_fingerprint(const RouterInner& st);
    static bool receipts_unfiltered(const RouterInner& st, std::optional<uint64_t> receipt);
    static std::optional<std::optional<RouterSideId>> cached_route_plan_locked(const RouterInner& st, const RoutePlanKey& key, std::optional<uint64_t> receipt, uint64_t now_ms);
    Result<RemoteSidePlan> remote_side_plan_with_selection(const RouterItem& data, std::optional<RouterSideId> exclude, bool select_routes) const;
    Result<std::pair<PlannedSides, lock::RouterMutex<RouterInner>::Guard>> remote_side_plan_locked(const RouterItem& data, std::optional<RouterSideId> exclude) const;
    Result<RemoteSidePlan> remote_side_plan_uncached(const RouterItem& data, std::optional<RouterSideId> exclude, bool select_routes, bool& pure) const;
#if SEDSNET_TEST_HOOKS
    /// `#[cfg(test)] verify_cached_route_plan`: recompute a cached plan the
    /// full way and abort unless it matches.
    void verify_cached_route_plan(const RouterItem& data, std::optional<RouterSideId> exclude, bool select_routes, std::optional<RouterSideId> cached) const;
#endif

    // ---- router/route_selection.rs ----
    bool route_allowed_locked(const RouterInner& st, std::optional<RouterSideId> src, std::optional<DataType> ty, RouterSideId dst) const;
    static bool has_typed_route_overrides_locked(const RouterInner& st, std::optional<RouterSideId> src, DataType ty);
    /// Generic over any iterable of `DataEndpoint` (`I: IntoIterator`), so
    /// defined here.
    template <class I>
    static size_t endpoint_overlap_count(const I& reachable, std::span<const DataEndpoint> eps) {
        size_t overlap = 0;
        for (DataEndpoint ep : reachable) {
            for (DataEndpoint e : eps) {
                if (e == ep) {
                    overlap = sat_add(overlap, 1);
                    break;
                }
            }
        }
        return overlap;
    }
    ScoringEndpoints preferred_scoring_endpoints(std::span<const DataEndpoint> eps, bool prefer_nonlocal) const;
    Result<std::optional<RouterRxItem>> pop_next_queued_control_rx_item_or_timeouts(std::optional<uint64_t> expire_at, std::optional<uint64_t> timeouts_at, bool& timeouts_done) const;
    Result<bool> idle_pass_timeouts_locked(RouterInner& st, uint64_t now) const;
    bool queued_rx_item_is_control(const RouterRxItem& item) const;
    Result<bool> drain_queued_control_rx_before_tx(uint64_t start, uint32_t timeout_ms) const;
    Result<bool> drain_queued_control_rx_or_timeouts(uint64_t start, uint32_t timeout_ms, std::optional<uint64_t> expire_at, std::optional<uint64_t> timeouts_at, bool& timeouts_done) const;
    std::vector<RouterSideId> eligible_side_ids_locked(const RouterInner& st, std::optional<RouterSideId> src, std::optional<DataType> ty, bool restrict_link_local) const;
    std::vector<RouterSideId> apply_route_selection_locked(RouterInner& st, std::optional<RouterSideId> src, std::vector<RouterSideId> sides, RouteSelectionOrigin origin) const;
    std::vector<RouterSideId> apply_adaptive_discovery_selection_locked(RouterInner& st, std::vector<RouterSideId> sides, FrameHint hint) const;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    RouterSideId sticky_ordered_path_locked(RouterInner& st, DataType ty, RouterSideId best, std::span<const std::tuple<uint64_t, RouterSideId, LinkHealth>> rows, uint64_t now_ms) const;
#endif
    void record_side_tx_sample(RouterSideId side, size_t bytes, uint64_t started_ms, uint64_t ended_ms) const;
    static void record_side_tx_sample_locked(RouterInner& st, RouterSideId side, size_t bytes, uint64_t started_ms, uint64_t ended_ms);
    Result<void> note_side_link_probe_sample(RouterSideId side, size_t bytes, uint64_t duration_ms) const;
    Result<void> set_side_link_estimate(RouterSideId side, uint64_t rate_bps, uint32_t latency_us) const;
    static Result<size_t> router_item_wire_len(const RouterItem& data);
    static Result<std::optional<uint64_t>> reliable_control_target_packet_id(const RouterItem& data);

    // ---- router/routing_api.rs ----
    Result<void> set_source_route_mode(std::optional<RouterSideId> src, RouteSelectionMode mode) const;
    Result<void> clear_source_route_mode(std::optional<RouterSideId> src) const;
    Result<void> set_route_weight(std::optional<RouterSideId> src, RouterSideId dst, uint32_t weight) const;
    Result<void> clear_route_weight(std::optional<RouterSideId> src, RouterSideId dst) const;
    Result<void> set_route_priority(std::optional<RouterSideId> src, RouterSideId dst, uint32_t priority) const;
    Result<void> clear_route_priority(std::optional<RouterSideId> src, RouterSideId dst) const;
    Result<void> set_route(std::optional<RouterSideId> src, RouterSideId dst, bool enabled) const;
    Result<void> set_typed_route(std::optional<RouterSideId> src, DataType ty, RouterSideId dst, bool enabled) const;
    Result<void> clear_typed_route(std::optional<RouterSideId> src, DataType ty, RouterSideId dst) const;
    Result<void> clear_route(std::optional<RouterSideId> src, RouterSideId dst) const;
    Result<void> announce_discovery() const;
    Result<void> announce_leave() const;
    Result<size_t> forget_peer(std::string_view hostname) const;
    static void retire_ordered_gap_owners_locked(RouterInner& st, std::span<const std::pair<uint32_t, std::vector<uint64_t>>> gaps);
    Result<size_t> retire_owners_from_pending(std::span<const uint64_t> owners, bool silent) const;
    Result<bool> poll_discovery() const;
    Result<void> request_topology() const;
    Result<void> request_schema() const;
    Result<void> enable_managed_variable(DataType ty) const;

    // ---- router/rx_dispatch.rs ----
    Result<bool> try_plain_transit(const RouterRxItem& item, RouterSideId src, const SharedBytes& bytes, const wire_format::RoutingFrameInfo& frame) const;
    Result<void> dispatch_rx_data(const RouterRxItem& item, bool called_from_queue, const ReliableLocalAdmissionGuard* admission) const;
    Result<void> dispatch_local_for_item(const RouterItem& item, bool called_from_queue) const;

    // ---- router/rx_item.rs ----
    Result<void> rx_item(const RouterRxItem& item, bool called_from_queue) const;
    bool is_plain_transit(const wire_format::RoutingFrameInfo& frame) const;

    // ---- router/rx_queue.rs ----
#if SEDSNET_FEATURE_STD
    std::optional<lock::ActiveSideTxGuard> try_enter_side_tx_gate(size_t side, std::shared_ptr<lock::ReentryGate> gate) const;
#endif
#if !SEDSNET_FEATURE_STD
    std::optional<lock::ReentryGate::Guard> try_enter_side_tx(size_t _side) const;
#endif
    bool side_tx_active() const;
    Result<void> process_rx_queue() const;
    Result<void> rx_packed_queue(std::span<const uint8_t> bytes) const;
    Result<void> rx_packed_queue_isr(std::span<const uint8_t> bytes) const;
    Result<void> rx_queue(Packet pkt) const;
    Result<void> rx_queue_isr(Packet pkt) const;
    Result<void> rx_queue_from_side(Packet pkt, RouterSideId side) const;
    Result<void> rx_queue_from_side_isr(Packet pkt, RouterSideId side) const;
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    Result<void> rx_compact_bundle(std::span<const uint8_t> bytes, RouterSideId side, bool queued) const;
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    Result<void> rx_delta_batch(std::span<const uint8_t> bytes, RouterSideId side, bool queued) const;
#endif
    Result<void> rx_packed_queue_from_side(std::span<const uint8_t> bytes, RouterSideId side) const;
    Result<void> rx_packed_queue_from_side_frame(std::span<const uint8_t> bytes, RouterSideId side, bool crc_verified) const;
    Result<void> rx_packed_queue_from_side_isr(std::span<const uint8_t> bytes, RouterSideId side) const;
    /// `Ok(((), attempts))` is `ok(attempts)`.
    Expected<size_t, std::pair<TelemetryError, size_t>> retry_with_attempts(size_t times, DynFnMut<Result<void>()> f) const;
    bool endpoint_has_packet_handler(DataEndpoint ep) const;
    bool endpoint_has_packed_handler(DataEndpoint ep) const;
    bool packet_has_local_handler(const Packet& pkt) const;
    bool packet_has_local_delivery(const Packet& pkt) const;
    Result<void> call_handler_with_retries(DataEndpoint dest, const EndpointHandler& handler, std::optional<std::span<const uint8_t>> data, const Packet* pkt_for_ctx, const wire_format::TelemetryEnvelope* env_for_ctx, bool called_from_queue) const;
    Result<void> handle_callback_error_from_env(const wire_format::TelemetryEnvelope& env, std::optional<DataEndpoint> dest, TelemetryError e, bool called_from_queue) const;

    // ---- router/schema_sync.rs ----
    static std::tuple<std::array<uint32_t, discovery::SCHEMA_REQUEST_MAX_TARGETS>, size_t, bool> missing_schema_request_targets(const RouterInner& st, RouterSideId side, uint64_t now);
    static void note_schema_refused_locked(RouterInner& st, RouterSideId side, uint32_t address, uint64_t now);
    void note_schema_received(RouterSideId side, std::string_view sender) const;
    Result<bool> start_schema_response_generation(RouterSideId side, bool explicit_request, bool called_from_queue, bool include_topology, bool skip_in_flight_sides) const;
    Result<bool> admit_schema_response_catalog(RouterSideId side) const;
    Result<bool> admit_schema_response_catalog_with(RouterSideId side, DynFnMut<Result<Packet>()> build) const;
    static bool schema_response_may_be_due_locked(const RouterInner& st, RouterSideId side, DynFnMut<uint64_t()> now_ms);
    Result<bool> poll_schema_response_on_side(RouterSideId side) const;
    static bool sender_described_locked(const RouterInner& st, RouterSideId side, uint64_t name, uint64_t now_ms);

    // ---- router/side_events.rs ----
    static Result<const RouterSide*> side_ref(const RouterInner& st, RouterSideId side);
    void note_side_tx_complete(RouterSideId side, DataType ty, size_t bytes, bool relayed, size_t attempts, uint64_t started_ms) const;
    void note_side_tx_success_locked(RouterInner& st, RouterSideId side, DataType ty, size_t bytes, bool relayed, size_t attempts, uint64_t now_ms) const;
    void note_side_tx_failure(RouterSideId side, DataType ty, size_t attempts) const;
    void note_side_rx(RouterSideId side, DataType ty, size_t bytes, bool relayed) const;
    void note_side_local_delivery(RouterSideId side, DataType ty) const;
    void note_side_local_handler_failure(RouterSideId side, DataType ty, size_t retries) const;
    Result<void> cache_managed_variable_packet(const Packet& pkt, bool notify_handlers, std::optional<RouterSideId> source_side, bool local) const;
    Result<void> remember_managed_variable_packet(const Packet& pkt, bool local) const;
    std::optional<Packet> own_network_variable(DataType ty) const;
    std::optional<Packet> managed_variable_latest(DataType ty) const;
    std::optional<std::pair<Packet, uint64_t>> managed_variable_latest_with_age(DataType ty) const;
    bool is_managed_variable_type(DataType ty) const;
    static NetworkVariablePermissions managed_variable_permissions_locked(const RouterInner& st, DataType ty);
    bool can_read_managed_variable(DataType ty) const;
    bool can_write_managed_variable(DataType ty) const;
    Result<void> ensure_side_ingress_enabled(RouterSideId side) const;
    bool default_route_enabled(std::optional<RouterSideId> src, RouterSideId dst) const;

    // ---- router/side_frames.rs ----
#if SEDSNET_TEST_HOOKS
    /// `#[cfg(test)] send_side_frames_resumable`.
    Result<void> send_side_frames_resumable(RouterSideId side, side_transport::SideTransportFrames frames, DynFnMut<Result<void>(std::span<const uint8_t>)> send) const;
#endif
    Result<void> send_side_frames_resumable_with_service(RouterSideId side, side_transport::SideTransportFrames frames, EgressService service, DynFnMut<Result<void>(std::span<const uint8_t>)> send) const;
    Result<side_transport::SideTransportFrames> split_side_transport_frame(RouterSideId _side, SharedBytes frame, size_t max_frame_bytes) const;
    void note_payload_codec_packet(RouterSideId side, const Packet& pkt, bool accepted) const;
    void note_payload_codec_address(RouterSideId side, std::span<const uint8_t> payload, bool accepted) const;
    Result<SharedBytes> payload_for_transport_side(RouterSideId side, SharedBytes raw) const;
    Result<SharedBytes> payload_for_transport_side_at(RouterSideId side, SharedBytes raw, uint64_t now_ms) const;
    Result<std::optional<payload_codec::QueueReservation<RouterInner>>> prepare_queued_payload(RouterSideId side, RouterItem& data) const;
    Result<side_transport::SideTransportFrames> encode_side_transport_frames(RouterSideId side, RouterSideOptions opts, SharedBytes raw) const;
    Result<side_transport::SideTransportFrames> encode_side_transport_frames_known(RouterSideId side, RouterSideOptions opts, SharedBytes raw, std::optional<bool> known_reliable) const;
    Result<side_transport::SideTransportFrames> finish_side_transport_frames(RouterSideId side, const RouterSideOptions& opts, SharedBytes wrapped, size_t raw_len, std::optional<size_t> compact_payload_len) const;
    static void note_side_transport_frames_locked(RouterInner& st, RouterSideId side, const RouterSideOptions& opts, size_t raw_len, size_t wire_len, size_t frame_count, std::optional<size_t> compact_payload_len);
    void expire_side_chunks() const;
    static void expire_side_chunks_locked(RouterInner& st, uint64_t now);

    // ---- router/side_rx_decode.rs ----
    Result<std::optional<SharedBytes>> decode_side_transport_frame(RouterSideId side, std::span<const uint8_t> bytes) const;
    Result<std::optional<SharedBytes>> decode_side_transport_frame_inner(RouterSideId side, std::span<const uint8_t> bytes, bool crc_verified) const;
    Result<std::optional<SharedBytes>> decode_side_transport_frame_with(RouterSideId side, std::span<const uint8_t> bytes, bool crc_verified, bool check_ingress) const;
    Result<void> packed_handler_call(RouterSideId side, const RouterTxHandlerFn& handler, std::span<const uint8_t> bytes, uint8_t priority, EgressService _service) const;

    // ---- router/side_stats.rs ----
#if SEDSNET_FEATURE_STD
    static void note_destination_round_trip_locked(RouterInner& st, uint64_t dest, std::optional<std::string_view> sender, RouterSideId side, uint64_t rtt_us, uint64_t now_ms, std::string_view source);
#endif
#if SEDSNET_FEATURE_STD
    std::vector<diagnostics::DestinationPathStats> export_destination_paths() const;
#endif

    // ---- router/side_tx.rs ----
    uint8_t effective_transport_priority(DataType ty) const;
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    /// `#[cfg(all(test, feature = "std"))] call_side_tx_handler`.
    Result<void> call_side_tx_handler(RouterSideId side, const RouterTxHandlerFn& handler, const RouterItem& data, bool relayed) const;
    /// `#[cfg(all(test, feature = "std"))] call_side_tx_handler_with_progress`.
    Result<void> call_side_tx_handler_with_progress(RouterSideId side, const RouterTxHandlerFn& handler, const RouterItem& data, bool relayed, bool& admitted) const;
    /// `#[cfg(all(test, feature = "std"))] call_side_tx_handler_with_service`.
    Result<void> call_side_tx_handler_with_service(RouterSideId side, const RouterTxHandlerFn& handler, const RouterItem& data, bool relayed, bool& admitted, EgressService service) const;
#endif
    static bool canonical_catalog_stream(const Packet& packet, size_t max_frame_bytes);
    Result<void> call_side_tx_handler_admitted_with_service(const SideTxAdmission& admission, const RouterTxHandlerFn& handler, const RouterItem& data, bool relayed, bool& admitted, EgressService service) const;
    Result<std::optional<RouterItem>> adjust_reliable_for_side(RouterSideOptions opts, RouterItem data, bool preserve_end_to_end_ack) const;
#if SEDSNET_FEATURE_STD
    static void note_exhausted(diagnostics::ReliableExhaustionCounts& counts, VecDeque<diagnostics::ExhaustedReliable>& recent, diagnostics::ExhaustedReliable exhausted);
#else
    static void note_exhausted(diagnostics::ReliableExhaustionCounts& counts, diagnostics::ExhaustedReliable exhausted);
#endif
#if SEDSNET_FEATURE_STD
    std::vector<diagnostics::ExhaustedReliable> take_exhausted_reliable() const;
#endif
    void install_hop_probe(RouterSideId side, DataType ty, uint32_t probe, const SharedBytes& first, uint64_t now) const;

    // ---- router/sides.rs ----
    RouterSideId add_side_packed(std::string_view name, ArcFn<Result<void>(std::span<const uint8_t>)> tx) const;
    RouterSideId add_side_packed_small_packets(std::string_view name, ArcFn<Result<void>(std::span<const uint8_t>)> tx, size_t max_frame_bytes) const;
    RouterSideId add_side_packed_with_options(std::string_view name, ArcFn<Result<void>(std::span<const uint8_t>)> tx, RouterSideOptions opts) const;
    RouterSideId add_side_packed_with_priority_and_options(std::string_view name, ArcFn<Result<void>(std::span<const uint8_t>, uint8_t)> tx, RouterSideOptions opts) const;
    RouterSideId add_side_packet(std::string_view name, ArcFn<Result<void>(const Packet&)> tx) const;
    RouterSideId add_side_packet_with_options(std::string_view name, ArcFn<Result<void>(const Packet&)> tx, RouterSideOptions opts) const;
    Result<void> remove_side(RouterSideId side) const;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    Result<void> set_latest_value_side(std::optional<RouterSideId> side) const;
#endif
    Result<void> set_side_ingress_enabled(RouterSideId side, bool enabled) const;
    Result<void> set_side_point_to_point(RouterSideId side, bool enabled) const;
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    Result<void> set_side_compact_bundle(RouterSideId side, bool enabled) const;
#endif
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    bool side_compact_bundle_active(RouterSideId side) const;
#endif
    Result<void> set_side_egress_enabled(RouterSideId side, bool enabled) const;

    // ---- router/stats.rs ----
    std::optional<discovery::ClientStatsSnapshot> client_stats(std::string_view sender_id) const;
    size_t copy_reliable_pending_stats(size_t first, std::span<diagnostics::ReliablePendingRow> rows) const;
    std::vector<diagnostics::ReliablePendingStats> export_reliable_pending_stats() const;
    diagnostics::RuntimeStatsSnapshot export_runtime_stats() const;
#if SEDSNET_FEATURE_STD
    bool has_pending_reliable_tx_type(DataType ty) const;
#endif
#if SEDSNET_FEATURE_STD
    bool pending_reliable_tx_type_locked(const RouterInner& st, DataType ty) const;
#endif
#if SEDSNET_FEATURE_STD
    std::optional<std::pair<TxWork, QueuedTxActivityGuard>> track_queued_tx(RouterInner& state, std::optional<TxWork> work) const;
#endif

    // ---- router/targeted_packet.rs ----
    Expected<FrozenTargetPacket, PrepareTargetedPacketError> prepare_targeted_packet(Packet packet, std::span<const std::string_view> original_hostnames) const;

    // ---- router/timesync_service.rs ----
#if SEDSNET_FEATURE_TIMESYNC
    static bool timesync_following_remote_locked(const TimeSyncRuntime& st, uint64_t now_ms, uint64_t now_ns);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static void reconcile_pending_timesync_request_locked(TimeSyncRuntime& st, const std::optional<timesync::TimeSyncLeader>& leader, uint64_t now_ms);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static bool timesync_local_quality_locked(TimeSyncRuntime& st, uint64_t now_mono_ns, std::string_view sender);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static void timesync_steer_remote_locked(TimeSyncRuntime& st, uint64_t now_mono_ns, uint64_t target_ms, bool anchored, uint16_t src_epoch);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    static std::optional<std::pair<uint64_t, RouterSideId>> timesync_reserve_locked(const TimeSyncRuntime& st, const timesync::TimeSyncLeader* leader, uint64_t now_mono_ns, bool multi_side);
#endif
#if SEDSNET_FEATURE_TIMESYNC
    bool timesync_has_multiple_sides() const;
#endif
    Result<void> enqueue_to_sides(RouterItem data, std::optional<RouterSideId> exclude, bool ignore_local) const;
#if SEDSNET_FEATURE_TIMESYNC
    uint64_t timesync_request_stamp(uint16_t epoch) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    std::pair<uint64_t, uint16_t> timesync_announce_stamp() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    Result<Packet> timesync_packet(DataType ty, std::span<const uint64_t> words, uint64_t timestamp, uint16_t epoch) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    Result<void> queue_internal_timesync_response(uint64_t seq, uint64_t t1_mono_ms, uint64_t t2_network_ms, uint64_t t3_network_ms, std::optional<RouterSideId> dst, bool called_from_queue, uint16_t epoch) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    Result<void> queue_internal_timesync_to_sides(DataType ty, std::span<const uint64_t> words, std::span<const RouterSideId> sides, uint64_t timestamp, uint16_t epoch) const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    Result<bool> poll_timesync() const;
#endif
#if SEDSNET_FEATURE_TIMESYNC
    Result<bool> handle_internal_timesync_packet(const Packet& pkt, std::optional<RouterSideId> src, bool called_from_queue) const;
#endif

    // ---- router/timesync_v2/epoch_status.rs ----
#if SEDSNET_FEATURE_TIMESYNC
    void timesync_note_rx_epoch(uint16_t epoch, uint64_t timestamp_ms) const;
    uint16_t raise_network_time_epoch(uint16_t min_epoch) const;
    uint16_t network_time_epoch() const;
    std::optional<std::pair<uint64_t, uint16_t>> network_time_ms_with_epoch() const;
    timesync::NetworkStampAge network_stamp_age_ms(uint16_t epoch, uint64_t timestamp_ms) const;
    bool network_stamp_is_fresh(uint16_t epoch, uint64_t timestamp_ms, uint64_t max_age_ms, uint64_t max_ahead_ms) const;
    void set_timesync_steps_allowed(bool allowed) const;
    bool set_timesync_step_policy(std::optional<uint64_t> step_threshold_ms, std::optional<uint32_t> reference_slew_ppm) const;
    static timesync::TimeSyncStatus timesync_status_locked(TimeSyncRuntime& st, const timesync::TimeSyncLeader* leader, uint64_t now_mono_ns);
    static std::pair<timesync::TimeSyncStatus, std::optional<timesync_discipline::SyncState>> timesync_status_peek_locked(const TimeSyncRuntime& st, const timesync::TimeSyncLeader* leader, uint64_t now_mono_ns);
    uint64_t timesync_sub_minimum_rejects() const;
    std::optional<timesync::TimeSyncStatus> timesync_status() const;
    bool step_local_network_time_ns(int64_t unix_ns) const;
    uint64_t clock_now_ns() const;
    std::optional<i128> network_time_ns() const;
    Result<void> rx_packed_from_side_at(std::span<const uint8_t> bytes, RouterSideId side, uint64_t rx_mono_ns) const;
    Result<void> rx_packed_queue_from_side_at(std::span<const uint8_t> bytes, RouterSideId side, uint64_t rx_mono_ns) const;
    void timesync_set_rx_override(uint64_t rx_mono_ns) const;
#endif  // SEDSNET_FEATURE_TIMESYNC

    // ---- router/timesync_v2/exchange.rs ----
#if SEDSNET_FEATURE_TIMESYNC
    static std::pair<uint64_t, uint64_t> timesync_request_cookie_locked(const TimeSyncRuntime& st, uint64_t seq, uint64_t now_ms, uint64_t now_ns);
#if !SEDSNET_FEATURE_STD
    static void timesync_note_utc_report_locked(TimeSyncRuntime&, std::string_view, uint64_t, uint64_t, uint64_t);
#endif
#if SEDSNET_FEATURE_STD
    static void timesync_note_utc_report_locked(TimeSyncRuntime& st, std::string_view sender, uint64_t seq, uint64_t t1, uint64_t now_ns);
#endif
    void set_utc_reference_offset(std::optional<std::pair<int64_t, uint64_t>> report) const;
#if SEDSNET_FEATURE_STD
    std::vector<timesync::UtcReferenceReport> take_utc_reference_reports() const;
#endif
    static void timesync_record_request_locked(TimeSyncRuntime& st, uint64_t seq, uint64_t cookie, uint64_t t1_ns);
    static std::tuple<uint64_t, uint64_t, uint64_t, uint64_t> timesync_build_response_locked(TimeSyncRuntime& st, std::string_view requester, uint64_t seq, uint64_t t1, uint64_t now_mono_ns, const timesync::TimeSyncStatus& status);
    static bool timesync_handle_response_locked(TimeSyncRuntime& st, std::string_view sender, std::tuple<uint64_t, uint64_t, uint64_t, uint64_t> words, std::optional<RouterSideId> side, uint64_t now_mono_ns, bool anchored, uint16_t src_epoch);
    static void timesync_discipline_steer_locked(TimeSyncRuntime& st, uint64_t now_mono_ns, bool anchored, uint16_t src_epoch);
#endif  // SEDSNET_FEATURE_TIMESYNC

    // ---- router/timesync_v2/follow.rs ----
#if SEDSNET_FEATURE_TIMESYNC
    static uint64_t timesync_step_threshold_ns(const TimeSyncRuntime& st);
    static void timesync_epoch_changed_locked(TimeSyncRuntime& st, uint16_t to, int64_t delta_ns, timesync::TimeSyncStepReason reason, uint64_t now_ns);
    static void timesync_local_step_locked(TimeSyncRuntime& st, uint64_t now_ns, int64_t target_ns, timesync::TimeSyncStepReason reason);
    static void timesync_local_steer_locked(TimeSyncRuntime& st, uint64_t now_ns, int64_t target_ns);
    static Follow timesync_follow_locked(TimeSyncRuntime& st, uint64_t now_ns, int64_t target_ns, std::optional<int64_t> rate_ppb, uint16_t src_epoch, std::optional<uint64_t> target_bound_ns, bool allow_step);
    static void timesync_leader_note_request_epoch_locked(TimeSyncRuntime& st, uint16_t req_epoch, uint64_t req_stamp_ms, uint64_t now_ns, bool fresh_stamp);
    static void timesync_note_subtree_epoch_locked(TimeSyncRuntime& st, uint16_t req_epoch, uint64_t now_ns);
    static uint16_t timesync_request_epoch_locked(const TimeSyncRuntime& st);
    static uint64_t timesync_next_announce_interval_locked(TimeSyncRuntime& st, uint64_t interval_ms);
#endif  // SEDSNET_FEATURE_TIMESYNC

    // ---- router/timesync_v2/stamps.rs ----
#if SEDSNET_FEATURE_TIMESYNC
#if !SEDSNET_FEATURE_STD
    void timesync_note_rx(const RouterItem&, uint64_t) const;
#endif
#if SEDSNET_FEATURE_STD
    void timesync_note_rx(const RouterItem& data, uint64_t rx_mono_ns) const;
#endif
    void timesync_note_handoff(RouterSideId side, const RouterItem& data) const;
    void timesync_note_handed_frame(RouterSideId side, std::span<const uint8_t> bytes) const;
    void timesync_disarm() const;
    static void timesync_apply_tx_stamp_locked(TimeSyncRuntime& st, size_t idx, uint64_t mono_ns);
    void note_frame_sent(RouterSideId side, std::span<const uint8_t> frame, uint64_t sent_mono_ns) const;
    void set_side_timesync_min_delay(RouterSideId side, uint32_t min_one_way_ns) const;
    void set_side_timesync_stamp_uncertainty(RouterSideId side, uint32_t stamp_ns) const;
    void set_side_timesync_path(RouterSideId side, uint32_t byte_ns, int32_t fixed_asymmetry_ns) const;
#endif  // SEDSNET_FEATURE_TIMESYNC

    // ---- router/tx_dispatch.rs ----
    Result<void> tx_queue_item_with_flags(RouterTxItem item, bool ignore_local) const;
    Result<void> retry_codec_owner(RouterTxItem item, bool ignore_local, std::optional<payload_codec::QueueReservation<RouterInner>>& reservation) const;
    Result<void> retry_codec_owner_at_priority(RouterTxItem item, bool ignore_local, std::optional<payload_codec::QueueReservation<RouterInner>>& reservation, uint8_t priority_floor, uint8_t _turn_flags, bool immediate) const;
    Result<void> queue_ordered_side_retry(RouterTxItem item, uint32_t ty, std::optional<uint32_t> order, uint8_t priority_floor, uint8_t turn_flags, bool immediate, std::optional<payload_codec::QueueReservation<RouterInner>>& reservation) const;
    Result<bool> claim_schema_is_current(DataType ty, std::optional<TxClaim> claim) const;
    bool mark_claim_local_delivered(std::optional<TxClaim> claim) const;
    Result<void> dispatch_queued_item(TxWork work) const;
    Result<void> dispatch_queued_item_with_origin(TxWork work, bool called_from_queue) const;
    std::pair<uint8_t, bool> current_egress_requeue(const DispatchContext& context) const;
    void finish_dispatch_turn(bool owed_turn, const DispatchContext& context) const;
    Result<void> expire_deferred_original(DataType ty, uint64_t since, bool ordered) const;
    Result<void> defer_accepted_original(DispatchContext& context) const;
    Result<void> park_unroutable_original(DispatchContext& context) const;
    Result<void> defer_accepted_original_with(DispatchContext& context, bool unroutable) const;
    Result<void> replace_claim_payload(TxClaim claim, RouterItem data) const;
    Result<void> tx_queue_item_for_retry(RouterTxItem item, bool ignore_local) const;
    Result<void> tx_queue_item_with_flags_at(RouterTxItem item, bool ignore_local, uint64_t retry_after_ms) const;
    Result<void> tx_queue_item_with_priority(RouterTxItem item, bool ignore_local, uint8_t priority) const;
    Result<void> tx_queue_item_with_priority_at(RouterTxItem item, bool ignore_local, uint8_t priority, uint64_t retry_after_ms) const;
    Result<void> tx_queue_item_with_priority_and_turn_at(RouterTxItem item, bool ignore_local, uint8_t priority, uint64_t retry_after_ms, uint8_t turn_flags) const;
    Result<void> tx_queue_item(RouterTxItem item) const;
    Result<SideTxAdmission> admit_side_tx(RouterSideId side) const;

    // ---- router/tx_retry.rs ----
    Result<void> tx_item_impl_with_retry(RouterTxItem item, bool ignore_local, bool called_from_queue, DispatchContext& context) const;

};

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
/// `#[cfg(all(test, feature = "std"))] plain_transit_test_switch`: sends
/// plain transit down the general receive path, for differential tests of
/// `Router::try_plain_transit`. Per thread, like upstream's thread-locals.
namespace plain_transit_test_switch {
inline thread_local bool DISABLED = false;
inline thread_local std::array<size_t, 2> TAKEN{0, 0};
inline bool disabled() { return DISABLED; }
/// Count a frame that took a plain transit path (0: receive, 1: send).
inline void note_taken(size_t path) { TAKEN[path] += 1; }
/// Frames that took the plain receive and send paths on this thread.
inline std::array<size_t, 2> taken() { return TAKEN; }
inline void set_disabled(bool disabled) { DISABLED = disabled; }
}  // namespace plain_transit_test_switch
#endif

}  // namespace sedsnet::router

// Member-template bodies of the receive path (see each header).
#include "router/ingress.hpp"
#include "router/public_io.hpp"
