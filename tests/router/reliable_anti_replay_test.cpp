// Port of upstream src/tests/anti_replay_tests.rs: duplicate suppression by
// origin (anti-replay windows), end to end through two routers: copies, a
// source restart, sequence wraparound and frames below the window floor.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using sedsnet::test::reliable::manual_clock;

constexpr size_t WINDOW = config::RX_REPLAY_WINDOW;


struct Wire {
    std::mutex mu;
    std::vector<std::vector<uint8_t>> frames;
};

std::pair<DataType, DataEndpoint> schema() {
    static std::pair<DataType, DataEndpoint> ids = [] {
        test::ensure_common_test_schema();
        auto ep = config::register_endpoint("ANTI_REPLAY_EP", false);
        if (ep.is_err()) std::abort();
        const DataEndpoint eps[] = {ep.value()};
        auto ty = config::register_data_type_with_description(
            "ANTI_REPLAY_DATA", "anti-replay test stream",
            MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data), eps, ReliableMode::Unordered, 50);
        if (ty.is_err()) std::abort();
        return std::make_pair(ty.value(), ep.value());
    }();
    return ids;
}

RouterSideOptions side_opts() {
    // No hop sequencing: every copy reaches the receiver's duplicate check.
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.link_local_enabled = false;
    return opts;
}

/// A router named `name` whose frames land in the returned list.
std::pair<std::shared_ptr<Router>, std::shared_ptr<Wire>> source(std::string_view name,
                                                                 const std::shared_ptr<std::atomic<uint64_t>>& now) {
    auto wire = std::make_shared<Wire>();
    auto router = Router::new_with_clock(RouterConfig().with_sender(name), manual_clock(now));
    router->add_side_packed_with_options(
        "out",
        [wire](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lock(wire->mu);
            wire->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        side_opts());
    return {router, wire};
}

struct Sink {
    std::shared_ptr<Router> router;
    RouterSideId side = 0;
    std::shared_ptr<std::mutex> hits_mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<uint32_t>> hits = std::make_shared<std::vector<uint32_t>>();
    /// Frames the sink sent back toward the source.
    std::shared_ptr<Wire> out = std::make_shared<Wire>();

    void rx(const std::vector<uint8_t>& frame) const { ASSERT_TRUE(router->rx_packed_from_side(frame, side).is_ok()); }
    size_t delivered(uint32_t value) const {
        std::lock_guard<std::mutex> lock(*hits_mu);
        return static_cast<size_t>(std::count(hits->begin(), hits->end(), value));
    }
    size_t hit_count() const {
        std::lock_guard<std::mutex> lock(*hits_mu);
        return hits->size();
    }
    diagnostics::AntiReplayStats stats() const { return router->export_runtime_stats().reliable.anti_replay; }
};

Sink sink(const std::shared_ptr<std::atomic<uint64_t>>& now) {
    auto [ty, ep] = schema();
    (void)ty;
    Sink s;
    auto hits = s.hits;
    auto hits_mu = s.hits_mu;
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [hits, hits_mu](const Packet& pkt) -> Result<void> {
        auto p = pkt.payload();
        uint32_t value = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        std::lock_guard<std::mutex> lock(*hits_mu);
        hits->push_back(value);
        return Ok();
    }));
    s.router = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("AR_SINK"), manual_clock(now));
    auto out = s.out;
    s.side = s.router->add_side_packed_with_options(
        "in",
        [out](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lock(out->mu);
            out->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        side_opts());
    return s;
}

wire_format::ReliableOrigin origin_of(const std::vector<uint8_t>& frame) {
    auto info = wire_format::peek_routing_frame_info(frame);
    if (info.is_err()) std::abort();
    auto origin = info.value().origin(frame);
    if (!origin) std::abort();  // expect("reliable application frames carry an origin")
    return *origin;
}

