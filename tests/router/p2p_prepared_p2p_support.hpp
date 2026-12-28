// Shared helpers for the prepared-P2P and published-tuple tests: upstream
// src/router/prepared_p2p/tests.rs (`local`, `snapshot`, `bytes`, `Pair`)
// and src/router/published_p2p_tuple_causal.rs (`Mesh`).
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "router.hpp"

namespace sedsnet::test_p2p {

using namespace sedsnet::router;

/// Rust `.unwrap()` on a `TelemetryResult<T>`.
template <class T>
T unwrap(Result<T> r, const char* what = "unwrap") {
    if (!r.is_ok()) {
        std::fprintf(stderr, "%s: %s\n", what, r.error().to_string().c_str());
        std::abort();
    }
    return std::move(r).value();
}
inline void unwrap(Result<void> r, const char* what = "unwrap") {
    if (r.is_err()) {
        std::fprintf(stderr, "%s: %s\n", what, r.error().to_string().c_str());
        std::abort();
    }
}
/// Rust `.unwrap()` on a `Result<T, E>` with a non-TelemetryError `E`.
template <class T, class E>
T unwrap_ok(Expected<T, E> r, const char* what = "unwrap") {
    if (!r.is_ok()) {
        std::fprintf(stderr, "%s: unexpected Err(%d)\n", what, static_cast<int>(r.error()));
        std::abort();
    }
    return std::move(r).value();
}
/// `assert_eq!(result, Err(e))`.
template <class T, class E>
bool is_err(const Expected<T, E>& r, E e) {
    return r.is_err() && r.error() == e;
}

inline std::span<const uint8_t> b(std::string_view s) {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}
inline std::vector<uint8_t> v(std::string_view s) { return {s.begin(), s.end()}; }

inline std::shared_ptr<Router> local(const std::shared_ptr<std::atomic<bool>>& inside) {
    // Establish the ordinary P2P schema before budget baselines or try-only
    // registry inspection.
    (void)message_meta(DataType::P2P_MESSAGE);
    auto observed = inside;
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("LOCAL").with_static_address(11),
                                         make_fn_clock([observed]() -> uint64_t {
                                             if (observed->load(std::memory_order_seq_cst)) {
                                                 ADD_FAILURE() << "clock under admission guard";
                                             }
                                             return 10000;
                                         }));
    router->clear_queues();
    return router;
}

using P2pSnapshot =
    std::tuple<uint64_t, uint32_t, std::vector<std::tuple<uint32_t, uint32_t, uint32_t>>, size_t, size_t, size_t>;
inline P2pSnapshot snapshot(const Router& router) {
    auto st = router.state.lock();
    const auto& s = *st->local_services;
    std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> sessions;
    for (const auto& [id, session] : s.p2p_stream_sessions) {
        sessions.emplace_back(id, session.next_sequence, session.peer_stream_id);
    }
    return {st->p2p_revision,         s.next_p2p_stream_id,     std::move(sessions),
            st->transmit_queue.len(), st->received_queue.len(), st->shared_queue_bytes_used()};
}

inline std::vector<std::vector<uint8_t>> bytes(const PreparedP2p& plan) {
    std::vector<std::vector<uint8_t>> out;
    for (const auto& item : plan.frames) {
        if (!item.has_value()) continue;
        const auto* packed = item->as_packed();
        if (packed == nullptr) {
            std::fprintf(stderr, "frozen packed frames required\n");
            std::abort();
        }
        auto span = packed->span();
        out.emplace_back(span.begin(), span.end());
    }
    return out;
}

/// `send_p2p_stream_to_hostname` (`#[cfg(test)]` upstream): resolve, then
/// send a raw stream section.
inline Result<void> send_stream_to_hostname(const Router& r, std::string_view hostname, P2pPort dst_port,
                                            P2pPort src_port, std::span<const uint8_t> section) {
    auto dst = r.resolve_hostname(hostname);
    if (!dst.has_value()) return Err(TelemetryError::BadArg());
    return r.send_p2p_stream_to_entry(std::move(*dst), dst_port, src_port, section);
}

/// The stream section of a packed P2P wire frame, if it is one.
inline std::optional<P2pStreamDecoded> wire_stream_frame(std::span<const uint8_t> wire) {
    auto p = wire_format::unpack_packet(wire);
    if (!p.is_ok() || p.value().data_type() != DataType::P2P_MESSAGE) return std::nullopt;
    auto message = Router::decode_p2p_payload(p.value().payload());
    if (!message.is_ok()) return std::nullopt;
    auto frame = Router::decode_p2p_stream_payload(message.value());
    if (!frame.is_ok()) return std::nullopt;
    return frame.value();
}


struct Pair {
    std::shared_ptr<Router> a;
    std::shared_ptr<Router> b;
    std::shared_ptr<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>> ab =
        std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
    std::shared_ptr<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>> ba =
        std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
    size_t aside = 0;
    size_t bside = 0;

    Pair() {
        a = Router::new_with_clock(RouterConfig::make({}).with_sender("A").with_static_address(21),
                                   make_fn_clock([]() -> uint64_t { return 10000; }));
        b = Router::new_with_clock(RouterConfig::make({}).with_sender("B").with_static_address(22),
                                   make_fn_clock([]() -> uint64_t { return 10000; }));
        auto send_ab = ab;
        aside = a->add_side_packed("ab", [send_ab](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lk(send_ab->first);
            send_ab->second.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        });
        auto send_ba = ba;
        bside = b->add_side_packed("ba", [send_ba](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lk(send_ba->first);
            send_ba->second.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        });
        unwrap(a->announce_discovery());
        unwrap(b->announce_discovery());
        pump();
        a->clear_queues();
        b->clear_queues();
    }

    void pump() const {
        for (int i = 0; i < 20; ++i) {
            unwrap(a->process_all_queues_with_timeout(0));
            unwrap(b->process_all_queues_with_timeout(0));
            std::vector<std::vector<uint8_t>> to_b;
            {
                std::lock_guard<std::mutex> lk(ab->first);
                to_b = std::exchange(ab->second, {});
            }
            for (const auto& wire : to_b) unwrap(b->rx_packed_from_side(wire, bside));
            std::vector<std::vector<uint8_t>> to_a;
            {
                std::lock_guard<std::mutex> lk(ba->first);
                to_a = std::exchange(ba->second, {});
            }
            for (const auto& wire : to_a) unwrap(a->rx_packed_from_side(wire, aside));
        }
    }
};

/// `Seen` (published_p2p_tuple_causal.rs).
struct Seen {
    P2pStreamEventKind kind;
    uint32_t id;
    std::string peer;
    uint32_t source;
    std::vector<uint8_t> data;
};

/// One queued wire frame: (destination node, destination side, bytes).
using WireFrame = std::tuple<size_t, size_t, std::vector<uint8_t>>;

template <class T>
struct Shared {
    std::mutex mu;
    T value;
    T take() {
        std::lock_guard<std::mutex> lk(mu);
        return std::exchange(value, T{});
    }
    T clone() {
        std::lock_guard<std::mutex> lk(mu);
        return value;
    }
};

/// `Mesh` (published_p2p_tuple_causal.rs): CLIENT_A, SERVICE_B and CLIENT_C
/// fully connected by packed sides; SERVICE_B serves port 90, CLIENT_A
/// listens on port 91.
struct Mesh {
    std::vector<std::shared_ptr<Router>> nodes;
    std::shared_ptr<Shared<std::vector<WireFrame>>> wire = std::make_shared<Shared<std::vector<WireFrame>>>();
    std::shared_ptr<Shared<std::vector<Seen>>> server = std::make_shared<Shared<std::vector<Seen>>>();
    std::shared_ptr<Shared<std::vector<Seen>>> client = std::make_shared<Shared<std::vector<Seen>>>();

    Mesh() : Mesh(true) {}
    explicit Mesh(bool reliable) {
        const char* names[] = {"CLIENT_A", "SERVICE_B", "CLIENT_C"};
        for (uint32_t i = 0; i < 3; ++i) {
            nodes.push_back(Router::new_with_clock(RouterConfig::make({})
                                                       .with_sender(names[i])
                                                       .with_static_address(31 + i)
                                                       .with_reliable_enabled(reliable),
                                                   make_fn_clock([]() -> uint64_t { return 10000; })));
        }
        const std::pair<size_t, size_t> links[] = {{0, 1}, {0, 2}, {1, 2}};
        for (auto [left, right] : links) {
            auto destination = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
            auto slot = destination;
            auto queue = wire;
            const size_t a = nodes[left]->add_side_packed(
                std::to_string(left) + "-" + std::to_string(right),
                [queue, slot, right](std::span<const uint8_t> w) -> Result<void> {
                    std::lock_guard<std::mutex> lk(queue->mu);
                    queue->value.emplace_back(right, slot->load(std::memory_order_seq_cst),
                                              std::vector<uint8_t>(w.begin(), w.end()));
                    return Ok();
                });
            auto queue2 = wire;
            const size_t side_b = nodes[right]->add_side_packed(
                std::to_string(right) + "-" + std::to_string(left),
                [queue2, left, a](std::span<const uint8_t> w) -> Result<void> {
                    std::lock_guard<std::mutex> lk(queue2->mu);
                    queue2->value.emplace_back(left, a, std::vector<uint8_t>(w.begin(), w.end()));
                    return Ok();
                });
            destination->store(side_b, std::memory_order_seq_cst);
        }
        auto record = [](std::shared_ptr<Shared<std::vector<Seen>>> output) {
            return [output](P2pStreamEvent e) -> Result<void> {
                std::lock_guard<std::mutex> lk(output->mu);
                output->value.push_back(Seen{e.kind, e.stream_id, std::string(e.peer_hostname), e.peer_stream_id,
                                             std::vector<uint8_t>(e.payload.begin(), e.payload.end())});
                return Ok();
            };
        };
        unwrap(nodes[1]->bind_p2p_stream_port(90, record(server)));
        unwrap(nodes[0]->bind_p2p_stream_port(91, record(client)));
        for (const auto& n : nodes) unwrap(n->announce_discovery());
        pump();
    }

    void pump() const {
        for (int i = 0; i < 30; ++i) {
            for (const auto& n : nodes) unwrap(n->process_all_queues_with_timeout(0));
            auto pending = wire->take();
            for (const auto& [to, side, w] : pending) {
                EXPECT_NE(side, SIZE_MAX);
                unwrap(nodes[to]->rx_packed_from_side(w, side));
            }
        }
    }
};

}  // namespace sedsnet::test_p2p
