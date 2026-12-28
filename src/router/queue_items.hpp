// Port of src/router/queue_items.rs: queued router items, TX claim flags and
// per-pass dispatch context. Bodies that need `RouterInner` or `Router`
// (`PassBusySides::take_failures`, `QueuedTxActivityGuard`) are in
// router/queue_items.cpp.
//
// Rust enums with payloads are structs holding a `std::variant` of one
// struct per variant, named like the variant (`RouterTxItem::ToSide`).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <variant>

#include "packet.hpp"
#include "queue.hpp"
#include "router/common.hpp"
#include "router/rust_sizes.hpp"

namespace sedsnet::router {

using queue::BoundedDeque;

/// `RouterItem`: `Packet(Packet)` or `Packed(crate::SharedBytes)`.
struct RouterItem {
    std::variant<Packet, SharedBytes> v;

    /// `RouterItem::Packet(packet)`.
    static RouterItem from_packet(Packet packet) { return RouterItem{std::variant<Packet, SharedBytes>(std::in_place_index<0>, std::move(packet))}; }
    /// `RouterItem::Packed(bytes)`.
    static RouterItem from_packed(SharedBytes bytes) { return RouterItem{std::variant<Packet, SharedBytes>(std::in_place_index<1>, std::move(bytes))}; }

    bool is_packet() const { return v.index() == 0; }
    bool is_packed() const { return v.index() == 1; }
    const Packet* as_packet() const { return std::get_if<0>(&v); }
    Packet* as_packet() { return std::get_if<0>(&v); }
    const SharedBytes* as_packed() const { return std::get_if<1>(&v); }
    SharedBytes* as_packed() { return std::get_if<1>(&v); }

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// `park_for_queue`.
    Result<void> park_for_queue();
#endif

    friend bool operator==(const RouterItem& a, const RouterItem& b) { return a.v == b.v; }
};

/// `ByteCost` of a `RouterItem` as both queue items count it.
inline size_t router_item_byte_cost(const RouterItem& data) {
    if (const Packet* pkt = data.as_packet()) return pkt->byte_cost();
    return rust_size::SHARED_BYTES + data.as_packed()->len();
}

/// `RouterRxItem`.
struct RouterRxItem {
    std::optional<RouterSideId> src;
    RouterItem data;
    uint8_t priority = 0;

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// `ByteCost::park_for_queue`.
    Result<void> park_for_queue() { return data.park_for_queue(); }
#endif
    /// `ByteCost::byte_cost`.
    size_t byte_cost() const { return router_item_byte_cost(data); }

    friend bool operator==(const RouterRxItem&, const RouterRxItem&) = default;
};

/// `ReplayMarkerKey`: `EndToEnd(u64)` or `Hop(RouterSideId, DataType, u32)`.
struct ReplayMarkerKey {
    enum class Kind : uint8_t { EndToEnd, Hop };
    Kind kind = Kind::EndToEnd;
    /// `EndToEnd` packet id.
    uint64_t packet_id = 0;
    /// `Hop` (side, type, sequence).
    RouterSideId side = 0;
    DataType ty;
    uint32_t seq = 0;

    static ReplayMarkerKey EndToEnd(uint64_t id) {
        ReplayMarkerKey k;
        k.kind = Kind::EndToEnd;
        k.packet_id = id;
        return k;
    }
    static ReplayMarkerKey Hop(RouterSideId side, DataType ty, uint32_t seq) {
        ReplayMarkerKey k;
        k.kind = Kind::Hop;
        k.side = side;
        k.ty = ty;
        k.seq = seq;
        return k;
    }
};

/// `RouterTxItem`.
struct RouterTxItem {
    struct Broadcast {
        RouterItem data;
        friend bool operator==(const Broadcast&, const Broadcast&) = default;
    };
    struct EndToEndReplay {
        uint64_t packet_id = 0;
        friend bool operator==(const EndToEndReplay&, const EndToEndReplay&) = default;
    };
    struct ToSide {
        std::optional<RouterSideId> src;
        RouterSideId dst = 0;
        RouterItem data;
        friend bool operator==(const ToSide&, const ToSide&) = default;
    };
    struct ReliableReplay {
        RouterSideId dst = 0;
        DataType ty;
        uint32_t seq = 0;
        SharedBytes bytes;
        friend bool operator==(const ReliableReplay&, const ReliableReplay&) = default;
    };

