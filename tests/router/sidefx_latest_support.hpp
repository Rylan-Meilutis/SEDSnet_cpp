// Shared helpers for the latest-value egress tests (upstream
// src/router/latest/tests.rs plus the `#[cfg(test)]` router helpers those
// tests call).
#pragma once

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "crc32.hpp"
#include "discovery.hpp"
#include "router.hpp"
#include "side_transport_test_support.hpp"
#include "wire_format.hpp"

namespace sedsnet::router::latest_test {

using Bytes = std::vector<uint8_t>;
using RouterPtr = std::shared_ptr<Router>;

/// `.unwrap()`: a failed result fails the running test (gtest catches the
/// exception and reports it).
template <class T>
T must(Result<T> r) {
    if (r.is_err()) throw std::runtime_error("unwrap on Err: " + std::string(r.error().message()));
    return std::move(r).value();
}
inline void must(Result<void> r) {
    if (r.is_err()) throw std::runtime_error("unwrap on Err: " + std::string(r.error().message()));
}

inline TelemetryError busy_error() { return TelemetryError::Io("side tx busy"); }

inline bool is_handler_error(const TelemetryError& e) { return e.is(TelemetryError::Kind::HandlerError); }

/// `AtomicUsize::try_update(.., |n| n.checked_sub(by))`: `true` when taken.
inline bool take_credit(std::atomic<size_t>& credit, size_t by) {
    size_t cur = credit.load();
    while (true) {
        if (cur < by) return false;
        if (credit.compare_exchange_weak(cur, cur - by)) return true;
    }
}

inline Bytes to_vec(std::span<const uint8_t> s) { return Bytes(s.begin(), s.end()); }

/// `schema(name, reliable, priority)`.
inline std::pair<DataType, DataEndpoint> schema(std::string_view name, ReliableMode reliable, uint8_t priority) {
    const DataEndpoint ep = must(config::register_endpoint(name, false));
    const DataType ty = must(config::register_data_type(
        name, MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), reliable, priority));
    return {ty, ep};
}

/// `packet(ty, ep, sender, tick, n)`.
inline RouterItem packet(DataType ty, std::vector<DataEndpoint> ep, std::string_view sender, uint64_t tick, size_t n) {
    return RouterItem::from_packet(must(Packet::make(ty, ep, sender, tick,
                                                     sedsnet::SharedSlice<uint8_t>::from_vector(
                                                         std::vector<uint8_t>(n, static_cast<uint8_t>(tick))))));
}

inline RouterItem packed(sedsnet::SharedSlice<uint8_t> bytes) {
    return RouterItem::from_packed(shared_bytes::convert<SharedBytes>(std::move(bytes)));
}

/// `queued(side, data)`.
inline TxQueued queued(RouterSideId side, RouterItem data) {
    TxQueued q;
    q.disposable = TX_DISPOSABLE | TX_LATEST_PENDING;
    q.item = RouterTxItem::ToSide{std::nullopt, side, std::move(data)};
    q.ignore_local = true;
    q.priority = 0;
    q.delivery_state = QueuedDelivery::Untracked;
    q.accepted_type = 0;
    q.deferred_since_ms = 0;
    q.retry_after_ms = 0;
    return q;
}

inline RouterConfig config_with_sender(std::string_view sender, std::vector<EndpointHandler> handlers = {}) {
    return RouterConfig::make(std::move(handlers)).with_sender(sender);
}

/// A router reading a shared millisecond clock.
inline RouterPtr router_with_clock(RouterConfig cfg, std::shared_ptr<std::atomic<uint64_t>> now) {
    return Router::new_with_clock(std::move(cfg), make_fn_clock([now]() -> uint64_t { return now->load(); }));
}
inline RouterPtr router_at(RouterConfig cfg, uint64_t fixed) {
    return Router::new_with_clock(std::move(cfg), make_fn_clock([fixed]() -> uint64_t { return fixed; }));
}

/// `setup()`.
inline std::pair<RouterPtr, RouterSideId> setup() {
    auto router = router_at(config_with_sender("GS"), 0);
    const RouterSideId side = router->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> {
        return Ok();
    });
    router->clear_tx_queue();
    return {router, side};
}

/// `View::timestamp` (test-only upstream).
inline uint64_t view_timestamp(const View& v) {
    if (const auto* p = std::get_if<const Packet*>(&v.v)) return (*p)->timestamp();
    return std::get<wire_format::RoutingFrameInfo>(v.v).envelope.timestamp_ms;
}

