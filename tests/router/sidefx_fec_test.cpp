// Port of upstream src/tests/fec_tests.rs (first half): router-level packet
// FEC. Repairs follow each block, a receiver rebuilds a lost frame without a
// retransmission, relays repair hop by hop, and a side without FEC is
// unchanged. The AUTO-link tests are in sidefx_fec_auto_test.cpp.
#include "sidefx_fec_support.hpp"

#if SEDSNET_FEATURE_FEC

#include <algorithm>
#include <string>

#include "discovery.hpp"
#if SEDSNET_FEATURE_COMPACT_BUNDLE
#include "wire_bundle.hpp"
#endif

namespace sedsnet::test::sidefx_fec {
namespace {

using fec::FecParams;
using fec::FecStats;

bool is_bad_arg(const Result<void>& r) { return r.is_err() && r.error() == TelemetryError::BadArg(); }

TEST(SidefxFec, LostFrameIsRebuiltFromTheBlocksRepair) {
    // The first block arms the receiver (it keeps frames once it has seen a
    // repair); then drop the second frame of the next block.
    Pair p = pair(RouterSideOptions{}.with_fec(FecParams::make(4, 1, 50)), lose_source(5));
    for (uint32_t i = 0; i < 8; ++i) send(*p.sender, i);
    EXPECT_EQ(repairs(p.wire), 2u) << "one repair per block";
    EXPECT_EQ(p.hits->load(), 8u) << "every packet delivered";
    const FecStats rx = p.receiver->fec_side_stats(p.rx_side).value();
    EXPECT_EQ(rx.recovered_frames, 1u);
    EXPECT_EQ(rx.repair_frames_received, 2u);
    const FecStats tx = p.sender->fec_side_stats(p.side).value();
    EXPECT_EQ(tx.protected_frames, 8u);
    EXPECT_EQ(tx.repair_frames_sent, 2u);
}

TEST(SidefxFec, UnarmedReceiverCannotRepairTheFirstBlock) {
    Pair p = pair(RouterSideOptions{}.with_fec(FecParams::make(4, 1, 0)), lose_source(1));
    for (uint32_t i = 0; i < 4; ++i) send(*p.sender, i);
    EXPECT_EQ(p.hits->load(), 3u);
    // The block began before the receiver kept frames: neither a loss sample
    // nor counted unrecoverable.
    const FecStats rx = p.receiver->fec_side_stats(p.rx_side).value();
    EXPECT_EQ(rx.recovered_frames, 0u);
    EXPECT_EQ(rx.unrecoverable_blocks, 0u);
}

TEST(SidefxFec, DiscoveryCapabilityArmsTheReceiverBeforeTheFirstBlock) {
    const RouterSideOptions opts = RouterSideOptions{}.with_fec(FecParams::make(4, 1, 0));
    EXPECT_NE(opts.link_capabilities().flags & discovery::LINK_CAPABILITY_FEC, 0u);
    EXPECT_EQ(RouterSideOptions{}.link_capabilities().flags & discovery::LINK_CAPABILITY_FEC, 0u);
    // Discovery frames are protected too: lose the first data frame after the
    // announcement went through.
    auto announced = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    Pair p = pair(opts, [gate = announced](size_t n, std::span<const uint8_t> b) {
        return !fec::is_repair(b) && n == gate->load();
    });
    ASSERT_TRUE(p.sender->announce_discovery().is_ok());
    ASSERT_TRUE(p.sender->process_all_queues().is_ok());
    ASSERT_TRUE(p.receiver->process_all_queues().is_ok());
    // Close the discovery frames' block so the data starts a new one.
    ASSERT_TRUE(p.sender
                    ->fec_flush_side(p.side, true,
                                     [&](std::span<const uint8_t> b) -> Result<void> {
                                         p.wire->push(b);
                                         return p.receiver->rx_packed_from_side(b, p.rx_side);
                                     })
                    .is_ok());
    const size_t before = p.wire->len();
    announced->store(before + 1);
    const FecStats rx0 = p.receiver->fec_side_stats(p.rx_side).value();
    for (uint32_t i = 0; i < 4; ++i) send(*p.sender, i);
    EXPECT_EQ(p.hits->load(), 4u) << "first data block repaired";
    const FecStats rx = p.receiver->fec_side_stats(p.rx_side).value();
    EXPECT_EQ(rx.recovered_frames, rx0.recovered_frames + 1);
}

TEST(SidefxFec, PartialBlockFlushesOnDeadline) {
    Pair p = pair(RouterSideOptions{}.with_fec(FecParams::make(8, 1, 40)), never_drop());
    send(*p.sender, 1);
    send(*p.sender, 2);
    ASSERT_TRUE(p.sender->periodic_no_timesync(0).is_ok());
    EXPECT_EQ(repairs(p.wire), 0u);
    p.now->store(60);
    ASSERT_TRUE(p.sender->periodic_no_timesync(0).is_ok());
    EXPECT_EQ(repairs(p.wire), 1u);
}

TEST(SidefxFec, SideWithoutFecSendsNoRepairs) {
    Pair p = pair(RouterSideOptions{}.with_fec(FecParams::OFF), never_drop());
    for (uint32_t i = 0; i < 10; ++i) send(*p.sender, i);
    EXPECT_EQ(repairs(p.wire), 0u);
    EXPECT_EQ(p.hits->load(), 10u);
    EXPECT_EQ(p.sender->fec_side_stats(p.side).value(), FecStats{});
}

TEST(SidefxFec, AutoSideWithoutAKnownPeerSendsNothing) {
    // The default (AUTO) sends repairs or probes only to a single hop-local
    // peer that discovery shows decodes them; this pair runs no discovery.
    Pair p = pair(RouterSideOptions{}, never_drop());
    EXPECT_EQ(p.sender->side_fec(p.side).value(), FecParams::AUTO);
    for (uint32_t i = 0; i < 400; ++i) {
        p.now->store(static_cast<uint64_t>(i) * 50);
        send(*p.sender, i);
        ASSERT_TRUE(p.sender->periodic_no_timesync(0).is_ok());
    }
    EXPECT_EQ(repairs(p.wire), 0u);
    const FecStats tx = p.sender->fec_side_stats(p.side).value();
    EXPECT_EQ(tx.repair_frames_sent, 0u);
    EXPECT_EQ(tx.active_repairs, 0u);
}

TEST(SidefxFec, SmallMtuSideSendsSplitRepairsAndRecoversAChunk) {
    const size_t mtu = 32;
    const RouterSideOptions opts =
        RouterSideOptions{}.with_small_packet_transport(mtu).with_fec(FecParams::make(3, 1, 0));
    // Lose the 5th frame (a chunk of the second block): the first block arms.
    Pair p = pair(opts, lose_source(4));
    for (uint32_t i = 0; i < 6; ++i) send(*p.sender, i);
    const auto wire = p.wire->snapshot();
    EXPECT_TRUE(std::all_of(wire.begin(), wire.end(), [&](const auto& f) { return f.size() <= mtu; }))
        << "every frame fits";
    EXPECT_TRUE(
        std::any_of(wire.begin(), wire.end(), [](const auto& f) { return f[0] == fec::FEC_REPAIR_PIECE_MARKER; }));
    EXPECT_FALSE(std::any_of(wire.begin(), wire.end(), [](const auto& f) { return f[0] == fec::FEC_REPAIR_MARKER; }));
    EXPECT_EQ(p.hits->load(), 6u);
    EXPECT_GE(p.receiver->fec_side_stats(p.rx_side).value().recovered_frames, 1u);
}

TEST(SidefxFec, SetSideFecValidatesAndResets) {
    Pair p = pair(RouterSideOptions{}, never_drop());
    EXPECT_TRUE(is_bad_arg(p.sender->set_side_fec(p.side, FecParams::make(40, 1, 0))));
    EXPECT_TRUE(is_bad_arg(p.sender->set_side_fec(99, FecParams::make(2, 1, 0))));
    ASSERT_TRUE(p.sender->set_side_fec(p.side, FecParams::make(2, 1, 0)).is_ok());
    EXPECT_EQ(p.sender->side_fec(p.side).value(), FecParams::make(2, 1, 0));
    send(*p.sender, 1);
    send(*p.sender, 2);
    EXPECT_EQ(repairs(p.wire), 1u);
    ASSERT_TRUE(p.sender->set_side_fec(p.side, FecParams::OFF).is_ok());
    for (uint32_t i = 0; i < 4; ++i) send(*p.sender, i);
    EXPECT_EQ(repairs(p.wire), 1u);
}

TEST(SidefxFec, AdaptiveSideFollowsTheLossHint) {
    Pair p = pair(RouterSideOptions{}.with_fec(FecParams::RADIO), never_drop());
    // Unknown loss: the configured k = 2, r = 1.
    for (uint32_t i = 0; i < 4; ++i) send(*p.sender, i);
    EXPECT_EQ(repairs(p.wire), 2u);
    // Clean link: no repairs except one probe every FEC_PROBE_BLOCKS blocks
    // (and FEC_PROBE_INTERVAL_MS): 16 blocks 200 ms apart.
    ASSERT_TRUE(p.sender->set_side_fec_loss_hint(p.side, uint16_t{5}).is_ok());
    size_t before = repairs(p.wire);
    for (uint32_t i = 0; i < 32; ++i) {
        p.now->store(static_cast<uint64_t>(i) * 100);
        send(*p.sender, i);
    }
    const size_t probes = repairs(p.wire) - before;
    EXPECT_TRUE(probes >= 1 && probes <= 3) << probes;
    EXPECT_EQ(p.sender->fec_side_stats(p.side).value().active_repairs, 0u);
    EXPECT_EQ(p.sender->fec_side_stats(p.side).value().loss_permille, 5u);
    // Heavy loss: one more repair when the build has full Reed-Solomon.
    ASSERT_TRUE(p.sender->set_side_fec_loss_hint(p.side, uint16_t{250}).is_ok());
    before = repairs(p.wire);
    for (uint32_t i = 0; i < 4; ++i) send(*p.sender, i);
    const size_t per_block = (repairs(p.wire) - before) / 2;
    EXPECT_EQ(per_block, static_cast<size_t>(std::min<uint8_t>(fec::FEC_MAX_R, 2)));
}

TEST(SidefxFec, ReceiverLossEstimateDrivesTheReverseDirection) {
    // A receiver measures the peer's loss from repaired blocks.
    auto drops = std::make_shared<std::atomic<size_t>>(0);
    Pair p = pair(RouterSideOptions{}.with_fec(FecParams::make(2, 1, 0)),
                  [drops](size_t, std::span<const uint8_t> b) { return !fec::is_repair(b) && drops->fetch_add(1) % 5 == 4; });
    for (uint32_t i = 0; i < 80; ++i) send(*p.sender, i);
    const uint16_t loss = p.receiver->fec_side_stats(p.rx_side).value().loss_permille;
    EXPECT_TRUE(loss >= 100 && loss <= 300) << loss;
}

TEST(SidefxFec, HopReliableRetransmissionsAreNotProtected) {
    ensure_common_test_schema();
    Hits hits = std::make_shared<std::atomic<size_t>>(0);
    auto sender = Router::new_with_clock(RouterConfig::make({}).with_reliable_enabled(true), StepClock::new_box(0, 250));
    auto receiver = Router::new_with_clock(RouterConfig::make(handlers(hits)).with_reliable_enabled(true),
                                           router::make_fn_clock([]() -> uint64_t { return 0; }));
    RouterSideOptions reliable{};
    reliable.reliable_enabled = true;
    auto sender_side = std::make_shared<std::optional<RouterSideId>>();
    auto sender_mu = std::make_shared<std::mutex>();
    // Upstream holds `Arc` clones both ways (a cycle); the back edge is weak
    // here so the routers are freed.
    std::weak_ptr<Router> weak_sender = sender;
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "TO_SENDER",
        [weak_sender, sender_side, sender_mu](std::span<const uint8_t> b) -> Result<void> {
            std::optional<RouterSideId> side;
            {
                std::lock_guard<std::mutex> lock(*sender_mu);
                side = *sender_side;
            }
            if (side) {
                if (auto s = weak_sender.lock()) SEDS_TRY(s->rx_packed_from_side(b, *side));
            }
            return Ok();
        },
        reliable);
    Wire wire = make_wire();
    const RouterSideId side = sender->add_side_packed_with_options(
        "TO_RECEIVER",
        [r = receiver, w = wire, rx_side](std::span<const uint8_t> b) -> Result<void> {
            const bool first = w->empty();
            w->push(b);
            if (!first) {
                SEDS_TRY(r->rx_packed_from_side(b, rx_side));
            }
            return Ok();
        },
        reliable.with_fec(FecParams::make(8, 1, 0)));
    {
        std::lock_guard<std::mutex> lock(*sender_mu);
        *sender_side = side;
    }
    send(*sender, 1);
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(sender->process_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(hits->load(), 1u);
    const auto frames = wire->snapshot();
    std::vector<std::vector<uint8_t>> sources;
    for (const auto& f : frames) {
        if (!fec::is_repair(f)) sources.push_back(f);
    }
    size_t replays = 0;
    for (size_t i = 0; i < sources.size(); ++i) {
        if (std::find(sources.begin(), sources.begin() + static_cast<std::ptrdiff_t>(i), sources[i]) !=
            sources.begin() + static_cast<std::ptrdiff_t>(i)) {
            replays += 1;
        }
    }
    EXPECT_GE(replays, 1u) << "the dropped frame was retransmitted";
    const FecStats tx = sender->fec_side_stats(side).value();
    EXPECT_EQ(static_cast<size_t>(tx.protected_frames), sources.size() - replays);
}

// Upstream drives a `Relay` (src/relay.rs, ported after the router). A Relay
// is `Router::new_with_clock(RelayConfig::default().core =
// RouterConfig::relay(), clock)` whose `rx_packed_from_side(side, bytes)` is
// the core's `rx_packed_queue_from_side(bytes, side)` (only its invalid-side
// error text differs, unused here), so this test drives that core directly.
TEST(SidefxFec, RelayRepairsOnIngressAndReprotectsOnEgress) {
    ensure_common_test_schema();
    Hits hits = std::make_shared<std::atomic<size_t>>(0);
    Now now = std::make_shared<std::atomic<uint64_t>>(0);
    auto receiver = Router::new_with_clock(RouterConfig::make(handlers(hits)), clock(now));
    auto relay = Router::new_with_clock(RouterConfig::relay(), clock(now));
    auto sender = Router::new_with_clock(RouterConfig::make({}), clock(now));
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "IN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, RouterSideOptions{});
    Wire hop2 = make_wire();
    relay->add_side_packed_with_options(
        "DOWN",
        [r = receiver, h2 = hop2, rx_side](std::span<const uint8_t> b) -> Result<void> {
            h2->push(b);
            (void)r->rx_packed_from_side(b, rx_side);
            return Ok();
        },
        RouterSideOptions{}.with_fec(FecParams::make(2, 1, 0)));
    const RouterSideId ingress =
        relay->add_side_packed("UP", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    Wire hop1 = make_wire();
    auto seen = std::make_shared<std::atomic<size_t>>(0);
    sender->add_side_packed_with_options(
        "OUT",
        [rl = relay, h1 = hop1, seen, ingress](std::span<const uint8_t> b) -> Result<void> {
            h1->push(b);
            // Lose the 6th data frame on hop 1 (the first block armed the relay).
            if (!fec::is_repair(b) && seen->fetch_add(1) == 5) {
                return Ok();
            }
            return rl->rx_packed_queue_from_side(b, ingress);
        },
        RouterSideOptions{}.with_fec(FecParams::make(4, 1, 0)));
    for (uint32_t i = 0; i < 8; ++i) {
        send(*sender, i);
        for (int j = 0; j < 4; ++j) {
            ASSERT_TRUE(relay->process_all_queues().is_ok());
            ASSERT_TRUE(receiver->process_all_queues().is_ok());
        }
    }
    EXPECT_EQ(hits->load(), 8u) << "the relay rebuilt the lost frame";
    EXPECT_EQ(relay->fec_side_stats(ingress).value().recovered_frames, 1u);
    const auto h1 = hop1->snapshot();
    const auto h2 = hop2->snapshot();
    size_t sources = 0;
    size_t repair_count = 0;
    for (const auto& f : h2) {
        if (!fec::is_repair(f)) {
            sources += 1;
            continue;
        }
        repair_count += 1;
        EXPECT_EQ(std::find(h1.begin(), h1.end(), f), h1.end()) << "a repair was forwarded";
        EXPECT_EQ(f[2], 2) << "egress repairs use the egress k";
    }
    // The relay's own control frames are protected too: k = 2 over all.
    EXPECT_EQ(repair_count, sources / 2);
}

#if SEDSNET_FEATURE_COMPACT_BUNDLE
TEST(SidefxFec, BundleWriterProtectsItsBundles) {
    ensure_common_test_schema();
    Hits hits = std::make_shared<std::atomic<size_t>>(0);
    Now now = std::make_shared<std::atomic<uint64_t>>(0);
    auto receiver = Router::new_with_clock(RouterConfig::make(handlers(hits)), clock(now));
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "IN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, RouterSideOptions{});
    auto sender = Router::new_with_clock(RouterConfig::make({}), clock(now));
    // The writer collects canonical frames; the router must not protect them.
    Wire pending = make_wire();
    const RouterSideId side = sender->add_side_packed_with_options(
        "RADIO",
        [p = pending](std::span<const uint8_t> b) -> Result<void> {
            p->push(b);
            return Ok();
        },
        RouterSideOptions{}.with_compact_bundle().with_fec(FecParams::make(2, 1, 400)));
    std::vector<std::vector<uint8_t>> air;
    for (uint32_t turn = 0; turn < 4; ++turn) {
        for (uint32_t i = 0; i < 2; ++i) send(*sender, turn * 2 + i);
        std::vector<std::vector<uint8_t>> frames;
        {
            std::lock_guard<std::mutex> lock(pending->mu);
            frames.swap(pending->frames);
        }
        EXPECT_TRUE(std::all_of(frames.begin(), frames.end(), [](const auto& f) { return !fec::is_repair(f); }));
        std::vector<std::span<const uint8_t>> refs(frames.begin(), frames.end());
        auto bundle = wire_bundle::pack_bundle(refs);
        ASSERT_TRUE(bundle.is_ok());
        air.push_back(bundle.value());
        ASSERT_TRUE(sender
                        ->fec_protect_frame(side, bundle.value(),
                                            [&](std::span<const uint8_t> r) -> Result<void> {
                                                air.emplace_back(r.begin(), r.end());
                                                return Ok();
                                            })
                        .is_ok());
        ASSERT_TRUE(sender
                        ->fec_flush_side(side, false,
                                         [&](std::span<const uint8_t> r) -> Result<void> {
                                             air.emplace_back(r.begin(), r.end());
                                             return Ok();
                                         })
                        .is_ok());
    }
    EXPECT_EQ(std::count_if(air.begin(), air.end(), [](const auto& f) { return fec::is_repair(f); }), 2);
    // Lose the third bundle: its block's repair rebuilds it.
    for (size_t n = 0; n < air.size(); ++n) {
        if (n != 3) {
            ASSERT_TRUE(receiver->rx_packed_from_side(air[n], rx_side).is_ok());
        }
    }
    EXPECT_EQ(hits->load(), 8u);
}
#endif

TEST(SidefxFec, HighSideIdsUseFec) {
    Pair p = pair(RouterSideOptions{}, never_drop());
    RouterSideId last = p.side;
    for (int i = 0; i < 34; ++i) {
        last = p.sender->add_side_packed_with_options(
            "X" + std::to_string(i), [](std::span<const uint8_t>) -> Result<void> { return Ok(); },
            RouterSideOptions{});
    }
    EXPECT_GE(last, 32u);
    Wire wire = make_wire();
    ASSERT_TRUE(p.sender->remove_side(last).is_ok());
    const RouterSideId high = p.sender->add_side_packed_with_options(
        "HIGH",
        [w = wire](std::span<const uint8_t> b) -> Result<void> {
            w->push(b);
            return Ok();
        },
        RouterSideOptions{}.with_fec(FecParams::make(2, 1, 0)));
    EXPECT_EQ(high, last);
    for (RouterSideId id = 0; id < high; ++id) {
        ASSERT_TRUE(p.sender->set_side_egress_enabled(id, false).is_ok());
    }
    for (uint32_t i = 0; i < 4; ++i) send(*p.sender, i);
    EXPECT_EQ(repairs(wire), 2u);
    EXPECT_EQ(p.sender->fec_side_stats(high).value().repair_frames_sent, 2u);
}

struct IsrPair {
    std::shared_ptr<Router> sender;
    std::shared_ptr<Router> receiver;
    Hits hits;
    Wire wire;
    RouterSideId rx_side = 0;
};

/// Receiver fed through the ISR entry: frames and repairs are queued raw in
/// the ISR; the task-context drain records frames and rebuilds the lost one.
IsrPair isr_pair(size_t lost_source) {
    ensure_common_test_schema();
    Hits hits = std::make_shared<std::atomic<size_t>>(0);
    Now now = std::make_shared<std::atomic<uint64_t>>(0);
    auto sender = Router::new_with_clock(RouterConfig::make({}), clock(now));
    auto receiver = Router::new_with_clock(RouterConfig::make(handlers(hits)), clock(now));
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "IN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, RouterSideOptions{});
    Wire wire = make_wire();
    DropFn drop = lose_source(lost_source);
    auto count = std::make_shared<std::atomic<size_t>>(0);
    sender->add_side_packed_with_options(
        "OUT",
        [rx = receiver, w = wire, drop, count, rx_side](std::span<const uint8_t> b) -> Result<void> {
            w->push(b);
            const size_t n = count->fetch_add(1);
            if (!drop(n, b)) {
                SEDS_TRY(rx->rx_packed_queue_from_side_isr(b, rx_side));
            }
            return Ok();
        },
        RouterSideOptions{}.with_fec(FecParams::make(4, 1, 0)));
    return IsrPair{sender, receiver, hits, wire, rx_side};
}

TEST(SidefxFec, IsrQueuedFramesGetFecInTaskContext) {
    // Lose the 6th frame (second block); the first block's repair arms the side.
    IsrPair p = isr_pair(5);
    for (uint32_t i = 0; i < 8; ++i) {
        send(*p.sender, i);
        // Drain in task context after each packet, as a board's task loop does.
        ASSERT_TRUE(p.receiver->process_rx_queue_with_timeout(0).is_ok());
    }
    EXPECT_EQ(repairs(p.wire), 2u);
    EXPECT_EQ(p.hits->load(), 8u) << "the lost frame was rebuilt";
    const FecStats rx = p.receiver->fec_side_stats(p.rx_side).value();
    EXPECT_EQ(rx.repair_frames_received, 2u);
    EXPECT_EQ(rx.recovered_frames, 1u);
}

TEST(SidefxFec, IsrQueueDrainedInOnePassStillRecovers) {
    // Everything sits in the ISR queue before one drain: repairs are queued at
    // the lowest priority, so the block's frames are recorded first.
    IsrPair p = isr_pair(5);
    for (uint32_t i = 0; i < 4; ++i) send(*p.sender, i);
    ASSERT_TRUE(p.receiver->process_all_queues().is_ok());
    for (uint32_t i = 4; i < 8; ++i) send(*p.sender, i);
    ASSERT_TRUE(p.receiver->process_all_queues().is_ok());
    ASSERT_TRUE(p.receiver->process_all_queues().is_ok());
    EXPECT_EQ(p.hits->load(), 8u);
    EXPECT_EQ(p.receiver->fec_side_stats(p.rx_side).value().recovered_frames, 1u);
}

}  // namespace
}  // namespace sedsnet::test::sidefx_fec

#endif  // SEDSNET_FEATURE_FEC