    std::variant<Broadcast, EndToEndReplay, ToSide, ReliableReplay> v;

    RouterTxItem() = default;
    RouterTxItem(Broadcast x) : v(std::move(x)) {}            // NOLINT(google-explicit-constructor)
    RouterTxItem(EndToEndReplay x) : v(std::move(x)) {}       // NOLINT(google-explicit-constructor)
    RouterTxItem(ToSide x) : v(std::move(x)) {}               // NOLINT(google-explicit-constructor)
    RouterTxItem(ReliableReplay x) : v(std::move(x)) {}       // NOLINT(google-explicit-constructor)

    const Broadcast* as_broadcast() const { return std::get_if<Broadcast>(&v); }
    Broadcast* as_broadcast() { return std::get_if<Broadcast>(&v); }
    const EndToEndReplay* as_end_to_end_replay() const { return std::get_if<EndToEndReplay>(&v); }
    const ToSide* as_to_side() const { return std::get_if<ToSide>(&v); }
    ToSide* as_to_side() { return std::get_if<ToSide>(&v); }
    const ReliableReplay* as_reliable_replay() const { return std::get_if<ReliableReplay>(&v); }
    ReliableReplay* as_reliable_replay() { return std::get_if<ReliableReplay>(&v); }

    /// The `RouterItem` of a `Broadcast` or `ToSide` (`Broadcast(data) |
    /// ToSide { data, .. }`), else null.
    const RouterItem* data() const {
        if (const auto* b = as_broadcast()) return &b->data;
        if (const auto* t = as_to_side()) return &t->data;
        return nullptr;
    }
    RouterItem* data() {
        if (auto* b = as_broadcast()) return &b->data;
        if (auto* t = as_to_side()) return &t->data;
        return nullptr;
    }

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// `ByteCost::park_for_queue`.
    Result<void> park_for_queue();
#endif
    /// `ByteCost::byte_cost`.
    size_t byte_cost() const;

    /// `replay_marker_key`.
    std::optional<ReplayMarkerKey> replay_marker_key() const;

    friend bool operator==(const RouterTxItem&, const RouterTxItem&) = default;
};

/// `QueuedDelivery` (`#[repr(u8)]`; append-only private scheduling tags).
enum class QueuedDelivery : uint8_t {
    Untracked,
    OrderedTail,
    Ordered,
    DeferredOrdered,
    DeferredUnordered,
    Unordered,
    ClaimedOrdered,
    ClaimedUnordered,
    LocalOrderedSide,
    DeferredLocalOrderedSide,
    ClaimedLocalOrderedSide,
    ClaimedAnchoredLocalOrderedSide,
};
static_assert(sizeof(QueuedDelivery) == sizeof(uint8_t));
static_assert(static_cast<uint8_t>(QueuedDelivery::Untracked) == 0);
static_assert(static_cast<uint8_t>(QueuedDelivery::ClaimedUnordered) == 7);

inline constexpr uint8_t TX_DISPOSABLE = 1;
inline constexpr uint8_t TX_E2E_CHILD = 8;
#if SEDSNET_FEATURE_STD
inline constexpr uint8_t TX_E2E_RETRY = 16;
#endif
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
inline constexpr uint8_t TX_LATEST_PENDING = 2;
inline constexpr uint8_t TX_HISTORY_OWNED = 4;
inline constexpr uint8_t TX_CANONICAL_OWED = 32;
inline constexpr uint8_t TX_CANONICAL_SERVED = 64;
inline constexpr uint8_t TX_CANONICAL_TURN = TX_CANONICAL_OWED | TX_CANONICAL_SERVED;
inline constexpr uint8_t TX_LATEST_TURN = 128;
inline constexpr uint8_t TX_FRESH = TX_DISPOSABLE | TX_LATEST_PENDING;
#else
inline constexpr uint8_t TX_FRESH = TX_DISPOSABLE;
#endif

/// Transmit queue item with flags (`TxQueued`). Field order as upstream.
struct TxQueued {
    // Cached before queue parking; padding keeps the metadata footprint stable.
    uint8_t disposable = 0;
    RouterTxItem item;
    bool ignore_local = false;
    uint8_t priority = 0;
    QueuedDelivery delivery_state = QueuedDelivery::Untracked;
    uint32_t accepted_type = 0;
    uint64_t deferred_since_ms = 0;
    uint64_t retry_after_ms = 0;

    /// `cost_with_item`: shared with local-side admission; a saturated inner
    /// cost must remain MAX.
    static size_t cost_with_item(size_t item_cost) {
        return sat_add(sat_add(sat_add(item_cost, sizeof(bool)), sizeof(uint8_t)), 2 * sizeof(uint64_t));
    }

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// `ByteCost::park_for_queue`.
    Result<void> park_for_queue() { return item.park_for_queue(); }
#endif
    /// `ByteCost::byte_cost`: the inner item plus the queue metadata.
    size_t byte_cost() const { return cost_with_item(item.byte_cost()); }

    friend bool operator==(const TxQueued&, const TxQueued&) = default;
};

/// `TxClaim`.
struct TxClaim {
    uint32_t token = 0;
    bool ordered = false;
    bool side_retry = false;
};

/// `EgressService` (fields only with `latest-value-egress`).
struct EgressService {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    uint32_t token = 0;
    uint8_t side = 0;
    uint8_t kind = 0;
#endif
};

/// `PackedFrameOffer`: stack-only arguments for one packed-frame offer.
struct PackedFrameOffer {
    DataType ty;
    uint8_t priority = 0;
    EgressService service;
};

/// `PackedFrameOutcome`.
struct PackedFrameOutcome {
    Result<void> result;
    size_t attempts_total = 0;
    size_t sent_bytes = 0;
};

/// `DispatchContext` (`#[derive(Default)]`).
struct DispatchContext {
    // Retain a denied queued replay's service band across side-owned retries.
    uint8_t priority = 0;
    std::optional<TxClaim> claim;
    /// A deferred original's first deferral time; for a dispatched Ordered
    /// side retry (no claim), its order number, kept when the side refuses
    /// it again (see `RouterInner::ordered_side_retry`).
    std::optional<uint64_t> since;
    uint8_t completion_flags = 0;
    bool admitted = false;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    EgressService latest_service;
#endif

    static constexpr uint8_t TERMINAL = 1;
    static constexpr uint8_t OWNER_TRANSFERRED = 2;
    static constexpr uint8_t REFUSED = 4;

    bool refused() const { return (completion_flags & REFUSED) != 0; }
    void mark_refused() { completion_flags |= REFUSED; }

    EgressService egress_service() const {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        return latest_service;
#else
        return EgressService{};
#endif
    }
    bool yielded_canonical_turn() const {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        return latest_service.side != 0 && (completion_flags & TX_CANONICAL_OWED) != 0 && admitted;
#else
        return false;
#endif
    }
    uint8_t canonical_turn_flags() const {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        if ((completion_flags & TX_LATEST_TURN) != 0) return TX_LATEST_TURN;
        if ((completion_flags & TX_CANONICAL_OWED) != 0) {
            return admitted ? TX_CANONICAL_SERVED : static_cast<uint8_t>(completion_flags & TX_CANONICAL_TURN);
        }
#endif
        return 0;
    }

    bool is_terminal() const { return (completion_flags & TERMINAL) != 0; }
    bool owner_transferred() const { return (completion_flags & OWNER_TRANSFERRED) != 0; }
    void mark_terminal() { completion_flags |= TERMINAL; }
    void mark_owner_transferred() { completion_flags |= OWNER_TRANSFERRED; }
};

/// `TxWork`.
struct TxWork {
    TxQueued queued;
    std::optional<TxClaim> claim;
    bool owed_turn = false;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    EgressService service;
#endif
};

inline constexpr size_t PASS_BUSY_SIDES = 8;

/// `PassBusySides`: sides that refused work in the current TX pass, each with
/// the highest queued priority it refused (see upstream for the policy).
/// Pass-local: nothing is retained.
struct PassBusySides {
    std::array<std::pair<uint16_t, uint8_t>, PASS_BUSY_SIDES> entries{};
    uint8_t len = 0;
    /// Priority of the work dispatched since the last pop, if any.
    std::optional<uint8_t> last_priority;
    /// The last pick passed over the recorded sides (their turn is owed).
    bool passed_over = false;
    /// Router time of the first refusal in the current record.
    uint64_t since_ms = 0;

    /// `take_failures` (router/queue_items.cpp).
    void take_failures(RouterInner& st, uint64_t now_ms);
    /// `dispatched`.
    void dispatched(const TxWork& work) { last_priority = work.queued.priority; }
    /// `due`: the recorded refusals have run for over a millisecond.
    bool due(uint64_t now_ms) const { return len != 0 && now_ms >= sat_add_u64(since_ms, 2); }
    /// `clear`.
    void clear() { len = 0; }
    /// `passes_over`.
    bool passes_over(const TxQueued& item) const;
};

/// Do not allow a continuously replenished stream of control traffic to keep
/// an already-queued application packet from ever reaching a transport.
inline constexpr uint8_t MAX_PRIORITY_BURST = 8;
/// Longest fallback re-check interval for a parked unroutable original.
inline constexpr uint64_t UNROUTABLE_RECHECK_MAX_MS = 256;

#if SEDSNET_FEATURE_STD
inline constexpr size_t ACTIVE_QUEUED_TYPE_SLOTS = 16;

/// `ActiveQueuedTypeKey` (`slot` is a `NonZeroU8`).
struct ActiveQueuedTypeKey {
    uint8_t slot = 1;
    uint32_t kind = 0;
};

/// `QueuedTxActivityGuard<'a>`: releases one active queued TX (and its type
/// slot) when destroyed. Moving it disarms the source.
struct QueuedTxActivityGuard {
    const Router* router = nullptr;
    std::optional<ActiveQueuedTypeKey> key;

    QueuedTxActivityGuard(const Router* r, std::optional<ActiveQueuedTypeKey> k) : router(r), key(k) {}
    QueuedTxActivityGuard(QueuedTxActivityGuard&& o) noexcept : router(std::exchange(o.router, nullptr)), key(o.key) {}
    QueuedTxActivityGuard(const QueuedTxActivityGuard&) = delete;
    QueuedTxActivityGuard& operator=(const QueuedTxActivityGuard&) = delete;
    QueuedTxActivityGuard& operator=(QueuedTxActivityGuard&&) = delete;
    /// `Drop` (router/queue_items.cpp).
    ~QueuedTxActivityGuard();
};
#endif

}  // namespace sedsnet::router

namespace sedsnet::queue {
/// Rust `size_of::<RouterRxItem>()` for the receive queues' element caps.
template <>
struct RustSizeOf<router::RouterRxItem> {
    static constexpr size_t value = router::rust_size::ROUTER_RX_ITEM;
};
/// Rust `size_of::<TxQueued>()` for the transmit queue's element cap.
template <>
struct RustSizeOf<router::TxQueued> {
    static constexpr size_t value = router::rust_size::TX_QUEUED;
};
}  // namespace sedsnet::queue