inline const RouterItem& side_data(const TxQueued& q) {
    const auto* to_side = q.item.as_to_side();
    if (to_side == nullptr) throw std::runtime_error("side owner");
    return to_side->data;
}

/// `ticks(st)`.
inline std::vector<uint64_t> ticks(const RouterInner& st) {
    std::vector<uint64_t> out;
    for (const TxQueued& q : st.transmit_queue.iter()) {
        auto ts = with_view<uint64_t>(side_data(q), [](const View& v) { return view_timestamp(v); });
        if (!ts) throw std::runtime_error("unviewable owner");
        out.push_back(*ts);
    }
    return out;
}

/// `Router::pop_transmit_queue_locked` (`#[cfg(test)]` upstream).
inline std::optional<TxWork> pop_transmit_queue_locked(RouterInner& st, uint64_t now_ms, bool control_only) {
    PassBusySides busy;
    return Router::pop_transmit_queue_skipping(st, now_ms, control_only, busy);
}

/// `Router::send_reliable_to_side` (`#[cfg(test)]` upstream).
inline Result<void> send_reliable_to_side(const Router& router, RouterSideId side, RouterItem data, bool relayed) {
    SEDS_TRY_ASSIGN(SideTxAdmission admission, router.admit_side_tx(side));
    bool admitted = false;
    return router.send_reliable_to_admitted_side_with_service(admission, std::move(data), relayed, admitted,
                                                              EgressService{});
}

/// `st.side_transport.entry(side).or_default()`.
inline SideTransportState& transport_entry(RouterInner& st, RouterSideId side) {
    auto& slot = st.side_transport[side];
    if (!slot) slot = std::make_unique<SideTransportState>();
    return *slot;
}

/// The number of live transmit cursors of `side` (upstream counts
/// `"Some(SideTxCursor"` in the `Debug` form of `tx_chunk_progress`).
inline size_t live_cursors(const RouterInner& st, RouterSideId side) {
    auto it = st.side_transport.find(side);
    if (it == st.side_transport.end() || !it->second->tx_chunk_progress) return 0;
    const auto& slots = it->second->tx_chunk_progress->slots();
    return static_cast<size_t>(std::count_if(slots.begin(), slots.end(), [](const auto& s) { return s.has_value(); }));
}

inline bool progress_idle(const RouterInner& st, RouterSideId side) {
    return st.side_transport.at(side)->tx_chunk_progress->is_idle();
}

