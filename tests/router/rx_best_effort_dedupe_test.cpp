// Port of upstream src/tests/best_effort_dedupe_tests.rs.
//
// Exactly-once delivery of best-effort application frames by origin: every
// copy (a second path, a relay, a station or RRLS re-transmission of the same
// bytes, a bundle, a side-transport template) is dropped by the receiver's
// per-source anti-replay window, at high rate and across restarts, sequence
// wraparound and forgotten sources.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "diagnostics.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "routing_support.hpp"
#include "wire_bundle.hpp"
#include "wire_format.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;
using Bytes = std::vector<uint8_t>;

std::pair<DataType, DataEndpoint> schema() {
    static const std::pair<DataType, DataEndpoint> IDS = [] {
        ensure_common_test_schema();
        auto ep = config::register_endpoint("BE_DEDUP_EP", false);
        if (ep.is_err()) std::abort();
        const DataEndpoint e = ep.value();
        auto ty = config::register_data_type_with_description(
            "BE_DEDUP_DATA", "best-effort duplicate suppression test stream",
            MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data), std::span<const DataEndpoint>(&e, 1),
            ReliableMode::None, 50);
        if (ty.is_err()) std::abort();
        return std::make_pair(ty.value(), e);
    }();
    return IDS;
}

RouterSideOptions side_opts() {
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.link_local_enabled = false;
    return opts;
}

/// `|_| Ok(())`.
ArcFn<Result<void>(std::span<const uint8_t>)> drop_frames_handler() {
    return ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); });
}

/// `Arc<Mutex<Vec<Vec<u8>>>>`.
using Wire = FrameLog;

std::shared_ptr<Router> clocked(RouterConfig cfg, const ManualClock& now) {
    return Router::new_with_clock(std::move(cfg), now.boxed());
}

std::pair<RouterSideId, Wire> capture(const Router& router, std::string_view name) {
    Wire wire;
    const RouterSideId side = router.add_side_packed_with_options(name, wire.handler(), side_opts());
    return {side, wire};
}

/// A source router named `name`; its frames land in the returned list.
std::pair<std::shared_ptr<Router>, Wire> source(std::string_view name, const ManualClock& now) {
    auto router = clocked(RouterConfig{}.with_sender(name), now);
    auto [side, wire] = capture(*router, "out");
    (void)side;
    return {router, wire};
}

struct Sink {
    std::shared_ptr<Router> router;
    RouterSideId sides[2];
    std::shared_ptr<std::pair<std::mutex, std::vector<uint32_t>>> hits;

    void rx(size_t path, std::span<const uint8_t> frame) const {
        auto result = router->rx_packed_from_side(frame, sides[path]);
        if (result.is_err()) std::abort();
    }
    size_t delivered(uint32_t value) const {
        std::lock_guard<std::mutex> lock(hits->first);
        return static_cast<size_t>(std::count(hits->second.begin(), hits->second.end(), value));
    }
    size_t total() const {
        std::lock_guard<std::mutex> lock(hits->first);
        return hits->second.size();
    }
    diagnostics::AntiReplayStats stats() const { return router->export_runtime_stats().reliable.anti_replay; }
};

std::string describe(const diagnostics::AntiReplayStats& s) {
    return "AntiReplayStats { origin_epoch: " + std::to_string(s.origin_epoch) +
           ", sources: " + std::to_string(s.sources) + ", duplicates: " + std::to_string(s.duplicates) +
           ", stale: " + std::to_string(s.stale) + ", deferred: " + std::to_string(s.deferred) +
           ", restarts: " + std::to_string(s.restarts) + ", epoch_reuses: " + std::to_string(s.epoch_reuses) +
           ", echoes: " + std::to_string(s.echoes) + ", forgotten: " + std::to_string(s.forgotten) + " }";
}

Sink new_sink(std::string_view name, const ManualClock& now) {
    const DataEndpoint ep = schema().second;
    auto hits = std::make_shared<std::pair<std::mutex, std::vector<uint32_t>>>();
    auto router = clocked(RouterConfig::make({EndpointHandler::new_packet_handler(
                                                  ep,
                                                  [hits](const Packet& pkt) -> Result<void> {
                                                      std::lock_guard<std::mutex> lock(hits->first);
                                                      hits->second.push_back(read_le<uint32_t>(pkt.payload().data()));
                                                      return Ok();
                                                  })})
                              .with_sender(name),
                          now);
    const RouterSideId a = router->add_side_packed_with_options("path_a", drop_frames_handler(), side_opts());
    const RouterSideId b = router->add_side_packed_with_options("path_b", drop_frames_handler(), side_opts());
    return Sink{router, {a, b}, hits};
}

