// Port of src/router/reliable_state.rs: hop-by-hop and end-to-end reliable
// delivery state. Guard bodies are in router/reliable_state.cpp.
#pragma once

#include "small_map.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>

#include "router/common.hpp"
#include "router/queue_items.hpp"

namespace sedsnet::router {

/// After an Ordered hop exhausts its retries, the sender keeps one probe in
/// history to find where the receiver stands before it sends again
/// (`HopResync`; see upstream for the protocol).
struct HopResync {
    uint32_t probe = 0;
    /// Highest ACK at or above `probe` seen so far, and when.
    std::optional<uint32_t> ack;
    uint64_t ack_at_ms = 0;

    friend bool operator==(const HopResync&, const HopResync&) = default;
};

/// `FirstHopOffer` (`#[repr(u8)]`): a tentative ACK has authority only for
/// this exact currently active offer.
enum class FirstHopOffer : uint8_t {
    Complete,
    Pending,
    Active,
    AckedActive,
};
/// `FirstHopOffer::pending`.
constexpr bool first_hop_offer_pending(FirstHopOffer o) { return o != FirstHopOffer::Complete; }
/// `FirstHopOffer::active`.
constexpr bool first_hop_offer_active(FirstHopOffer o) {
    return o == FirstHopOffer::Active || o == FirstHopOffer::AckedActive;
}

/// `ReliableSent`.
struct ReliableSent {
    SharedBytes bytes;
    // Tagged by first_offer.pending(): immutable origin filter before the first
    // complete offer, otherwise the last complete offer time. Never an identity.
    uint64_t offer_stamp = 0;
    FirstHopOffer first_offer = FirstHopOffer::Complete;
    uint32_t retries = 0;
    bool queued = false;
    bool partial_acked = false;
};

/// `ReliableTxState`.
struct ReliableTxState {
    // Zero is a sticky failed Ordered hop (the side refused a frame for
    // good). Never serialized on the wire.
    uint32_t next_seq = 0;
    VecDeque<uint32_t> sent_order;
    OrdMap<uint32_t, ReliableSent> sent;
    /// An Ordered hop that gave up on its frames in flight and is finding
    /// where the receiver stands before it sends again.
    std::optional<HopResync> resync;
};

#if SEDSNET_FEATURE_STD
/// The std-only cached type grows the native boxed owner by up to one u64
/// alignment unit (`PENDING_TYPE_METADATA_BYTES`).
inline constexpr size_t PENDING_TYPE_METADATA_BYTES = sizeof(uint64_t);
#endif

/// `EndToEndReliableSent`.
struct EndToEndReliableSent {
#if SEDSNET_FEATURE_STD
    uint64_t completion_epoch = 0;
    // std-only ownership inspection must not materialize a retained Packed
    // payload. Zero is unknown provenance and remains conservatively pending.
    uint32_t pending_type = 0;
#endif
    std::optional<uint32_t> ordered_type;
    bool waiting_for_predecessor = false;
    RouterItem data;
    OrdMap<uint64_t, RouterSideId> pending_destinations;
    bool tracked_destinations = false;
    uint64_t last_send_ms = 0;
    uint32_t retries = 0;
    bool queued = false;

    /// `try_box`: a fallible, admission-free record allocation (a failed
    /// allocation is retryable `Io("memory pressure")`).
    static Result<std::unique_ptr<EndToEndReliableSent>> try_box(EndToEndReliableSent self);
};

/// `ControlRxMode` (`#[repr(u8)]`).
enum class ControlRxMode : uint8_t {
    HopWindow,
    Reserved,
    BoundReceipt,
};

/// `ReliableRxState`.
struct ReliableRxState {
    uint32_t expected_seq = 0;
    OrdMap<uint32_t, SharedBytes> buffered;
    ControlRxMode control_mode = ControlRxMode::HopWindow;
    uint64_t control_token = 0;
};

/// Logical incremental record growth relative to the prior return-route value
/// (`RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES`).
inline constexpr size_t RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES = sizeof(uint64_t);

/// `ReliableReturnRouteState`.
struct ReliableReturnRouteState {
    RouterSideId side = 0;
    // A final receipt can be lost after local delivery or completion of every
    // child owner. Retain that fact for the lifetime of this bounded route.
    bool delivery_completed = false;
    bool local_admission_completed = false;
    uint64_t local_admission_token = 0;
    bool admission_cancelled = false;
    bool admission_committing = false;
    uint64_t last_replay_ms = 0;
    // A legacy contract names this router, not its downstream owner.
    std::optional<std::pair<uint64_t, uint64_t>> upstream_contract;
};

/// `ReliableLocalAdmissionGuard<'a>`: same-ID direct RX must not certify a
/// cached observation while its required callback is still deciding. Never
/// holds state across callbacks. Moving it disarms the source (its
/// destructor then does nothing).
struct ReliableLocalAdmissionGuard {
    const Router* router = nullptr;
    uint64_t packet_id = 0;
    uint64_t token = 0;
    // A duplicate of an already-delivered packet on another side than the
    // one its receipts return to: its receipt also goes back on this side.
    std::optional<RouterSideId> cross_side;
    // This admission created the return route.
    bool created_route = false;

    ReliableLocalAdmissionGuard(const Router* r, uint64_t id, uint64_t tok, std::optional<RouterSideId> cross,
                                bool created)
        : router(r), packet_id(id), token(tok), cross_side(cross), created_route(created) {}
    ReliableLocalAdmissionGuard(ReliableLocalAdmissionGuard&& o) noexcept
        : router(std::exchange(o.router, nullptr)),
          packet_id(o.packet_id),
          token(o.token),
          cross_side(o.cross_side),
          created_route(o.created_route) {}
    ReliableLocalAdmissionGuard(const ReliableLocalAdmissionGuard&) = delete;
    ReliableLocalAdmissionGuard& operator=(const ReliableLocalAdmissionGuard&) = delete;
    ReliableLocalAdmissionGuard& operator=(ReliableLocalAdmissionGuard&&) = delete;
    /// `Drop`.
    ~ReliableLocalAdmissionGuard();

    // ---- router/reliable_state.rs ----
    Result<void> check_locked(const RouterInner& state) const;
    Result<void> check() const;
    Result<void> begin_commit(bool local_accepted) const;
    void end_commit() const;
};

}  // namespace sedsnet::router
