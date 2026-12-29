// Shared fixture of upstream src/tests/retry_backpressure_native.rs (the
// module root of retry_backpressure_native/completion_tracker.rs and
// retry_backpressure_native/owner_retries.rs).
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "discovery.hpp"
#include "reliable_support.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::test::retry_native {

using namespace sedsnet::router;
using discovery::build_discovery_topology;
using discovery::TopologyBoardNode;

using Bytes = std::vector<uint8_t>;
using Frames = std::shared_ptr<std::pair<std::mutex, std::vector<Bytes>>>;

inline Frames new_frames() { return std::make_shared<Frames::element_type>(); }

inline Bytes to_bytes(std::span<const uint8_t> raw) { return Bytes(raw.begin(), raw.end()); }

inline void push_frame(const Frames& frames, std::span<const uint8_t> raw) {
    std::lock_guard<std::mutex> g(frames->first);
    frames->second.push_back(to_bytes(raw));
}

inline std::vector<Bytes> snapshot(const Frames& frames) {
    std::lock_guard<std::mutex> g(frames->first);
    return frames->second;
}

inline size_t frame_count(const Frames& frames) {
    std::lock_guard<std::mutex> g(frames->first);
    return frames->second.size();
}

/// `.lock().unwrap().drain(..)`.
inline std::vector<Bytes> drain(const Frames& frames) {
    std::lock_guard<std::mutex> g(frames->first);
    std::vector<Bytes> out;
    out.swap(frames->second);
    return out;
}

struct Fixture {
    std::shared_ptr<Router> router;
    RouterSideId side = 0;
    DataType ty;
    DataEndpoint ep;
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::shared_ptr<std::atomic<size_t>> mode;
    std::shared_ptr<std::atomic<size_t>> calls;
    Frames frames;
};

/// A bounded shared catalog avoids growing global schema accounting per test
/// case.
inline std::pair<DataEndpoint, DataType> schema(bool large) {
    auto make = [](bool large) {
        auto ep = config::register_endpoint("RETRY_NATIVE", false);
        if (ep.is_err()) std::abort();
        const DataEndpoint eps[] = {ep.value()};
        auto ty = config::register_data_type(
            large ? "RETRY_NATIVE_LARGE" : "RETRY_NATIVE_BYTE",
            MessageElement::Static(large ? 512 : 1, MessageDataType::UInt8, MessageClass::Data), eps,
            ReliableMode::Ordered, 255);
        if (ty.is_err()) std::abort();
        return std::make_pair(ep.value(), ty.value());
    };
    if (large) {
        static const auto LARGE = make(true);
        return LARGE;
    }
    static const auto SMALL = make(false);
    return SMALL;
}

/// The single-board topology `sender` announces: it reaches `ep` and is
/// connected to "GS".
inline Packet topology_of(const char* sender, DataEndpoint ep) {
    const TopologyBoardNode boards[] = {TopologyBoardNode{sender, {ep}, {}, {"GS"}}};
    auto topology = build_discovery_topology(sender, 0, boards);
    if (topology.is_err()) std::abort();
    return std::move(topology).value();
}

inline Fixture setup_element(const char* /*name*/, MessageElement element) {
    const bool large = element.is_static() && element.into() == 512;
    const auto [ep, ty] = schema(large);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"),
                                         sedsnet::test::reliable::manual_clock(now));
    auto mode = std::make_shared<std::atomic<size_t>>(1);
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    Frames frames = new_frames();
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.header_template_enabled = false;
    const DataType frame_ty = ty;
    const RouterSideId side = router->add_side_packed_with_options(
        "radio",
        [frame_ty, mode, calls, frames](std::span<const uint8_t> raw) -> Result<void> {
            auto f = wire_format::peek_frame_info(raw);
            if (f.is_ok() && f.value().envelope.ty == frame_ty && !f.value().ack_only()) {
                calls->fetch_add(1);
                if (mode->load() == 0) return TelemetryError::Io("side tx busy");
                if (mode->load() == 1) push_frame(frames, raw);
            }
            return Ok();
        },
        opts);
    if (router->rx_from_side(topology_of("FC", ep), side).is_err()) std::abort();
    router->clear_tx_queue();
    return Fixture{router, side, ty, ep, now, mode, calls, frames};
}

inline Fixture setup(const char* name) {
    return setup_element(name, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data));
}

inline SharedSlice<uint8_t> one_byte(uint8_t value) { return SharedSlice<uint8_t>::copy_from({value}); }

inline void publish(const Fixture& f) {
    const DataEndpoint eps[] = {f.ep};
    auto packet = Packet::make(f.ty, eps, "GS", 1, one_byte(1));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(f.router->tx(std::move(packet).value()).is_ok());
    ASSERT_EQ(f.router->state.lock()->end_to_end_reliable_tx.size(), 1u);
}

inline size_t owned_count(const Fixture& f) {
    auto st = f.router->state.lock();
    size_t n = 0;
    for (const TxQueued& q : st->transmit_queue.iter()) {
        if (const auto* to_side = q.item.as_to_side()) {
            auto ty = Router::item_data_type(to_side->data);
            if (ty.is_ok() && ty.value() == f.ty) ++n;
        }
    }
    return n;
}

/// Children of an end-to-end parent in the transmit queue.
inline size_t child_count(const Router& router) {
    auto st = router.state.lock();
    size_t n = 0;
    for (const TxQueued& q : st->transmit_queue.iter()) {
        if ((q.disposable & TX_E2E_CHILD) != 0) ++n;
    }
    return n;
}

/// Upstream's `#[cfg(test)] Router::process_end_to_end_reliable_timeouts`
/// (router/reliable_timeouts.rs): leased transports report physical drain.
inline Result<void> process_end_to_end_reliable_timeouts(const Router& router) {
    const uint64_t now = router.clock->now_ms();
    return router.process_end_to_end_reliable_timeouts_at(now, router.retry_write_progress());
}

/// The one key of `end_to_end_reliable_tx`.
inline uint64_t first_e2e_id(const Router& router) {
    auto st = router.state.lock();
    if (st->end_to_end_reliable_tx.empty()) std::abort();
    return st->end_to_end_reliable_tx.begin()->first;
}

}  // namespace sedsnet::test::retry_native

#endif  // SEDSNET_FEATURE_STD