std::optional<wire_format::ReliableOrigin> origin_of(std::span<const uint8_t> frame) {
    auto info = wire_format::peek_routing_frame_info(frame);
    if (info.is_err()) std::abort();
    return info.value().origin(frame);
}

/// Log `value` (best-effort) from `router` and return its frame.
Bytes send(const Router& router, const Wire& wire, uint32_t value) {
    const DataType ty = schema().first;
    const uint32_t data[] = {value};
    if (router.log_ts<uint32_t>(ty, uint64_t{value} + 10'000, data).is_err()) std::abort();
    std::lock_guard<std::mutex> lock(*wire.mu);
    // `.expect("frame sent")`
    if (wire.frames->empty()) std::abort();
    Bytes frame = std::move(wire.frames->back());
    wire.frames->pop_back();
    return frame;
}

TEST(RxBestEffortDedupe, BestEffortFramesCarryAnOrigin) {
    ManualClock now;
    now.set(1'000);
    auto [src, wire] = source("BE_SRC_ORIGIN", now);
    const Bytes a = send(*src, wire, 1);
    const Bytes b = send(*src, wire, 2);
    const auto oa = origin_of(a);
    const auto ob = origin_of(b);
    ASSERT_TRUE(oa.has_value());
    ASSERT_TRUE(ob.has_value());
    EXPECT_EQ(oa->epoch, ob->epoch);
    EXPECT_EQ(ob->seq, oa->seq + 1);
    // Decoded packets keep it.
    auto pkt = wire_format::unpack_packet(a);
    ASSERT_TRUE(pkt.is_ok());
    EXPECT_EQ(pkt.value().origin(), oa);
    // Re-packing a decoded packet keeps the frame byte for byte.
    EXPECT_EQ(to_vec(wire_format::pack_packet(pkt.value())), a);
    // A packet no router stamped carries the 2-byte unstamped field.
    const auto [ty, ep] = schema();
    uint8_t five[4];
    write_le<uint32_t>(5, five);
    auto bare = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "BE_SRC_ORIGIN", 5,
                             SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(five)));
    ASSERT_TRUE(bare.is_ok());
    const auto frame = wire_format::pack_packet(bare.value());
    EXPECT_EQ(origin_of(frame), std::nullopt);
    Packet stamped = bare.value();
    stamped.set_reliable_origin(oa);
    EXPECT_EQ(wire_format::pack_packet(stamped).size(), frame.size() + 2);
    EXPECT_EQ(wire_format::packet_wire_size(stamped), wire_format::pack_packet(stamped).size());
}

TEST(RxBestEffortDedupe, TwoPathsAtHighRateDeliverEveryFrameExactlyOnce) {
    ManualClock now;
    now.set(1'000);
    {
        auto [src, wire] = source("BE_SRC_TWO_PATH", now);
        const Sink sink = new_sink("BE_SINK_TWO_PATH", now);
        // 4000 frames (about 40 s at 100 frames/s, far past the 128-entry
        // recent-ID cache). Path B lags path A by up to 300 frames and
        // reorders within bursts of 8.
        constexpr uint32_t N = 4'000;
        constexpr size_t LAG = 300;
        std::vector<Bytes> frames;
        for (uint32_t v = 1; v <= N; ++v) frames.push_back(send(*src, wire, v));
        std::vector<const Bytes*> b_queue;
        for (size_t i = 0; i < frames.size(); ++i) {
            sink.rx(0, frames[i]);
            b_queue.push_back(&frames[i]);
            if (i >= LAG && i % 8 == 7) {
                std::vector<const Bytes*> burst(b_queue.begin(), b_queue.begin() + 8);
                b_queue.erase(b_queue.begin(), b_queue.begin() + 8);
                for (auto it = burst.rbegin(); it != burst.rend(); ++it) sink.rx(1, **it);
            }
            now.advance(10);
        }
        for (const Bytes* f : b_queue) sink.rx(1, *f);
        EXPECT_EQ(sink.total(), size_t{N});
        bool all_once = true;
        for (uint32_t v = 1; v <= N; ++v) all_once = all_once && sink.delivered(v) == 1;
        EXPECT_TRUE(all_once);
        const auto stats = sink.stats();
        EXPECT_EQ(stats.duplicates, uint64_t{N}) << describe(stats);
        EXPECT_EQ(stats.stale, 0u);
    }
    // Path B first, then A: the same.
    auto [src, wire] = source("BE_SRC_TWO_PATH_B", now);
    const Sink sink = new_sink("BE_SINK_TWO_PATH_B", now);
    for (uint32_t v = 1; v <= 500; ++v) {
        const Bytes f = send(*src, wire, v);
        sink.rx(1, f);
        sink.rx(0, f);
        sink.rx(1, f);
    }
    EXPECT_EQ(sink.total(), 500u);
}

TEST(RxBestEffortDedupe, ARelaySuppressesDuplicatesBeforeForwarding) {
    // Source -> two parallel links -> relay -> sink. The relay hears every
    // frame twice and forwards it once; the sink sees no copy at all.
    ManualClock now;
    now.set(1'000);
    auto [src, wire] = source("BE_SRC_RELAY", now);
    auto relay = clocked(RouterConfig::relay().with_sender("BE_RELAY"), now);
    const RouterSideId in_a = relay->add_side_packed_with_options("in_a", drop_frames_handler(), side_opts());
    const RouterSideId in_b = relay->add_side_packed_with_options("in_b", drop_frames_handler(), side_opts());
    auto [to_sink, forwarded] = capture(*relay, "to_sink");
    // The sink side announces the stream's endpoint.
    const DataEndpoint ep = schema().second;
    auto announce = discovery::build_discovery_announce("BE_SINK_RELAY", 0, std::span<const DataEndpoint>(&ep, 1));
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(relay->rx_from_side(announce.value(), to_sink).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    forwarded.clear();
    const Sink sink = new_sink("BE_SINK_RELAY", now);
    constexpr uint32_t N = 1'000;
    std::vector<Bytes> frames;
    for (uint32_t v = 1; v <= N; ++v) frames.push_back(send(*src, wire, v));
    for (size_t i = 0; i < frames.size(); ++i) {
        ASSERT_TRUE(relay->rx_packed_from_side(frames[i], in_a).is_ok());
        if (i >= 50) ASSERT_TRUE(relay->rx_packed_from_side(frames[i - 50], in_b).is_ok());
    }
    for (size_t i = frames.size() - 50; i < frames.size(); ++i) {
        ASSERT_TRUE(relay->rx_packed_from_side(frames[i], in_b).is_ok());
    }
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    const std::vector<Bytes> out = forwarded.take();
    std::vector<const Bytes*> data;
    for (const Bytes& f : out) {
        auto info = wire_format::peek_routing_frame_info(f);
        if (info.is_ok() && info.value().envelope.ty == schema().first) data.push_back(&f);
    }
    ASSERT_EQ(data.size(), size_t{N}) << "the relay forwarded a copy";
    // Origins forwarded unchanged.
    for (size_t i = 0; i < frames.size(); ++i) {
        EXPECT_EQ(origin_of(frames[i]), origin_of(*data[i]));
    }
    for (const Bytes* f : data) sink.rx(0, *f);
    // A late re-transmission of the same bytes (an RRLS repeat) reaching
    // the sink directly on another path.
    for (size_t i = 0; i < frames.size(); i += 7) sink.rx(1, frames[i]);
    EXPECT_EQ(sink.total(), size_t{N});
    EXPECT_GE(relay->export_runtime_stats().reliable.anti_replay.duplicates, uint64_t{N});
}

TEST(RxBestEffortDedupe, RepeatedCopiesOfOneFrameAreDroppedHoweverLate) {
    // A station re-sends the same bytes (for example an urgent command's
    // gap copies and an RRLS repeat) while the source keeps streaming.
    ManualClock now;
    now.set(1'000);
    auto [src, wire] = source("BE_SRC_REPEAT", now);
    const Sink sink = new_sink("BE_SINK_REPEAT", now);
    const Bytes command = send(*src, wire, 1);
    sink.rx(0, command);
    for (uint32_t v = 2; v <= 900; ++v) {
        sink.rx(0, send(*src, wire, v));
        if (v % 30 == 0) sink.rx(1, command);
        now.advance(5);
    }
    EXPECT_EQ(sink.delivered(1), 1u);
    EXPECT_EQ(sink.total(), 900u);
}

TEST(RxBestEffortDedupe, RestartsNewEpochAndReusedEpoch) {
    ManualClock now;
    now.set(1'000);
    const Sink sink = new_sink("BE_SINK_REBOOT", now);
    std::vector<Bytes> old;
    {
        auto [before, wire] = source("BE_SRC_REBOOT", now);
        for (uint32_t v = 1; v <= 200; ++v) {
            Bytes f = send(*before, wire, v);
            sink.rx(0, f);
            old.push_back(std::move(f));
        }
    }  // drop(before)
    // New boot epoch: delivered at once; old copies stale.
    std::vector<Bytes> run;
    uint16_t epoch = 0;
    {
        auto [after, wire] = source("BE_SRC_REBOOT", now);
        for (uint32_t v = 1'001; v <= 1'100; ++v) {
            Bytes f = send(*after, wire, v);
            sink.rx(0, f);
            run.push_back(std::move(f));
        }
        for (size_t i = 0; i < 10; ++i) sink.rx(1, old[old.size() - 1 - i]);
        bool ok = true;
        for (uint32_t v = 1'001; v <= 1'100; ++v) ok = ok && sink.delivered(v) == 1;
        EXPECT_TRUE(ok);
        ok = true;
        for (uint32_t v = 191; v <= 200; ++v) ok = ok && sink.delivered(v) == 1;
        EXPECT_TRUE(ok);
        epoch = origin_of(run[0])->epoch;
    }  // drop(after)
    // A board without boot entropy restarting with the epoch it had: its
    // new frames reuse sequences 1.. the window holds, but are stamped later
    // than anything accepted, so they are recognised as a restart.
    auto [again, wire] = source("BE_SRC_REBOOT", now);
    auto reuse = [epoch](const Bytes& f) -> Bytes {
        const auto o = origin_of(f);
        if (!o) std::abort();
        auto re = wire_format::with_reliable_origin(f, wire_format::ReliableOrigin{epoch, o->seq});
        if (re.is_err() || !re.value().has_value()) std::abort();
        return to_vec(*re.value());
    };
    const Bytes first = reuse(send(*again, wire, 2'001));
    EXPECT_EQ(origin_of(first)->seq, 1u);
    sink.rx(0, first);
    for (uint32_t v = 2'002; v <= 2'050; ++v) sink.rx(0, reuse(send(*again, wire, v)));
    {
        bool ok = true;
        for (uint32_t v = 2'001; v <= 2'050; ++v) ok = ok && sink.delivered(v) == 1;
        EXPECT_TRUE(ok) << describe(sink.stats());
    }
    EXPECT_EQ(sink.stats().epoch_reuses, 1u);
    // Late copies of the previous run (sequences now ahead of the window)
    // are recognised by their older stamps.
    for (size_t i = 60; i < run.size(); ++i) sink.rx(1, run[i]);
    {
        bool ok = true;
        for (uint32_t v = 1'061; v <= 1'100; ++v) ok = ok && sink.delivered(v) == 1;
        EXPECT_TRUE(ok);
    }
    // Copies of the reused-epoch frames remain duplicates.
    sink.rx(1, first);
    EXPECT_EQ(sink.delivered(2'001), 1u);
}

/// Upstream `#[cfg(test)] Router::debug_set_origin_counter`: set the origin
/// counter (the next sequence is `counter % 65535 + 1`).
void debug_set_origin_counter(const Router& router, uint32_t counter) {
    router.origin_seq.store(counter, std::memory_order_relaxed);
}

TEST(RxBestEffortDedupe, WraparoundAndEchoes) {
    ManualClock now;
    now.set(1'000);
    auto [src, wire] = source("BE_SRC_WRAP", now);
    const Sink sink = new_sink("BE_SINK_WRAP", now);
    debug_set_origin_counter(*src, 65'535 - 100);
    std::vector<Bytes> frames;
    for (uint32_t v = 1; v <= 300; ++v) {
        Bytes f = send(*src, wire, v);
        sink.rx(0, f);
        frames.push_back(std::move(f));
    }
    std::vector<uint16_t> seqs;
    for (const Bytes& f : frames) seqs.push_back(origin_of(f)->seq);
    auto has = [&](uint16_t s) { return std::find(seqs.begin(), seqs.end(), s) != seqs.end(); };
    EXPECT_TRUE(has(65'535) && has(1) && !has(0));
    for (const Bytes& f : frames) sink.rx(1, f);
    bool ok = true;
    for (uint32_t v = 1; v <= 300; ++v) ok = ok && sink.delivered(v) == 1;
    EXPECT_TRUE(ok);
    // The source's own frames reflected back to it are echoes.
    const RouterSideId in_side = src->add_side_packed_with_options("loop", drop_frames_handler(), side_opts());
    for (size_t i = 0; i < 20; ++i) ASSERT_TRUE(src->rx_packed_from_side(frames[i], in_side).is_ok());
    ASSERT_TRUE(src->process_all_queues().is_ok());
    EXPECT_EQ(src->export_runtime_stats().reliable.anti_replay.echoes, 20u);
}

TEST(RxBestEffortDedupe, SourcesBeyondTheWindowTableFallBackToPacketIds) {
    ManualClock now;
    now.set(1'000);
    const Sink sink = new_sink("BE_SINK_MANY", now);
    const size_t n = config::RX_REPLAY_PEERS + 2;
    std::vector<std::pair<std::shared_ptr<Router>, Wire>> sources;
    for (size_t i = 0; i < n; ++i) sources.push_back(source("BE_SRC_MANY_" + std::to_string(i), now));
    for (uint32_t round = 0; round < 20; ++round) {
        for (size_t i = 0; i < sources.size(); ++i) {
            const uint32_t v = static_cast<uint32_t>(i) * 1'000 + round;
            const Bytes f = send(*sources[i].first, sources[i].second, v);
            sink.rx(0, f);
            sink.rx(1, f);
        }
    }
    EXPECT_EQ(sink.total(), n * 20);
    const auto stats = sink.stats();
    EXPECT_EQ(stats.sources, config::RX_REPLAY_PEERS);
    EXPECT_GT(stats.deferred, 0u);
    // After the idle time a window is handed over.
    now.advance(config::RX_REPLAY_IDLE_MS + 1);
    const auto& [src, wire] = sources[n - 1];
    const Bytes f = send(*src, wire, 99'999);
    sink.rx(0, f);
    sink.rx(1, f);
    EXPECT_EQ(sink.delivered(99'999), 1u);
    EXPECT_GE(sink.stats().forgotten, 1u);
}

#if SEDSNET_FEATURE_COMPACT_BUNDLE
TEST(RxBestEffortDedupe, BundlesCarryOriginsAsDeltasAndRebuildFramesExactly) {
    ManualClock now;
    now.set(1'000);
    auto [src, wire] = source("BE_SRC_BUNDLE", now);
    std::vector<Bytes> frames;
    for (uint32_t v = 1; v <= 12; ++v) frames.push_back(send(*src, wire, v));
    auto writer = wire_bundle::BundleWriter::make(4096, false);
    for (const Bytes& f : frames) {
        auto pushed = writer.try_push(f);
        ASSERT_TRUE(pushed.is_ok());
        ASSERT_TRUE(pushed.value());
    }
    auto finished = std::move(writer).finish();
    ASSERT_TRUE(finished.has_value());
    const Bytes bundle = std::move(*finished);
    // Records after the first carry one origin byte, not four.
    size_t standalone = 0;
    for (const Bytes& f : frames) standalone += f.size();
    EXPECT_LT(bundle.size() + 3 * 11, standalone) << bundle.size() << " vs " << standalone;
    auto rebuilt = wire_bundle::unpack_bundle_frames(bundle);
    ASSERT_TRUE(rebuilt.is_ok());
    EXPECT_EQ(rebuilt.value(), frames);
    // Bundled copies of frames already delivered are duplicates.
    const Sink sink = new_sink("BE_SINK_BUNDLE", now);
    for (const Bytes& f : frames) sink.rx(0, f);
    for (const Bytes& f : rebuilt.value()) sink.rx(1, f);
    EXPECT_EQ(sink.total(), 12u);
}
#endif

}  // namespace
}  // namespace sedsnet::routing_test