/// Send `value` from `router` and return its frame.
std::vector<uint8_t> send(const Router& router, Wire& wire, std::string_view name, uint32_t value) {
    auto [ty, ep] = schema();
    const DataEndpoint eps[] = {ep};
    uint8_t le[4] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value >> 16),
                     static_cast<uint8_t>(value >> 24)};
    auto pkt = Packet::make(ty, eps, name, uint64_t{value}, sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(le, 4)));
    if (pkt.is_err()) std::abort();
    if (router.tx(std::move(pkt).value()).is_err()) std::abort();
    std::lock_guard<std::mutex> lock(wire.mu);
    if (wire.frames.empty()) std::abort();  // expect("frame sent")
    std::vector<uint8_t> frame = std::move(wire.frames.back());
    wire.frames.pop_back();
    return frame;
}

TEST(ReliableAntiReplay, EveryCopyOfAFrameIsDeliveredOnceHoweverLate) {
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto [src, wire] = source("AR_SRC_COPIES", now);
    Sink s = sink(now);
    std::vector<uint8_t> first = send(*src, *wire, "AR_SRC_COPIES", 1);
    wire_format::ReliableOrigin origin = origin_of(first);
    EXPECT_NE(origin.epoch, 0);
    s.rx(first);
    s.rx(first);
    // Far more later frames than the old 32-entry recently-seen window and the
    // 128-entry recent-ID cache, then late copies of the first.
    std::vector<std::vector<uint8_t>> frames{first};
    for (uint32_t value = 2; value <= static_cast<uint32_t>(WINDOW) - 64; ++value) {
        std::vector<uint8_t> frame = send(*src, *wire, "AR_SRC_COPIES", value);
        s.rx(frame);
        frames.push_back(std::move(frame));
        now->fetch_add(10);
    }
    s.rx(first);
    s.rx(frames[200]);
    EXPECT_EQ(s.delivered(1), 1u);
    EXPECT_EQ(s.delivered(201), 1u);
    // (An immediate re-copy of one of a type's last few frames is caught by
    // the per-type exact cache before the window, and not counted here.)
    diagnostics::AntiReplayStats stats = s.stats();
    EXPECT_EQ(stats.sources, 1u);
    EXPECT_GE(stats.duplicates, 2u);
    EXPECT_EQ(stats.stale, 0u);
    // Reordered copies inside the window: all already delivered.
    size_t n = 0;
    for (auto it = frames.rbegin(); it != frames.rend() && n < 100; ++it, ++n) s.rx(*it);
    EXPECT_EQ(s.hit_count(), WINDOW - 64);
}

TEST(ReliableAntiReplay, FramesBelowTheWindowAreDroppedUnreceipted) {
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto [src, wire] = source("AR_SRC_FLOOR", now);
    Sink s = sink(now);
    // A frame the sink never received, then a full window of later ones.
    std::vector<uint8_t> missed = send(*src, *wire, "AR_SRC_FLOOR", 1);
    for (uint32_t value = 2; value <= static_cast<uint32_t>(WINDOW) + 64; ++value) {
        s.rx(send(*src, *wire, "AR_SRC_FLOOR", value));
    }
    // Arriving after the window passed it: never delivered (the sender would
    // have resolved it long before; see the retry lifetime sizing).
    s.rx(missed);
    EXPECT_EQ(s.delivered(1), 0u);
    EXPECT_EQ(s.stats().stale, 1u);
    // Nothing was sent for it (no receipt, no forwarding).
    {
        std::lock_guard<std::mutex> lock(s.out->mu);
        s.out->frames.clear();
    }
    s.rx(missed);
    {
        std::lock_guard<std::mutex> lock(s.out->mu);
        EXPECT_TRUE(s.out->frames.empty()) << "a stale frame must not be receipted";
    }
    EXPECT_EQ(s.delivered(1), 0u);
}

