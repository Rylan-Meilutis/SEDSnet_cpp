// Port of upstream tests/peer_clock_allocation.rs.
//
// Fail the new record/key allocations with the real global allocator.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "alloc_support.hpp"
#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
#include "timesync.hpp"
#endif

// Upstream's allocator, per thread: while FAIL is Some(target) it counts
// allocations and refuses (returns null for) the target-th one, and tracks
// the live bytes of the allocations it let through.
namespace {
thread_local std::optional<size_t> FAIL;
thread_local size_t COUNT = 0;
thread_local std::ptrdiff_t LIVE = 0;

void watch(size_t target) {
    COUNT = 0;
    LIVE = 0;
    FAIL = target;
}
std::pair<size_t, std::ptrdiff_t> finish() {
    FAIL.reset();
    return {COUNT, LIVE};
}
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (FAIL) {
        ++COUNT;
        if (COUNT == *FAIL) return false;
        LIVE += static_cast<std::ptrdiff_t>(size);
    }
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t size, std::size_t) {
    if (FAIL) LIVE -= static_cast<std::ptrdiff_t>(size);
}

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
namespace {

using namespace sedsnet;
using timesync::NetworkClock;
using timesync::PartialNetworkTime;

// Upstream's new source is "NEW". A Rust String key always takes its own
// allocation, while a C++ std::string stores a name this short inline
// (small-string optimisation) and never allocates for it. The new source
// here has a name longer than any std::string inline capacity, so its key
// is a real heap allocation and both staged allocations (record, then key)
// are refused as upstream refuses them.
const std::string NEW_SOURCE = "NEW_PEER_CLOCK_SOURCE_WITH_HEAP_KEY";

TEST(PeerClockAllocation, NullRecordOrKeyAllocationKeepsOldClockAndReleasesStaging) {
    for (size_t target = 1; target <= 2; ++target) {
        NetworkClock clock;
        ASSERT_TRUE(clock.try_update_source("BASE", 10, PartialNetworkTime::from_unix_ms(100'000), 0, 0, std::nullopt)
                        .is_ok());
        auto before = clock.current_time(0);
        watch(target);
        auto result = clock.try_update_source(NEW_SOURCE, 0, PartialNetworkTime::from_unix_ms(200'000), 0, 0,
                                              std::nullopt);
        auto [count, live] = finish();
        ASSERT_TRUE(result.is_err());
        EXPECT_EQ(result.error(), TelemetryError::Io("memory pressure"));
        EXPECT_EQ(count, target);
        EXPECT_EQ(live, 0) << "staged storage must be freed";
        EXPECT_EQ(clock.current_time(0), before);
        clock.remove_source("BASE");
        EXPECT_EQ(clock.current_time(0), std::nullopt);
        ASSERT_TRUE(clock.try_update_source(NEW_SOURCE, 0, PartialNetworkTime::from_unix_ms(200'000), 0, 0,
                                            std::nullopt)
                        .is_ok());
        ASSERT_TRUE(clock.current_time(0).has_value());
        EXPECT_EQ(clock.current_time(0)->unix_time_ms, std::optional<uint64_t>(200'000));
    }
}

TEST(PeerClockAllocation, KnownClockSourceRefreshNeedsNoRecordOrKeyAllocation) {
    NetworkClock clock;
    ASSERT_TRUE(
        clock.try_update_source("BASE", 10, PartialNetworkTime::from_unix_ms(100'000), 0, 0, std::nullopt).is_ok());
    watch(1);
    auto result = clock.try_update_source("BASE", 0, PartialNetworkTime::from_unix_ms(200'000), 0, 0, std::nullopt);
    auto [count, live] = finish();
    EXPECT_TRUE(result.is_ok());
    EXPECT_EQ(count, 0u);
    EXPECT_EQ(live, 0);
    ASSERT_TRUE(clock.current_time(0).has_value());
    EXPECT_EQ(clock.current_time(0)->unix_time_ms, std::optional<uint64_t>(200'000));
}

}  // namespace
#endif
