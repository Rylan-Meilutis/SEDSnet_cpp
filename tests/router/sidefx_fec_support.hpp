// Shared helpers of the router-level FEC tests (upstream src/tests/fec_tests.rs).
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "fec.hpp"
#include "router.hpp"
#include "test_support.hpp"

namespace sedsnet::test::sidefx_fec {

using router::Clock;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;

/// `Wire`: every frame a side handed over.
struct WireLog {
    std::mutex mu;
    std::vector<std::vector<uint8_t>> frames;

    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> lock(mu);
        frames.emplace_back(b.begin(), b.end());
    }
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return frames;
    }
    size_t len() {
        std::lock_guard<std::mutex> lock(mu);
        return frames.size();
    }
    bool empty() { return len() == 0; }
};
using Wire = std::shared_ptr<WireLog>;
inline Wire make_wire() { return std::make_shared<WireLog>(); }

using Now = std::shared_ptr<std::atomic<uint64_t>>;
using Hits = std::shared_ptr<std::atomic<size_t>>;

inline std::unique_ptr<Clock> clock(const Now& now) {
    Now n = now;
    return router::make_fn_clock([n]() -> uint64_t { return n->load(); });
}

/// `StepClock` (timeout_tests.rs): returns the current time, then advances by
/// `step` on each read.
class StepClock final : public Clock {
public:
    StepClock(uint64_t start, uint64_t step) : t_(start), step_(step) {}
    static std::unique_ptr<Clock> new_box(uint64_t start, uint64_t step) {
        return std::make_unique<StepClock>(start, step);
    }
    uint64_t now_ms() const override { return t_.fetch_add(step_, std::memory_order_relaxed); }

private:
    mutable std::atomic<uint64_t> t_;
    uint64_t step_;
};

inline EndpointHandler sink(const Hits& hits) {
    Hits h = hits;
    return EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [h](const Packet&) -> Result<void> {
        h->fetch_add(1);
        return Ok();
    });
}

inline std::vector<EndpointHandler> handlers(const Hits& hits) {
    std::vector<EndpointHandler> out;
    out.push_back(sink(hits));
    return out;
}

inline Packet gps(uint32_t i) {
    const float values[] = {static_cast<float>(i), 2.0f, 3.0f};
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), values, eps, static_cast<uint64_t>(i));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

inline void send(const Router& sender, uint32_t i) { ASSERT_TRUE(sender.tx(gps(i)).is_ok()); }

inline size_t repairs(const Wire& wire) {
    size_t n = 0;
    for (const auto& f : wire->snapshot()) n += fec::is_repair(f) ? 1 : 0;
    return n;
}

using DropFn = std::function<bool(size_t, std::span<const uint8_t>)>;

/// Lose the `nth` (0-based) non-repair frame.
inline DropFn lose_source(size_t nth) {
    auto seen = std::make_shared<std::atomic<size_t>>(0);
    return [seen, nth](size_t, std::span<const uint8_t> b) { return !fec::is_repair(b) && seen->fetch_add(1) == nth; };
}

inline DropFn never_drop() {
    return [](size_t, std::span<const uint8_t>) { return false; };
}

struct Pair {
    std::shared_ptr<Router> sender;
    std::shared_ptr<Router> receiver;
    Hits hits;
    Wire wire;
    Now now;
    RouterSideId side = 0;
    RouterSideId rx_side = 0;
};

/// Sender side `opts` -> receiver; `drop(n, bytes)` loses the n-th frame.
inline Pair pair(RouterSideOptions opts, DropFn drop) {
    ensure_common_test_schema();
    Hits hits = std::make_shared<std::atomic<size_t>>(0);
    Now now = std::make_shared<std::atomic<uint64_t>>(0);
    auto sender = Router::new_with_clock(RouterConfig::make({}), clock(now));
    auto receiver = Router::new_with_clock(RouterConfig::make(handlers(hits)), clock(now));
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "IN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, RouterSideOptions{});
    Wire wire = make_wire();
    auto count = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId side = sender->add_side_packed_with_options(
        "OUT",
        [wire, count, drop, rx = receiver, rx_side](std::span<const uint8_t> bytes) -> Result<void> {
            wire->push(bytes);
            const size_t n = count->fetch_add(1);
            if (!drop(n, bytes)) {
                (void)rx->rx_packed_from_side(bytes, rx_side);
            }
            return Ok();
        },
        opts);
    return Pair{sender, receiver, hits, wire, now, side, rx_side};
}

}  // namespace sedsnet::test::sidefx_fec