TEST(ReliableAntiReplay, ARestartedSourceIsDeliveredAndItsOldCopiesAreNot) {
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    Sink s = sink(now);
    std::vector<std::vector<uint8_t>> old;
    {
        auto [before, wire] = source("AR_SRC_REBOOT", now);
        for (uint32_t value = 1; value <= 300; ++value) {
            std::vector<uint8_t> frame = send(*before, *wire, "AR_SRC_REBOOT", value);
            s.rx(frame);
            old.push_back(std::move(frame));
        }
    }
    // Restart: same name, a new boot epoch, sequences from 1 again. Values
    // differ so deliveries can be told apart.
    auto [after, wire] = source("AR_SRC_REBOOT", now);
    std::vector<uint8_t> first = send(*after, *wire, "AR_SRC_REBOOT", 1001);
    wire_format::ReliableOrigin old_origin = origin_of(old[0]);
    wire_format::ReliableOrigin new_origin = origin_of(first);
    EXPECT_EQ(old_origin.seq, 1);
    EXPECT_EQ(new_origin.seq, 1);
    EXPECT_NE(old_origin.epoch, new_origin.epoch);
    s.rx(first);
    for (uint32_t value = 1002; value <= 1050; ++value) s.rx(send(*after, *wire, "AR_SRC_REBOOT", value));
    for (uint32_t v = 1001; v <= 1050; ++v) EXPECT_EQ(s.delivered(v), 1u) << v;
    // Late copies from before the restart: stale, not a new boot.
    size_t n = 0;
    for (auto it = old.rbegin(); it != old.rend() && n < 20; ++it, ++n) s.rx(*it);
    for (uint32_t v = 281; v <= 300; ++v) EXPECT_EQ(s.delivered(v), 1u) << v;
    diagnostics::AntiReplayStats stats = s.stats();
    EXPECT_EQ(stats.restarts, 1u);
    EXPECT_EQ(stats.stale, 20u);
    // The new boot keeps flowing.
    s.rx(send(*after, *wire, "AR_SRC_REBOOT", 2000));
    EXPECT_EQ(s.delivered(2000), 1u);
}

TEST(ReliableAntiReplay, OriginSequenceWrapsWithoutLossOrDuplicates) {
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto [src, wire] = source("AR_SRC_WRAP", now);
    Sink s = sink(now);
    // Start just before the 16-bit sequence wraps (65535 -> 1)
    // (`debug_set_origin_counter`: the next sequence is `counter % 65535 + 1`).
    src->origin_seq.store(65535 - 40, std::memory_order_relaxed);
    std::vector<std::vector<uint8_t>> frames;
    for (uint32_t value = 1; value <= 100; ++value) {
        std::vector<uint8_t> frame = send(*src, *wire, "AR_SRC_WRAP", value);
        s.rx(frame);
        frames.push_back(std::move(frame));
    }
    std::vector<uint16_t> seqs;
    for (const auto& f : frames) seqs.push_back(origin_of(f).seq);
    auto has = [&](uint16_t x) { return std::find(seqs.begin(), seqs.end(), x) != seqs.end(); };
    EXPECT_TRUE(has(65535) && has(1) && !has(0));
    for (const auto& frame : frames) s.rx(frame);
    for (uint32_t v = 1; v <= 100; ++v) EXPECT_EQ(s.delivered(v), 1u) << v;
    EXPECT_GE(s.stats().duplicates, 96u);
    EXPECT_EQ(s.stats().stale, 0u);
}

TEST(ReliableAntiReplay, AFrameWhoseHandlingFailedIsAcceptedAgain) {
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto [src, wire] = source("AR_SRC_RETRY", now);
    auto [ty, ep] = schema();
    (void)ty;
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    auto fail = std::make_shared<std::atomic<bool>>(true);
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [attempts, fail](const Packet&) -> Result<void> {
        attempts->fetch_add(1);
        if (fail->load()) return Err(TelemetryError::HandlerError("not now"));
        return Ok();
    }));
    auto router =
        Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("AR_SINK_RETRY"), manual_clock(now));
    RouterSideId side = router->add_side_packed_with_options(
        "in", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, side_opts());
    std::vector<uint8_t> frame = send(*src, *wire, "AR_SRC_RETRY", 7);
    (void)router->rx_packed_from_side(frame, side);
    size_t failed = attempts->load();
    EXPECT_GE(failed, 1u);
    // The re-send is not a duplicate: it is handled again, once.
    fail->store(false);
    (void)router->rx_packed_from_side(frame, side);
    EXPECT_EQ(attempts->load(), failed + 1);
    (void)router->rx_packed_from_side(frame, side);
    EXPECT_EQ(attempts->load(), failed + 1);
}

}  // namespace