/// `include_bytes!("../../../tests/captured-local-gs.bin")`.
inline const Bytes& captured_local_gs() {
    static const Bytes bytes = [] {
        std::ifstream in(std::string(SEDSNET_TEST_FIXTURES) + "/../router/data/captured-local-gs.bin", std::ios::binary);
        Bytes out((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (out.empty()) throw std::runtime_error("missing tests/router/data/captured-local-gs.bin");
        return out;
    }();
    return bytes;
}

inline Packet unpack(std::span<const uint8_t> raw) { return must(wire_format::unpack_packet(raw)); }

/// Decode a side frame on `receiver`; the canonical frame once complete.
inline std::optional<Bytes> decode(const Router& receiver, RouterSideId input, std::span<const uint8_t> frame) {
    auto out = must(receiver.decode_side_transport_frame(input, frame));
    if (!out) return std::nullopt;
    return to_vec(std::span<const uint8_t>(*out));
}

/// The chunk transfer id of a chunk frame (`test_parse_chunk_frame(raw).unwrap().0`).
inline uint32_t chunk_transfer(std::span<const uint8_t> raw) {
    auto parsed = test::test_parse_chunk_frame(raw);
    if (!parsed) throw std::runtime_error("not a chunk frame");
    return std::get<0>(*parsed);
}

using CatalogRecord = std::pair<uint64_t, Bytes>;

inline void sort_by_id(std::vector<CatalogRecord>& v) {
    std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
}

/// A side callback capturing accepted frames.
struct Captured {
    std::mutex mu;
    std::vector<Bytes> frames;
    void push(std::span<const uint8_t> raw) {
        std::lock_guard<std::mutex> g(mu);
        frames.push_back(to_vec(raw));
    }
    std::vector<Bytes> take() {
        std::lock_guard<std::mutex> g(mu);
        return std::exchange(frames, {});
    }
    size_t len() {
        std::lock_guard<std::mutex> g(mu);
        return frames.size();
    }
    std::vector<Bytes> snapshot() {
        std::lock_guard<std::mutex> g(mu);
        return frames;
    }
};


/// The finite-radio scene of the fragmented-report tests: a router "RF" with
/// a 1 MiB queue budget and an 80-byte side that takes at most `allowance`
/// bytes per pass (each accepted frame optionally advancing the clock).
struct FiniteRadio {
    std::shared_ptr<std::atomic<uint64_t>> now = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<size_t>> allowance = std::make_shared<std::atomic<size_t>>(80);
    std::shared_ptr<Captured> accepted = std::make_shared<Captured>();
    RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(80);
    RouterPtr router;
    RouterSideId side = 0;

    explicit FiniteRadio(bool advance_clock) {
        const auto memory = must(config::RuntimeMemoryConfig::make(1024 * 1024, 128, 4096, 1.5));
        router = router_with_clock(must(config_with_sender("RF").with_memory_config(memory)), now);
        side = router->add_side_packed_with_options(
            "finite-radio",
            [allowance = allowance, accepted = accepted, now = now,
             advance_clock](std::span<const uint8_t> raw) -> Result<void> {
                EXPECT_LE(raw.size(), 80u);
                if (!take_credit(*allowance, raw.size())) return busy_error();
                accepted->push(raw);
                // Finite accepted work consumes the public dispatch budget, so
                // a pre-policy pass services one real owner instead of
                // draining all.
                if (advance_clock) now->fetch_add(1);
                return Ok();
            },
            options);
        router->clear_tx_queue();
    }

    /// Queue `count` discovery catalogs named `<prefix><n>` at schema
    /// priority; their (id, payload) records.
    std::vector<CatalogRecord> queue_catalogs(const std::string& prefix, int count, size_t min_size) {
        std::vector<CatalogRecord> expected;
        for (int n = 0; n < count; ++n) {
            const Packet catalog = must(discovery::build_discovery_schema(prefix + std::to_string(n), 0));
            must(discovery::decode_discovery_schema(catalog));
            EXPECT_GT(catalog.data_size(), min_size);
            expected.emplace_back(catalog.packet_id(), to_vec(catalog.payload()));
            TxQueued owner = queued(side, RouterItem::from_packet(catalog));
            owner.priority = transport_priority(DataType::DISCOVERY_SCHEMA);
            must(router->state.lock()->push_transmit(std::move(owner)));
        }
        return expected;
    }

    RouterPtr receiver(std::string_view sender) const {
        auto rx = router_with_clock(config_with_sender(sender), now);
        return rx;
    }
};


/// What the fresh-report drain loop observed.
struct DrainState {
    std::vector<CatalogRecord> completed_catalogs;
    bool original_received = false;
    std::vector<std::pair<uint64_t, TelemetryError>> errors;
};

/// The shared drain loop of the late-fragmented-report tests: up to 5000
/// passes of 80 bytes, each accepted frame decoded on `receiver`, until the
/// large `original` and every catalog completed or a dispatch fails.
/// `on_frame` sees each accepted frame before it is decoded. (Upstream also
/// records per-pass `Debug` diagnostics for an `eprintln!`; not ported.)
inline DrainState drain_fresh(FiniteRadio& f, const Router& receiver, RouterSideId input, const Packet& original,
                              size_t expected_catalogs, DynFnMut<void(const Bytes&, const DrainState&)> on_frame) {
    DrainState state;
    for (int i = 0; i < 5000; ++i) {
        f.allowance->store(80);
        const uint64_t at = f.now->load();
        auto result = f.router->dispatch_tx_queue_with_timeout(1);
        for (const auto& frame : f.accepted->take()) {
            on_frame(frame, state);
            if (auto raw = decode(receiver, input, frame)) {
                const Packet p = unpack(*raw);
                if (p.data_type() == DataType::DISCOVERY_SCHEMA) {
                    state.completed_catalogs.emplace_back(p.packet_id(), to_vec(p.payload()));
                }
                if (p.packet_id() == original.packet_id()) {
                    EXPECT_TRUE(p == original) << "actual independent receiver gets the exact large fresh owner";
                    EXPECT_FALSE(state.original_received) << "large original completes only once";
                    EXPECT_LE(sat_sub_u64(f.now->load(), original.timestamp()), 1500u)
                        << "original source-forward age gate is unchanged";
                    state.original_received = true;
                }
            }
        }
        if (result.is_err()) {
            state.errors.emplace_back(at, result.error());
            break;
        }
        if (state.original_received && state.completed_catalogs.size() == expected_catalogs) break;
        f.now->fetch_add(1);
    }
    return state;
}

}  // namespace sedsnet::router::latest_test

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD
