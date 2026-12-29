// Port of upstream src/timesync/slew_absolute_target_tests.rs (the
// router-driven test; the clock-only tests of that file are in
// tests/unit/timesync_test.cpp).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>

#include "router.hpp"
#include "timesync.hpp"
#include "timesync/protocol.hpp"

#if SEDSNET_FEATURE_TIMESYNC

namespace {

using sedsnet::router::make_fn_clock;
using sedsnet::router::Router;
using sedsnet::router::RouterConfig;
using sedsnet::timesync::build_timesync_announce_with_sender;
using sedsnet::timesync::TimeSyncConfig;
using sedsnet::timesync::TimeSyncRole;

TEST(TimesyncSlewAbsoluteTarget, RemoteSourceProjectionSurvivesEmbeddedPollingAndSourceUpdates) {
    constexpr uint64_t EPOCH = 1'767'225'600'000ULL;
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto clock = now;
    TimeSyncConfig ts;
    ts.role = TimeSyncRole::Consumer;
    ts.priority = 50;
    ts.source_timeout_ms = 10'000;
    ts.consumer_promotion_enabled = false;
    auto router = Router::new_with_clock(RouterConfig().with_timesync(ts), make_fn_clock([clock]() -> uint64_t {
                                             return clock->load(std::memory_order_seq_cst);
                                         }));
    for (uint64_t elapsed_ms = 0; elapsed_ms <= 20'000; elapsed_ms += 10) {
        now->store(elapsed_ms, std::memory_order_seq_cst);
        if (elapsed_ms % 5'000 == 0) {
            // Exercise a replacement leader as well as repeated updates.
            const char* source = elapsed_ms < 10'000 ? "SOURCE_A" : "SOURCE_B";
            uint64_t priority = elapsed_ms < 10'000 ? 2 : 1;
            auto announce = build_timesync_announce_with_sender(source, priority, EPOCH + elapsed_ms);
            ASSERT_TRUE(announce.is_ok());
            ASSERT_TRUE(router->rx(announce.value()).is_ok());
        }
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(router->poll_timesync().is_ok());
            ASSERT_EQ(router->network_time_ms(), std::optional<uint64_t>(EPOCH + elapsed_ms)) << elapsed_ms;
        }
    }
}

}  // namespace

#endif  // SEDSNET_FEATURE_TIMESYNC
