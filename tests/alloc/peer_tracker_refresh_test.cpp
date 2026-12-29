// Port of upstream tests/peer_tracker_refresh.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "alloc_support.hpp"
#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
#include "timesync.hpp"
#endif

// Upstream's allocator, per thread: while LIMIT is Some(max) it records the
// largest request and refuses any larger than max; while TRACK is set it
// counts allocations exactly the size of one boxed TimeSyncSource record.
namespace {
thread_local bool TRACK = false;
thread_local std::optional<size_t> LIMIT;
thread_local size_t LARGEST = 0;
thread_local size_t RECORDS = 0;
}  // namespace

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
constexpr size_t RECORD_BYTES = sizeof(sedsnet::timesync::TimeSyncSource);
#else
constexpr size_t RECORD_BYTES = 0;
#endif

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (LIMIT) {
        LARGEST = std::max(LARGEST, size);
        if (size > *LIMIT) return false;
    }
    if (TRACK && size == RECORD_BYTES) ++RECORDS;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
namespace {

using namespace sedsnet;
using timesync::TimeSyncConfig;
using timesync::TimeSyncTracker;

TEST(PeerTrackerRefresh, TrackerRefreshReusesThePeerRecord) {
    auto tracker = TimeSyncTracker::make(TimeSyncConfig{});
    auto first = timesync::build_timesync_announce_with_sender("CLOCK_PEER", 1, 100'000);
    auto next = timesync::build_timesync_announce_with_sender("CLOCK_PEER", 1, 101'000);
    ASSERT_TRUE(first.is_ok() && next.is_ok());
    ASSERT_TRUE(tracker.handle_announce(first.value(), 0).is_ok());
    RECORDS = 0;
    TRACK = true;
    auto result = tracker.handle_announce(next.value(), 1000);
    TRACK = false;
    EXPECT_TRUE(result.is_ok());
    EXPECT_EQ(RECORDS, 0u) << "known peer refresh must reuse its record";
    ASSERT_NE(tracker.best_active_source(1000), nullptr);
    EXPECT_EQ(tracker.best_active_source(1000)->last_time_ms, 101'000u);
}

TEST(PeerTrackerRefresh, ThirtyTwoPeerSourcesFitSmallContiguousBlocksAndKeepAllSources) {
    const char* names[] = {
        "P00", "P01", "P02", "P03", "P04", "P05", "P06", "P07", "P08", "P09", "P10", "P11", "P12", "P13", "P14", "P15",
        "P16", "P17", "P18", "P19", "P20", "P21", "P22", "P23", "P24", "P25", "P26", "P27", "P28", "P29", "P30", "P31",
    };
    TimeSyncConfig cfg;
    cfg.source_timeout_ms = 1000;
    auto tracker = TimeSyncTracker::make(cfg);
    std::vector<Packet> packets;
    for (size_t i = 0; i < std::size(names); ++i) {
        auto p = timesync::build_timesync_announce_with_sender(names[i], i, 100'000 + i);
        ASSERT_TRUE(p.is_ok());
        packets.push_back(std::move(p).value());
    }
    LARGEST = 0;
    LIMIT = 512;
    bool ok = true;
    for (size_t i = 0; i < packets.size(); ++i) ok &= tracker.handle_announce(packets[i], i).is_ok();
    LIMIT.reset();
    EXPECT_TRUE(ok);
    EXPECT_LE(LARGEST, 512u);
    for (size_t i = 0; i < std::size(names); ++i) {
        auto* best = tracker.best_active_source(1000 + i);
        ASSERT_NE(best, nullptr);
        EXPECT_EQ(best->sender, names[i]);
    }
    tracker.refresh(2000);
    EXPECT_EQ(tracker.best_active_source(2000), nullptr);
}

}  // namespace
#endif
