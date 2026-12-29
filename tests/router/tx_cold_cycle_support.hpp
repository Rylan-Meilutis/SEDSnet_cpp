// Port of upstream src/tests/router_cold_cycle_trace.rs: the shared fixture
// (a mesh of routers joined by packed small-packet links, one ordered
// network variable written by router 0) and helpers of the cold cycle trace
// tests (tests/router/tx_cold_cycle_*_test.cpp).
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "router/test_hooks.hpp"
#include "shared_bytes.hpp"
#include "wire_format.hpp"

namespace sedsnet::test::cold_cycle {

using namespace sedsnet::router;

/// `Wire = Arc<Mutex<Vec<Vec<u8>>>>`.
struct WireBuf {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;

    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> g(m);
        frames.emplace_back(b.begin(), b.end());
    }
    /// `std::mem::take(&mut *wire.lock().unwrap())`.
    std::vector<std::vector<uint8_t>> take() {
        std::lock_guard<std::mutex> g(m);
        std::vector<std::vector<uint8_t>> out;
        out.swap(frames);
        return out;
    }
    void clear() {
        std::lock_guard<std::mutex> g(m);
        frames.clear();
    }
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> g(m);
        return frames;
    }
};
using Wire = std::shared_ptr<WireBuf>;

inline Wire new_wire() { return std::make_shared<WireBuf>(); }

/// `.unwrap()` that fails the test (and stops it) on an error.
template <class T>
T unwrap(Result<T> r, const char* what = "unwrap") {
    if (r.is_err()) {
        throw std::runtime_error(std::string(what) + ": called `Result::unwrap()` on an `Err` value: " +
                                 r.error().to_string());
    }
    return std::move(r).value();
}
inline void unwrap(Result<void> r, const char* what = "unwrap") {
    if (r.is_err()) {
        throw std::runtime_error(std::string(what) + ": called `Result::unwrap()` on an `Err` value: " +
                                 r.error().to_string());
    }
}

/// `p.payload() == id.to_le_bytes()`.
inline bool payload_is_id(std::span<const uint8_t> payload, uint64_t id) {
    if (payload.size() != 8) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (payload[i] != static_cast<uint8_t>(id >> (8 * i))) return false;
    }
    return true;
}

/// `peek_envelope(bytes).is_ok_and(|e| e.ty == ty)`.
inline bool envelope_is(std::span<const uint8_t> bytes, DataType ty) {
    auto e = wire_format::peek_envelope(bytes);
    return e.is_ok() && e.value().ty == ty;
}

/// `unpack_packet(b).is_ok_and(|p| p.data_type() == ReliableAck && p.payload() == id.to_le_bytes())`.
inline bool is_ack_for(std::span<const uint8_t> bytes, uint64_t id) {
    auto p = wire_format::unpack_packet(bytes);
    return p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK && payload_is_id(p.value().payload(), id);
}

/// The packed bytes of a `RouterItem`: `Packed(b) => b.to_vec()`,
/// `Packet(p) => pack_packet(&p).to_vec()`.
inline std::vector<uint8_t> item_wire(const RouterItem& data) {
    if (const SharedBytes* b = data.as_packed()) {
        return unwrap(shared_bytes::with_slice(
            *b, [](std::span<const uint8_t> v) { return std::vector<uint8_t>(v.begin(), v.end()); }));
    }
    auto bytes = wire_format::pack_packet(*data.as_packet());
    return std::vector<uint8_t>(bytes.span().begin(), bytes.span().end());
}

/// `Arc::<[u8]>::from([value])`.
inline sedsnet::SharedSlice<uint8_t> one_byte(uint8_t value) {
    const uint8_t b[1] = {value};
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(b, 1));
}

/// `Packet::new(ty, &[ep], sender, ts, payload).unwrap().with_nonce(nonce)`.
inline Packet make_packet(DataType ty, DataEndpoint ep, std::string_view sender, uint64_t ts,
                          sedsnet::SharedSlice<uint8_t> payload, uint16_t nonce) {
    return unwrap(Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, ts, std::move(payload)))
        .with_nonce(nonce);
}

/// `register_data_type_with_description(name, "", Static(1, UInt8, Data), &[ep], mode, priority)`.
inline DataType register_u8_type(const char* name, DataEndpoint ep, ReliableMode mode, uint8_t priority) {
    return unwrap(config::register_data_type_with_description(
        name, "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), mode, priority));
}

/// Upstream's `#[cfg(test)] Router::note_reliable_return_route`: acquire and
/// immediately retire one admission lease.
inline bool note_reliable_return_route(const Router& router, RouterSideId side, uint64_t packet_id) {
    auto guard = router.begin_reliable_local_admission(side, packet_id);
    return guard.is_ok() && guard.value().has_value();
}

/// `std::sync::mpsc::sync_channel(1)` carrying `()`: a one-shot signal.
class Signal {
public:
    void send() {
        std::lock_guard<std::mutex> g(m_);
        ++count_;
        cv_.notify_all();
    }
    void recv() {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return count_ > 0; });
        --count_;
    }
    bool recv_timeout(std::chrono::milliseconds t) {
        std::unique_lock<std::mutex> lk(m_);
        if (!cv_.wait_for(lk, t, [&] { return count_ > 0; })) return false;
        --count_;
        return true;
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    size_t count_ = 0;
};

struct Link {
    size_t from;
    size_t to;
    RouterSideId side;
    Wire wire;
    std::shared_ptr<std::atomic<bool>> blocked;
};

/// `describe`: trace print of a wire frame of the fixture's type (or a
/// managed variable request).
inline void describe(DataType ty, const char* kase, const char* event, uint64_t at, size_t from, size_t to,
                     std::span<const uint8_t> bytes) {
    auto info = wire_format::peek_frame_info(bytes);
    if (info.is_err()) return;
    if (!(info.value().envelope.ty == ty || info.value().envelope.ty == DataType::MANAGED_VARIABLE_REQUEST)) return;
    auto p = wire_format::unpack_packet(bytes);
    if (p.is_err()) {
        ADD_FAILURE() << "describe: unpack failed";
        return;
    }
    std::printf("{\"case\":\"%s\",\"event\":\"%s\",\"clock\":%llu,\"from\":%zu,\"to\":%zu,\"type\":%u,\"sender\":\"%.*s\","
                "\"packet_id\":%llu,\"timestamp\":%llu}\n",
                kase, event, static_cast<unsigned long long>(at), from, to, p.value().data_type().as_u32(),
                static_cast<int>(p.value().sender().size()), p.value().sender().data(),
                static_cast<unsigned long long>(p.value().packet_id()),
                static_cast<unsigned long long>(p.value().timestamp()));
}

struct Fixture {
    std::vector<std::shared_ptr<Router>> routers;
    std::vector<Link> links;
    std::shared_ptr<std::atomic<uint64_t>> clock;
    std::shared_ptr<std::atomic<bool>> rejected;
    std::shared_ptr<std::atomic<uint64_t>> callbacks;
    DataType ty;
    DataEndpoint ep;
    const char* name;
    uint32_t errors = 0;
    std::vector<std::tuple<size_t, size_t, std::vector<uint8_t>>> frames;
    std::vector<std::shared_ptr<std::atomic<uint64_t>>> observer_callbacks;
    std::shared_ptr<std::atomic<bool>> endpoint_reject;

    static Fixture make(const char* name, const std::vector<std::pair<size_t, size_t>>& edges, bool reject_initial,
                        DataType ty, DataEndpoint ep) {
        return new_with_endpoint_failure(name, edges, reject_initial, ty, ep, false);
    }

    static Fixture new_with_endpoint_failure(const char* name, const std::vector<std::pair<size_t, size_t>>& edges,
                                             bool reject_initial, DataType ty, DataEndpoint ep,
                                             bool endpoint_failure) {
        Fixture f;
        f.ty = ty;
        f.ep = ep;
        f.name = name;
        f.clock = std::make_shared<std::atomic<uint64_t>>(0);
        f.endpoint_reject = std::make_shared<std::atomic<bool>>(endpoint_failure);
        size_t max_node = 0;
        for (auto [a, b] : edges) max_node = std::max({max_node, a, b});
        for (size_t i = 0; i < max_node + 1; ++i) {
            std::vector<EndpointHandler> handlers;
            if (endpoint_failure && i == 1) {
                auto reject = f.endpoint_reject;
                handlers.push_back(EndpointHandler::new_packet_handler(ep, [reject](const Packet&) -> Result<void> {
                    if (reject->load(std::memory_order_relaxed)) return Err(TelemetryError::Io("endpoint refused"));
                    return Ok();
                }));
            }
            auto c = f.clock;
            f.routers.push_back(Router::new_with_clock(
                RouterConfig::make(std::move(handlers))
                    .with_sender(i == 0 ? std::string("writer") : "refresh-node-" + std::to_string(i)),
                make_fn_clock([c] { return c->load(std::memory_order_relaxed); })));
        }
        for (size_t i = 0; i < f.routers.size(); ++i) {
            unwrap(f.routers[i]->enable_network_variable(
                ty, i == 0 ? NetworkVariablePermissions::READ_WRITE : NetworkVariablePermissions::READ_ONLY));
        }
        f.rejected = std::make_shared<std::atomic<bool>>(reject_initial);
        f.callbacks = std::make_shared<std::atomic<uint64_t>>(0);
        std::weak_ptr<Router> weak = f.routers.back();
        auto reject = f.rejected;
        auto count = f.callbacks;
        unwrap(f.routers.back()->on_network_variable_update(ty, [weak, reject, count, ty](const Packet&) -> Result<void> {
            count->fetch_add(1, std::memory_order_relaxed);
            if (reject->exchange(false, std::memory_order_seq_cst)) {
                EXPECT_TRUE(weak.lock()->invalidate_network_variable_cache(ty));
                return Err(TelemetryError::Io("expected callback rejection"));
            }
            return Ok();
        }));
        for (size_t i = 0; i < f.routers.size(); ++i) {
            f.observer_callbacks.push_back(std::make_shared<std::atomic<uint64_t>>(0));
        }
        for (size_t i = 0; i + 1 < f.routers.size(); ++i) {
            auto c = f.observer_callbacks[i];
            unwrap(f.routers[i]->on_network_variable_update(ty, [c](const Packet&) -> Result<void> {
                c->fetch_add(1, std::memory_order_relaxed);
                return Ok();
            }));
        }
        const RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(192);
        std::vector<std::tuple<size_t, size_t, RouterSideId, RouterSideId>> adjacent;
        for (auto [left, right] : edges) {
            Wire a = new_wire();
            Wire b = new_wire();
            auto a_busy = std::make_shared<std::atomic<bool>>(false);
            auto b_busy = std::make_shared<std::atomic<bool>>(false);
            auto side_tx = [ty](std::shared_ptr<std::atomic<bool>> busy, Wire out) {
                return [ty, busy, out](std::span<const uint8_t> bytes) -> Result<void> {
                    if (busy->load(std::memory_order_relaxed)) {
                        auto e = wire_format::peek_envelope(bytes);
                        if (e.is_ok() && (e.value().ty == ty || e.value().ty == DataType::RELIABLE_ACK)) {
                            return Err(TelemetryError::Io("side tx busy"));
                        }
                    }
                    out->push(bytes);
                    return Ok();
                };
            };
            RouterSideId ls = f.routers[left]->add_side_packed_with_options("forward", side_tx(a_busy, a), opts);
            RouterSideId rs = f.routers[right]->add_side_packed_with_options("return", side_tx(b_busy, b), opts);
            f.links.push_back(Link{left, right, rs, a, a_busy});
            f.links.push_back(Link{right, left, ls, b, b_busy});
            adjacent.emplace_back(left, right, ls, rs);
        }
        for (auto [left, right, ls, rs] : adjacent) {
            const std::tuple<size_t, size_t, RouterSideId> dirs[2] = {{left, right, rs}, {right, left, ls}};
            for (auto [src, dst, side] : dirs) {
                const NodeAddress address = f.routers[src]->current_address();
                const SharedStr hostname = f.routers[src]->sender();
                discovery::AddressAdvertisement ad;
                ad.hostname = hostname.to_string();
                ad.address = address;
                ad.requested_address = address;
                ad.mode = 2;
                ad.state = 1;
                ad.birth_ms = 1;
                ad.owner_hash = static_cast<uint64_t>(address);
                ad.reachable_endpoints = {};
                ad.reachable_network_variables = {ty};
                ad.reachable_timesync_sources = {};
                ad.link_capabilities = opts.link_capabilities();
                unwrap(f.routers[dst]->rx_from_side(unwrap(discovery::build_discovery_address(hostname.view(), 1, ad)),
                                                    side));
            }
        }
        f.pump(0, 100);
        return f;
    }

    void pump(uint64_t start, uint64_t count) {
        for (uint64_t now = start; now < start + count; ++now) {
            clock->store(now, std::memory_order_relaxed);
            for (size_t i = 0; i < routers.size(); ++i) {
                auto r = routers[i]->process_all_queues_with_timeout(0);
                if (r.is_err()) {
                    ++errors;
                    std::cerr << name << " process_error router" << i << " at" << now << ": " << r.error().to_string()
                              << "\n";
                }
            }
            for (const Link& l : links) {
                for (auto& bytes : l.wire->take()) {
                    describe(ty, name, "wire", now, l.from, l.to, bytes);
                    auto e = wire_format::peek_envelope(bytes);
                    if (e.is_ok() && (e.value().ty == ty || e.value().ty == DataType::MANAGED_VARIABLE_REQUEST ||
                                      e.value().ty == DataType::RELIABLE_ACK)) {
                        frames.emplace_back(l.from, l.to, bytes);
                    }
                    auto r = routers[l.to]->rx_packed_from_side(bytes, l.side);
                    if (r.is_err()) {
                        ++errors;
                        std::cerr << name << " RX_error " << l.from << "->" << l.to << " at" << now << ": "
                                  << r.error().to_string() << "\n";
                    }
                }
            }
        }
    }

    void publish(uint16_t revision, uint8_t value) const {
        const uint64_t now = clock->load(std::memory_order_relaxed);
        Packet packet = make_packet(ty, ep, "writer", now, one_byte(value), revision);
        std::printf("{\"case\":\"%s\",\"event\":\"publish\",\"packet_id\":%llu,\"timestamp\":%llu,\"revision_nonce\":%u,"
                    "\"value\":%u}\n",
                    name, static_cast<unsigned long long>(packet.packet_id()), static_cast<unsigned long long>(now),
                    static_cast<unsigned>(revision), static_cast<unsigned>(value));
        unwrap(routers[0]->set_network_variable(std::move(packet)));
    }

    void audit(uint64_t now, const char* label) const {
        for (size_t i = 0; i < routers.size(); ++i) {
            auto st = routers[i]->state.lock();
            for (const auto& [id, owner] : st->end_to_end_reliable_tx) {
                std::cerr << "OWNERS at=" << now << " label=" << label << " node=" << i << " id=" << id
                          << " pending=" << owner->pending_destinations.size()
                          << " waiting=" << owner->waiting_for_predecessor << " retries=" << unsigned(owner->retries)
                          << " route=" << st->reliable_return_routes.count(id) << "\n";
            }
        }
        std::cerr << "CALLBACKS at=" << now << " observer=[";
        for (const auto& c : observer_callbacks) std::cerr << c->load(std::memory_order_relaxed) << ",";
        std::cerr << "] target=" << callbacks->load(std::memory_order_relaxed) << "\n";
    }

    void snapshots(const char* event) const {
        for (size_t i = 0; i < routers.size(); ++i) {
            auto p = routers[i]->cached_managed_variable(ty);
            if (p) {
                std::printf("{\"case\":\"%s\",\"event\":\"%s\",\"router\":%zu,\"sender\":\"%.*s\",\"timestamp\":%llu,"
                            "\"packet_id\":%llu,\"pending_owner\":%s}\n",
                            name, event, i, static_cast<int>(p->sender().size()), p->sender().data(),
                            static_cast<unsigned long long>(p->timestamp()),
                            static_cast<unsigned long long>(p->packet_id()),
                            routers[i]->has_pending_reliable_tx_type(ty) ? "true" : "false");
            } else {
                std::printf("{\"case\":\"%s\",\"event\":\"%s\",\"router\":%zu,\"value\":null,\"pending_owner\":%s}\n",
                            name, event, i, routers[i]->has_pending_reliable_tx_type(ty) ? "true" : "false");
            }
        }
    }

    // Test conveniences (the inline `links.iter().find(..)` of upstream).
    const Link& link(size_t from, size_t to) const {
        for (const Link& l : links) {
            if (l.from == from && l.to == to) return l;
        }
        throw std::runtime_error("no link " + std::to_string(from) + "->" + std::to_string(to));
    }
    /// `links.remove(links.iter().position(..).unwrap())`.
    Link remove_link(size_t from, size_t to) {
        for (size_t i = 0; i < links.size(); ++i) {
            if (links[i].from == from && links[i].to == to) {
                Link l = links[i];
                links.erase(links.begin() + static_cast<std::ptrdiff_t>(i));
                return l;
            }
        }
        throw std::runtime_error("no link " + std::to_string(from) + "->" + std::to_string(to));
    }
    bool all_settled() const {
        return std::all_of(routers.begin(), routers.end(),
                           [&](const auto& r) { return !r->has_pending_reliable_tx_type(ty); });
    }
    bool owes(size_t node, uint64_t id) const {
        return routers[node]->state.lock()->end_to_end_reliable_tx.count(id) != 0;
    }
};

inline Fixture cycle_fixture(const std::vector<std::pair<size_t, size_t>>& edges) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_CYCLE_ENDPOINT", false));
    DataType ty = register_u8_type("GENERIC_CYCLE_VALUE", ep, ReliableMode::Ordered, 16);
    return Fixture::make("cycle_control", edges, false, ty, ep);
}

inline uint64_t owner_id(const Fixture& f) {
    auto p = f.routers[0]->cached_managed_variable(f.ty);
    if (!p) {
        throw std::runtime_error("owner_id: called `Option::unwrap()` on a `None` value");
    }
    return p->packet_id();
}

inline size_t ack_count(const Fixture& f, size_t node, uint64_t id) {
    auto st = f.routers[node]->state.lock();
    size_t n = 0;
    for (const TxQueued& q : st->transmit_queue.iter()) {
        const auto* to_side = q.item.as_to_side();
        if (to_side == nullptr) continue;
        if (const Packet* p = to_side->data.as_packet()) {
            if (p->data_type() == DataType::RELIABLE_ACK && payload_is_id(p->payload(), id)) ++n;
        } else {
            auto hit = shared_bytes::with_slice(*to_side->data.as_packed(),
                                                [&](std::span<const uint8_t> b) { return is_ack_for(b, id); });
            if (hit.is_ok() && hit.value()) ++n;
        }
    }
    return n;
}

/// Whether router `from` ever put a receipt for `id` on the wire.
inline bool any_ack_from(const Fixture& f, size_t from, uint64_t id) {
    return std::any_of(f.frames.begin(), f.frames.end(), [&](const auto& fr) {
        return std::get<0>(fr) == from && is_ack_for(std::get<2>(fr), id);
    });
}

}  // namespace sedsnet::test::cold_cycle
