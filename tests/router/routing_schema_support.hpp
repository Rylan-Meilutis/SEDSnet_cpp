// Helpers shared by the schema sync / schema recovery router tests
// (tests/router/routing_schema_*.cpp, routing_scoped_schema_recovery_test.cpp,
// routing_queued_schema_identity_test.cpp): small C++ stand-ins for the Rust
// test idioms those upstream suites repeat.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "routing_support.hpp"
#include "side_transport.hpp"

namespace sedsnet::routing_test {
// File-local in every test that includes it (no cross-header ODR clashes).
namespace {

using router::DiscoverySenderState;
using router::DiscoverySideThrottleState;
using router::QueuedDelivery;
using router::RouterInner;
using router::RouterItem;
using router::RouterTxItem;
using router::SchemaResponsePhase;
using router::TxQueued;
using RouterPtr = std::shared_ptr<Router>;

/// `Box::new(move || clock.load(Ordering::Relaxed))` over a shared atomic.
inline std::unique_ptr<router::Clock> atomic_clock(std::shared_ptr<std::atomic<uint64_t>> clock) {
    return router::make_fn_clock([clock]() { return clock->load(std::memory_order_relaxed); });
}

/// `Box::new(|| value)`.
inline std::unique_ptr<router::Clock> fixed_clock(uint64_t value) {
    return router::make_fn_clock([value]() { return value; });
}

inline std::shared_ptr<std::atomic<uint64_t>> shared_time(uint64_t start) {
    return std::make_shared<std::atomic<uint64_t>>(start);
}

/// `RouterConfig::new([]).with_sender(name)`.
inline RouterConfig sender_config(std::string_view name) { return RouterConfig::make({}).with_sender(name); }

/// `matches!(result, Err(TelemetryError::Io(_)))`.
inline bool is_io_err(const Result<void>& result) {
    return result.is_err() && result.error().kind() == TelemetryError::Kind::Io;
}

/// `matches!(result, Err(TelemetryError::Io(msg)))`.
template <class T>
bool is_io_err_msg(const Result<T>& result, std::string_view msg) {
    return result.is_err() && result.error().is(TelemetryError::Kind::Io, msg);
}

/// `crate::shared_bytes::convert(bytes)` into the router's queued bytes.
inline router::SharedBytes router_bytes(sedsnet::SharedSlice<uint8_t> bytes) {
    return shared_bytes::convert<router::SharedBytes>(std::move(bytes));
}

/// `Arc::<[u8]>::from(bytes)`.
inline sedsnet::SharedSlice<uint8_t> arc_bytes(std::span<const uint8_t> bytes) { return sedsnet::SharedSlice<uint8_t>::copy_from(bytes); }
inline sedsnet::SharedSlice<uint8_t> arc_bytes(std::initializer_list<uint8_t> bytes) {
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(bytes.begin(), bytes.size()));
}

/// `x.to_le_bytes()` of a u32 / u64.
inline std::vector<uint8_t> le_bytes_u32(uint32_t v) {
    return {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16),
            static_cast<uint8_t>(v >> 24)};
}
inline std::vector<uint8_t> le_bytes_u64(uint64_t v) {
    std::vector<uint8_t> out(8);
    for (size_t i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i));
    return out;
}

/// `TxQueued { disposable: TX_DISPOSABLE, item: ToSide { src: None, dst, data },
/// ignore_local: true, priority, delivery_state: Untracked, .. 0 }`.
inline TxQueued to_side_queued(RouterSideId dst, RouterItem data, uint8_t priority, uint64_t retry_after_ms = 0) {
    TxQueued queued;
    queued.disposable = router::TX_DISPOSABLE;
    queued.item = RouterTxItem::ToSide{std::nullopt, dst, std::move(data)};
    queued.ignore_local = true;
    queued.priority = priority;
    queued.delivery_state = QueuedDelivery::Untracked;
    queued.accepted_type = 0;
    queued.deferred_since_ms = 0;
    queued.retry_after_ms = retry_after_ms;
    return queued;
}

/// `RouterTxItem::ToSide { src: None, dst, data: RouterItem::Packet(packet) }`.
inline RouterTxItem to_side_packet(RouterSideId dst, Packet packet) {
    return RouterTxItem::ToSide{std::nullopt, dst, RouterItem::from_packet(std::move(packet))};
}

/// Upstream `#[cfg(test)] Router::send_reliable_to_side_with_progress`.
inline Result<void> send_reliable_to_side_with_progress(const Router& router, RouterSideId side, RouterItem data,
                                                        bool relayed, bool& admitted) {
    auto admission = router.admit_side_tx(side);
    if (admission.is_err()) return Err(admission.error());
    return router.send_reliable_to_admitted_side_with_service(admission.value(), std::move(data), relayed, admitted,
                                                             router::EgressService{});
}

/// Upstream `#[cfg(test)] Router::send_reliable_to_side`.
inline Result<void> send_reliable_to_side(const Router& router, RouterSideId side, RouterItem data, bool relayed) {
    bool admitted = false;
    return send_reliable_to_side_with_progress(router, side, std::move(data), relayed, admitted);
}

/// Upstream `#[cfg(test)] Router::call_side_tx_handler`.
inline Result<void> call_side_tx_handler(const Router& router, RouterSideId side,
                                         const router::RouterTxHandlerFn& handler, const RouterItem& data,
                                         bool relayed) {
    auto admission = router.admit_side_tx(side);
    if (admission.is_err()) return Err(admission.error());
    bool admitted = false;
    return router.call_side_tx_handler_admitted_with_service(admission.value(), handler, data, relayed, admitted,
                                                            router::EgressService{});
}

/// Upstream `#[cfg(test)] Router::send_side_frames_resumable`.
template <class F>
Result<void> send_side_frames_resumable(const Router& router, RouterSideId side,
                                        side_transport::SideTransportFrames frames, F&& send) {
    return router.send_side_frames_resumable_with_service(side, std::move(frames), router::EgressService{},
                                                          std::forward<F>(send));
}

/// Upstream `#[cfg(test)] Router::pop_next_queued_control_rx_item`.
inline Result<std::optional<router::RouterRxItem>> pop_next_queued_control_rx_item(const Router& router) {
    bool done = false;
    return router.pop_next_queued_control_rx_item_or_timeouts(std::nullopt, std::nullopt, done);
}

/// `st.discovery_routes.entry(side).or_default().announcers.insert(name, Box::new(state))`.
inline void insert_announcer(RouterInner& st, RouterSideId side, std::string name, DiscoverySenderState state) {
    st.discovery_routes.get_mut()[side].announcers.insert_or_assign(
        std::move(name), std::make_unique<DiscoverySenderState>(std::move(state)));
}

/// `DiscoverySenderState { advertised_address, has_full_topology: true,
/// last_seen_ms, ..Default::default() }`.
inline DiscoverySenderState full_topology_peer(uint32_t address, uint64_t last_seen_ms) {
    DiscoverySenderState state;
    state.advertised_address = address;
    state.has_full_topology = true;
    state.last_seen_ms = last_seen_ms;
    return state;
}

/// `st.discovery_routes[&side].announcers[name]` (panics when absent).
inline const DiscoverySenderState& announcer(const RouterInner& st, RouterSideId side, std::string_view name) {
    const router::DiscoverySideState* route = st.discovery_routes.find(side);
    if (route == nullptr) std::abort();
    auto it = route->announcers.find(name);
    if (it == route->announcers.end()) std::abort();
    return *it->second;
}

/// Little-endian u32 scope words (`scope_addresses`).
inline std::vector<uint32_t> scope_addresses(std::span<const uint8_t> bytes) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i + 4 <= bytes.size(); i += 4) {
        out.push_back(static_cast<uint32_t>(bytes[i]) | (static_cast<uint32_t>(bytes[i + 1]) << 8) |
                      (static_cast<uint32_t>(bytes[i + 2]) << 16) | (static_cast<uint32_t>(bytes[i + 3]) << 24));
    }
    return out;
}

inline size_t count_type(const std::vector<Packet>& packets, DataType ty) { return count_packets_of_type(packets, ty); }

inline size_t count_types(const std::vector<DataType>& types, DataType ty) {
    size_t n = 0;
    for (DataType t : types) n += t == ty ? 1 : 0;
    return n;
}

/// A packet side capturing only the data types it sees.
struct TypeLog {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<DataType>> types = std::make_shared<std::vector<DataType>>();

    ArcFn<Result<void>(const Packet&)> handler() const {
        auto m = mu;
        auto t = types;
        return ArcFn<Result<void>(const Packet&)>([m, t](const Packet& p) -> Result<void> {
            std::lock_guard<std::mutex> lock(*m);
            t->push_back(p.data_type());
            return Ok();
        });
    }
    std::vector<DataType> snapshot() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *types;
    }
};

/// `Arc<AtomicUsize>::try_update(.., |n| n.checked_sub(1))`: consumes one
/// credit; false when none is left.
inline bool take_credit(std::atomic<size_t>& credit) {
    size_t available = credit.load();
    while (available != 0) {
        if (credit.compare_exchange_weak(available, available - 1)) return true;
    }
    return false;
}

}  // namespace
}  // namespace sedsnet::routing_test
