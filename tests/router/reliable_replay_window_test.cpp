// Port of the inline tests of upstream src/router/replay_window.rs.
#include <gtest/gtest.h>

#include <deque>
#include <set>

#include "router.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;

constexpr uint16_t W = static_cast<uint16_t>(config::RX_REPLAY_WINDOW);

wire_format::ReliableOrigin o(uint16_t epoch, uint16_t seq) { return wire_format::ReliableOrigin{epoch, seq}; }

/// `check` of a frame stamped at `timestamp_ms`.
ReplayVerdict chk_at(ReplayTable& t, uint32_t source, wire_format::ReliableOrigin origin, uint64_t timestamp_ms,
                     uint64_t now_ms) {
    return t.check(RemoteOrigin{source, origin, timestamp_ms}, now_ms);
}

/// `check` of a frame stamped at time 0 (never newer than anything accepted,
/// so the timestamp restart rule stays out of the way).
ReplayVerdict chk(ReplayTable& t, uint32_t source, wire_format::ReliableOrigin origin, uint64_t now_ms) {
    return chk_at(t, source, origin, 0, now_ms);
}

/// `ReplayPeer::clone_check`: `check` without marking.
ReplayVerdict clone_check(const ReplayPeer& peer, uint16_t seq) {
    ReplayPeer copy = peer;
    return copy.check(seq);
}

TEST(ReliableReplayWindow, SameEpochRestartIsRecognisedByTimestamp) {
    // A board without boot entropy restarts with its previous epoch: its new
    // frames reuse sequences the window already holds (duplicates) or lies far
    // behind (stale). Their timestamps are newer than any accepted frame, so
    // they cannot be copies: the window restarts.
    ReplayTable t;
    for (uint16_t seq = 1; seq <= 300; ++seq) {
        EXPECT_EQ(chk_at(t, 9, o(4, seq), 1000 + uint64_t{seq}, 0), ReplayVerdict::New);
    }
    // Late copies keep their stamps: still duplicates.
    EXPECT_EQ(chk_at(t, 9, o(4, 120), 1120, 0), ReplayVerdict::Duplicate);
    // Restart: sequence 1 again, stamped later than frame 300.
    EXPECT_EQ(chk_at(t, 9, o(4, 1), 1400, 0), ReplayVerdict::New);
    EXPECT_EQ(chk_at(t, 9, o(4, 2), 1401, 0), ReplayVerdict::New);
    EXPECT_EQ(chk_at(t, 9, o(4, 2), 1401, 0), ReplayVerdict::Duplicate);
    // A late copy from before the restart (sequence 250 is ahead of the new
    // window) is recognised by its stamp: stale, never redelivered.
    EXPECT_EQ(chk_at(t, 9, o(4, 250), 1250, 0), ReplayVerdict::Stale);
    EXPECT_EQ(chk_at(t, 9, o(4, 3), 1402, 0), ReplayVerdict::New);
    EXPECT_EQ(t.stats.epoch_reuses, 1u);
    // Far behind (stale) after a long run: the same rule applies.
    ReplayTable t2;
    for (uint32_t seq = 1; seq <= uint32_t{W} + 200; ++seq) {
        EXPECT_EQ(chk_at(t2, 2, o(7, static_cast<uint16_t>(seq)), seq, 0), ReplayVerdict::New);
    }
    EXPECT_EQ(chk_at(t2, 2, o(7, 1), 1, 0), ReplayVerdict::Stale);
    EXPECT_EQ(chk_at(t2, 2, o(7, 1), uint64_t{W} + 500, 0), ReplayVerdict::New);
    EXPECT_EQ(t2.stats.epoch_reuses, 1u);
}

TEST(ReliableReplayWindow, DuplicatesLateCopiesAndReordering) {
    ReplayTable t;
    EXPECT_EQ(chk(t, 7, o(1, 10), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 7, o(1, 10), 0), ReplayVerdict::Duplicate);
    // Reordered older frames inside the window are new once.
    EXPECT_EQ(chk(t, 7, o(1, 5), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 7, o(1, 5), 0), ReplayVerdict::Duplicate);
    // A copy W - 64 frames old is still recognised (the ring keeps between
    // W - 63 and W frames).
    for (uint32_t seq = 11; seq <= 10u + W - 64; ++seq) {
        EXPECT_EQ(chk(t, 7, o(1, static_cast<uint16_t>(seq)), 0), ReplayVerdict::New);
    }
    EXPECT_EQ(chk(t, 7, o(1, 10), 0), ReplayVerdict::Duplicate);
    // W frames later 10 is below the floor: stale, never new again.
    EXPECT_EQ(chk(t, 7, o(1, static_cast<uint16_t>(10 + W)), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 7, o(1, 10), 0), ReplayVerdict::Stale);
    // Another source is independent.
    EXPECT_EQ(chk(t, 8, o(1, 10), 0), ReplayVerdict::New);
    EXPECT_EQ(t.stats.duplicates, 3u);
    EXPECT_EQ(t.stats.stale, 1u);
}

TEST(ReliableReplayWindow, LargeJumpsClearTheWindow) {
    ReplayTable t;
    for (uint16_t seq : {1, 2, 3, 70, 200, 30000}) EXPECT_EQ(chk(t, 1, o(9, seq), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 1, o(9, 3), 0), ReplayVerdict::Stale);
    EXPECT_EQ(chk(t, 1, o(9, 30000 - 1), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 1, o(9, 30000), 0), ReplayVerdict::Duplicate);
}

