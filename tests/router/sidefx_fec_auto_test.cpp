// Port of upstream src/tests/fec_tests.rs (AUTO links): two routers joined by
// one side each, both directions lossy, running discovery, with the default
// (AUTO) FEC on real link shapes.
#include "sidefx_fec_support.hpp"

#if SEDSNET_FEATURE_FEC

#include <cstdio>
#include <optional>
#include <string>

namespace sedsnet::test::sidefx_fec {
namespace {

using fec::FecParams;

/// Extra nodes on a shared bus and their side ids.
struct BusNodes {
    std::mutex mu;
    std::vector<std::pair<std::shared_ptr<Router>, RouterSideId>> nodes;
};
using Bus = std::shared_ptr<BusNodes>;

struct SideSlot {
    std::mutex mu;
    std::optional<RouterSideId> side;
    std::optional<RouterSideId> get() {
        std::lock_guard<std::mutex> lock(mu);
        return side;
    }
    void set(RouterSideId s) {
        std::lock_guard<std::mutex> lock(mu);
        side = s;
    }
};

/// Deterministic loss: a 64-bit LCG per direction.
std::function<bool()> lossy(uint64_t seed, std::shared_ptr<std::atomic<size_t>> loss) {
    auto state = std::make_shared<std::atomic<uint64_t>>(seed);
    return [state, loss]() {
        const uint64_t x = state->load() * 6364136223846793005ULL + 1442695040888963407ULL;
        state->store(x);
        return ((x >> 33) % 1000) < static_cast<uint64_t>(loss->load());
    };
}

struct Link {
    std::shared_ptr<Router> a;
    std::shared_ptr<Router> b;
    RouterSideId a_side = 0;
    RouterSideId b_side = 0;
    Now now;
    /// Frames A sent to B (repairs included).
    Wire ab;
    std::shared_ptr<std::atomic<size_t>> loss;
    /// More nodes on A's side (a shared bus): they hear what A sends.
    Bus bus;

    /// Run `ms` milliseconds with one frame each way every `gap_ms`.
    void run(uint64_t ms, uint64_t gap_ms) const {
        const uint64_t start = now->load();
        uint64_t t = start;
        while (t < start + ms) {
            t += gap_ms;
            now->store(t);
            for (const auto* r : {&a, &b}) {
                // A lossy link fills the reliable window now and then.
                (void)(*r)->tx(gps(static_cast<uint32_t>(t)));
            }
            for (const auto* r : {&a, &b}) {
                ASSERT_TRUE((*r)->periodic_no_timesync(0).is_ok());
                ASSERT_TRUE((*r)->process_all_queues().is_ok());
            }
        }
    }

    /// Repair frames (and pieces) A sent to B, and all frames A sent.
    std::pair<size_t, size_t> counts() const {
        const auto wire = ab->snapshot();
        size_t r = 0;
        for (const auto& f : wire) r += fec::is_repair(f) ? 1 : 0;
        return {r, wire.size()};
    }

    /// Milliseconds until A sends repairs on every block (up to `limit`).
    std::optional<uint64_t> time_to_repairs(uint64_t gap_ms, uint64_t limit) const {
        uint64_t waited = 0;
        while (waited < limit) {
            run(100, gap_ms);
            waited += 100;
            if (a->fec_side_stats(a_side).value().active_repairs > 0) {
                return waited;
            }
        }
        return std::nullopt;
    }
};

Link link(const RouterSideOptions& opts) {
    ensure_common_test_schema();
    Now now = std::make_shared<std::atomic<uint64_t>>(1);
    auto a = Router::new_with_clock(RouterConfig::make({}), clock(now));
    Hits hits = std::make_shared<std::atomic<size_t>>(0);
    auto b = Router::new_with_clock(RouterConfig::make(handlers(hits)), clock(now));
    auto loss = std::make_shared<std::atomic<size_t>>(0);
    Wire ab = make_wire();
    auto a_slot = std::make_shared<SideSlot>();
    auto b_slot = std::make_shared<SideSlot>();
    Bus bus = std::make_shared<BusNodes>();
    const RouterSideId a_side = a->add_side_packed_with_options(
        "TO_B",
        [b2 = b, slot = b_slot, drop_ab = lossy(7, loss), w = ab, others = bus](std::span<const uint8_t> bytes)
            -> Result<void> {
            w->push(bytes);
            {
                std::lock_guard<std::mutex> lock(others->mu);
                for (const auto& [node, side] : others->nodes) {
                    (void)node->rx_packed_from_side(bytes, side);
                }
            }
            if (auto side = slot->get(); side && !drop_ab()) {
                (void)b2->rx_packed_from_side(bytes, *side);
            }
            return Ok();
        },
        opts);
    // Upstream holds `Arc` clones both ways (a cycle); the back edge is weak
    // here so the routers are freed.
    std::weak_ptr<Router> weak_a = a;
    const RouterSideId b_side = b->add_side_packed_with_options(
        "TO_A",
        [weak_a, slot = a_slot, drop_ba = lossy(11, loss)](std::span<const uint8_t> bytes) -> Result<void> {
            if (auto side = slot->get(); side && !drop_ba()) {
                if (auto a2 = weak_a.lock()) (void)a2->rx_packed_from_side(bytes, *side);
            }
            return Ok();
        },
        opts);
    a_slot->set(a_side);
    b_slot->set(b_side);
    return Link{a, b, a_side, b_side, now, ab, loss, bus};
}

/// CAN FD (64-byte frames) and an unlimited link (UART / IP).
RouterSideOptions can_fd() { return RouterSideOptions{}.with_small_packet_transport(64); }

TEST(SidefxFec, AutoCleanLinkSendsOnlyBoundedProbes) {
    const std::pair<std::string, RouterSideOptions> cases[] = {{"can-fd", can_fd()}, {"uart", RouterSideOptions{}}};
    for (const auto& [name, opts] : cases) {
        Link l = link(opts);
        // 200 frames/s each way for 30 s, no loss.
        l.run(30'000, 5);
        const auto [repair_frames, frames] = l.counts();
        const auto tx = l.a->fec_side_stats(l.a_side).value();
        EXPECT_EQ(tx.active_repairs, 0u) << name;
        EXPECT_GT(repair_frames, 0u) << name << ": probes keep the peer measuring";
        // At most one probe per FEC_PROBE_INTERVAL_MS, each at most two
        // pieces (one whole repair on an unlimited link).
        const size_t per_probe = name == "can-fd" ? 2 : 1;
        const size_t bound = per_probe * (30'000 / static_cast<size_t>(fec::FEC_PROBE_INTERVAL_MS) + 1);
        EXPECT_LE(repair_frames, bound) << name << ": " << repair_frames << " repair frames > " << bound;
        EXPECT_LT(repair_frames * 100, frames) << name << ": " << repair_frames << " of " << frames << " frames";
        // The peer measured the clean link from the probes.
        EXPECT_EQ(l.b->fec_side_stats(l.b_side).value().loss_permille, 0u);
    }
}

TEST(SidefxFec, AutoLossyLinkTurnsRepairsOn) {
    Link l = link(can_fd());
    l.run(5'000, 5);
    EXPECT_EQ(l.a->fec_side_stats(l.a_side).value().active_repairs, 0u);
    l.loss->store(100);
    const auto after = l.time_to_repairs(5, 60'000);
    EXPECT_TRUE(after.has_value() && *after <= 20'000) << (after ? std::to_string(*after) : "None");
    // Repairs now follow every block (two pieces of a 16-frame block) and
    // rebuild lost frames.
    const size_t before = l.counts().first;
    const uint32_t protected_frames = l.a->fec_side_stats(l.a_side).value().protected_frames;
    l.run(2'000, 5);
    const size_t repair_frames = l.counts().first;
    const uint32_t blocks = (l.a->fec_side_stats(l.a_side).value().protected_frames - protected_frames) / 16;
    EXPECT_GE(static_cast<uint32_t>(repair_frames - before) + 2, 2 * blocks)
        << (repair_frames - before) << " repairs for " << blocks << " blocks";
    EXPECT_GT(l.b->fec_side_stats(l.b_side).value().recovered_frames, 0u);
    // Clean again: repairs switch off by themselves.
    l.loss->store(0);
    l.run(30'000, 5);
    EXPECT_EQ(l.a->fec_side_stats(l.a_side).value().active_repairs, 0u);
}

TEST(SidefxFec, ExplicitOffAndRouterSwitchNeverSendRepairs) {
    for (bool global : {false, true}) {
        const RouterSideOptions opts = global ? can_fd() : can_fd().with_fec(FecParams::OFF);
        Link l = link(opts);
        if (global) {
            l.a->set_fec_enabled(false);
            EXPECT_FALSE(l.a->fec_enabled());
        }
        // B sends repairs on every block: A still decodes them. (An AUTO side
        // measures the loss from its peer's repairs, so with A silent B would
        // not turn its own on.)
        ASSERT_TRUE(l.b->set_side_fec(l.b_side, FecParams::make(16, 1, 100)).is_ok());
        l.loss->store(150);
        l.run(20'000, 5);
        EXPECT_EQ(l.counts().first, 0u) << "global switch: " << global;
        EXPECT_EQ(l.a->fec_side_stats(l.a_side).value().repair_frames_sent, 0u);
        EXPECT_GT(l.a->fec_side_stats(l.a_side).value().repair_frames_received, 0u);
    }
}

TEST(SidefxFec, SharedBusAutoSideSendsNothing) {
    // Two peers on A's side: blocks of interleaved producers cannot be told
    // apart, so AUTO stays silent there.
    Link l = link(can_fd());
    auto c = Router::new_with_clock(RouterConfig::make({}), clock(l.now));
    const RouterSideId c_side = c->add_side_packed_with_options(
        "BUS",
        [a2 = l.a, a_side = l.a_side](std::span<const uint8_t> bytes) -> Result<void> {
            return a2->rx_packed_from_side(bytes, a_side);
        },
        can_fd().with_fec(FecParams::OFF));
    {
        std::lock_guard<std::mutex> lock(l.bus->mu);
        l.bus->nodes.emplace_back(c, c_side);
    }
    for (int i = 0; i < 30; ++i) {
        l.run(1'000, 5);
        ASSERT_TRUE(c->periodic_no_timesync(0).is_ok());
        ASSERT_TRUE(c->process_all_queues().is_ok());
    }
    EXPECT_EQ(l.counts().first, 0u);
    // Upstream leaks this A <-> C cycle; break it so both routers are freed.
    std::lock_guard<std::mutex> lock(l.bus->mu);
    l.bus->nodes.clear();
}

/// Steady-state FEC overhead of the default (AUTO) per link type and how fast
/// repairs come back on when loss appears (upstream `#[ignore]`; run with
/// --gtest_also_run_disabled_tests).
TEST(SidefxFec, DISABLED_AutoReport) {
    struct Case {
        const char* name;
        RouterSideOptions opts;
        uint64_t gap;
    };
    const Case cases[] = {
        {"can-fd 64B, 1000 fps", can_fd(), 1},  {"can-fd 64B, 200 fps", can_fd(), 5},
        {"can-fd 64B, 10 fps", can_fd(), 100},  {"uart/ip, 200 fps", RouterSideOptions{}, 5},
        {"uart/ip, 10 fps", RouterSideOptions{}, 100},
    };
    for (const auto& c : cases) {
        const std::string name = c.name;
        Link l = link(c.opts);
        l.run(10'000, c.gap);
        const auto [r0, f0] = l.counts();
        const uint32_t b0 = l.a->fec_side_stats(l.a_side).value().repair_bytes_sent;
        l.run(60'000, c.gap);
        const auto [r1, f1] = l.counts();
        const uint32_t b1 = l.a->fec_side_stats(l.a_side).value().repair_bytes_sent;
        const size_t repair_frames = r1 - r0;
        const size_t frames = f1 - f0;
        std::printf("FECAUTO %s: clean 60 s: %zu repair frames / %zu frames (%.3f %%), %.1f B/s\n", c.name,
                    repair_frames, frames, 100.0 * static_cast<double>(repair_frames) / static_cast<double>(frames),
                    static_cast<double>(b1 - b0) / 60.0);
        auto opts = [&]() { return name.rfind("can", 0) == 0 ? can_fd() : RouterSideOptions{}; };
        for (size_t loss : {size_t{50}, size_t{100}, size_t{200}}) {
            Link lossy_link = link(opts());
            lossy_link.run(10'000, c.gap);
            lossy_link.loss->store(loss);
            const auto on = lossy_link.time_to_repairs(c.gap, 120'000);
            std::printf("FECAUTO %s: loss %zu permille -> repairs on after %s ms\n", c.name, loss,
                        on ? ("Some(" + std::to_string(*on) + ")").c_str() : "None");
        }
        // Low loss, below the turn-on level: what the short-term estimate
        // costs in repairs.
        for (size_t loss : {size_t{5}, size_t{10}}) {
            Link low = link(opts());
            low.loss->store(loss);
            low.run(10'000, c.gap);
            const auto [lr0, lf0] = low.counts();
            low.run(60'000, c.gap);
            const auto [lr1, lf1] = low.counts();
            std::printf("FECAUTO %s: loss %zu permille steady: %zu repair frames / %zu frames (%.2f %%)\n", c.name,
                        loss, lr1 - lr0, lf1 - lf0,
                        100.0 * static_cast<double>(lr1 - lr0) / static_cast<double>(lf1 - lf0));
        }
    }
}

}  // namespace
}  // namespace sedsnet::test::sidefx_fec

#endif  // SEDSNET_FEATURE_FEC