TEST(ReliableReplayWindow, EveryShiftKeepsMarksExact) {
    // Mark every third sequence, advancing by varying steps, and check each
    // in-window mark against a reference set.
    ReplayTable t;
    std::set<uint16_t> marked;
    uint16_t seq = 1;
    for (uint16_t step = 1; step < 300; ++step) {
        seq = static_cast<uint16_t>(seq + step % 67 + 1);
        ASSERT_EQ(chk(t, 3, o(2, seq), 0), ReplayVerdict::New);
        marked.insert(seq);
        uint16_t limit = std::min<uint16_t>(static_cast<uint16_t>(W - 64), seq);
        for (uint16_t back = 0; back < limit; ++back) {
            uint16_t s = static_cast<uint16_t>(seq - back);
            if (marked.count(s) == 0) continue;
            ASSERT_EQ(clone_check(t.peers[0], s), ReplayVerdict::Duplicate) << "seq " << s << " at hwm " << seq;
        }
    }
}

TEST(ReliableReplayWindow, SequenceWraparound) {
    // Several full laps of the 16-bit sequence, as the sender produces it
    // (1..=65535, then 1), with late copies and reordering at the wrap: every
    // frame is new exactly once.
    ReplayTable t;
    uint32_t sender = 65000;
    auto next = [](uint32_t& n) {
        uint16_t s = static_cast<uint16_t>(n % 65535 + 1);
        n += 1;
        return s;
    };
    std::deque<uint16_t> recent;
    for (int i = 0; i < 200000; ++i) {
        uint16_t s = next(sender);
        ASSERT_EQ(chk(t, 4, o(3, s), 0), ReplayVerdict::New) << s;
        recent.push_back(s);
        if (recent.size() > 100) recent.pop_front();
        // A late copy of a frame 50 back is recognised across the wrap.
        uint16_t late = recent[recent.size() >= 50 ? recent.size() - 50 : 0];
        ASSERT_EQ(chk(t, 4, o(3, late), 0), ReplayVerdict::Duplicate) << late;
    }
    // Out of order around the wrap: 65535 and 1 swapped.
    ReplayTable t2;
    for (uint16_t s : {65530, 65531, 1, 65535, 2, 65534}) EXPECT_EQ(chk(t2, 5, o(3, s), 0), ReplayVerdict::New) << s;
    for (uint16_t s : {65530, 65535, 1, 2}) EXPECT_EQ(chk(t2, 5, o(3, s), 0), ReplayVerdict::Duplicate) << s;
    // A frame further back than the window is stale, not "ahead".
    EXPECT_EQ(chk(t2, 5, o(3, static_cast<uint16_t>(2 - (W + 1))), 0), ReplayVerdict::Stale);
}

TEST(ReliableReplayWindow, RestartWithNewEpochAndStaleOldEpoch) {
    ReplayTable t;
    for (uint16_t seq = 1; seq <= 500; ++seq) EXPECT_EQ(chk(t, 5, o(100, seq), 0), ReplayVerdict::New);
    // Reboot: a new epoch restarts at 1 and is delivered.
    EXPECT_EQ(chk(t, 5, o(200, 1), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 5, o(200, 2), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 5, o(200, 1), 0), ReplayVerdict::Duplicate);
    // A late copy from before the reboot is stale, not a new boot.
    EXPECT_EQ(chk(t, 5, o(100, 499), 0), ReplayVerdict::Stale);
    EXPECT_EQ(chk(t, 5, o(200, 3), 0), ReplayVerdict::New);
    EXPECT_EQ(t.stats.restarts, 1u);
}

TEST(ReliableReplayWindow, ForgottenSourceIsRelearnedOnlyAfterIdle) {
    ReplayTable t;
    const uint32_t n = static_cast<uint32_t>(config::RX_REPLAY_PEERS);
    for (uint32_t source = 0; source < n; ++source) EXPECT_EQ(chk(t, source, o(1, 1), 0), ReplayVerdict::New);
    // All sources active: a new one waits (no receipt; its sender retries).
    EXPECT_EQ(chk(t, n, o(1, 1), 1000), ReplayVerdict::Deferred);
    // Keep all but source 0 active, then let source 0 go idle.
    const uint64_t later = config::RX_REPLAY_IDLE_MS;
    for (uint32_t source = 1; source < n; ++source) EXPECT_EQ(chk(t, source, o(1, 2), later), ReplayVerdict::New);
    EXPECT_EQ(chk(t, n, o(1, 1), later), ReplayVerdict::New);
    EXPECT_EQ(chk(t, n, o(1, 1), later), ReplayVerdict::Duplicate);
    EXPECT_EQ(t.stats.forgotten, 1u);
    // Source 0 comes back: relearned with a fresh window once a slot is idle
    // again.
    const uint64_t much_later = later * 3;
    EXPECT_EQ(chk(t, 0, o(1, 7), much_later), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 0, o(1, 7), much_later), ReplayVerdict::Duplicate);
}

TEST(ReliableReplayWindow, ForgetReacceptsAFailedFrame) {
    ReplayTable t;
    EXPECT_EQ(chk(t, 1, o(1, 3), 0), ReplayVerdict::New);
    t.forget(1, o(1, 3));
    EXPECT_EQ(chk(t, 1, o(1, 3), 0), ReplayVerdict::New);
    EXPECT_EQ(chk(t, 1, o(1, 3), 0), ReplayVerdict::Duplicate);
}

// Not upstream: pins `set_boot_epoch` / `set_boot_entropy` / `boot_epoch`.
TEST(ReliableReplayWindow, FixedBootEpochIsKeptAndZeroRestoresDrawn) {
    set_boot_epoch(0x1234);
    EXPECT_EQ(boot_epoch(0, 1), 0x1234);
    // Entropy given after a fixed epoch leaves it as given.
    set_boot_entropy(0xFFFF'0000);
    EXPECT_EQ(boot_epoch(5, 2), 0x1234);
    set_boot_epoch(0);
    EXPECT_NE(boot_epoch(0, 1), 0);
}

}  // namespace
