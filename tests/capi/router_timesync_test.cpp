// Time sync through the C ABI (src/c_api/timesync.rs, timesync_sources.rs).
// Port of upstream src/tests/c_api_timesync_epoch.rs, plus argument checks.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>

#include "router_test_support.hpp"

#if SEDSNET_FEATURE_TIMESYNC

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

/// The C surface of steps and epochs: configure a source, set its time, step
/// it four hours back, and read the epoch, the status step fields and the age
/// of a pre-step stamp translated across the step.
TEST(CApiRouterTimesync, StationStepReportsEpochStatusAndTranslatedStampAge) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    EXPECT_EQ(seds_router_configure_timesync(router, true, 1, 10, 5'000, 1'000, 1'000), SEDS_OK);
    EXPECT_EQ(seds_router_set_timesync_step_policy(router, 0, 0), SEDS_OK);
    EXPECT_EQ(seds_router_set_local_network_datetime_millis(router, 2026, 11, 16, 20, 0, 0, 0), SEDS_OK);
    uint64_t before = 0;
    uint16_t epoch0 = UINT16_MAX;
    EXPECT_EQ(seds_router_get_network_time_ms_with_epoch(router, &before, &epoch0), SEDS_OK);
    EXPECT_EQ(epoch0, 0);

    // Inhibited, four hours are slewed: still epoch 0.
    EXPECT_EQ(seds_router_set_timesync_steps_allowed(router, false), SEDS_OK);
    EXPECT_EQ(seds_router_set_local_network_datetime_millis(router, 2026, 11, 16, 16, 0, 0, 0), SEDS_OK);
    SedsTimeSyncStatus status{};
    EXPECT_EQ(seds_router_get_timesync_status(router, &status), SEDS_OK);
    EXPECT_EQ(status.epoch, 0);
    EXPECT_EQ(status.steps, 0u);
    EXPECT_EQ(status.steps_allowed, 0);
    EXPECT_EQ(status.last_step_reason, 0);
    EXPECT_EQ(status.last_step_age_ms, UINT32_MAX);

    // Allowed: the same correction steps into epoch 1.
    EXPECT_EQ(seds_router_set_timesync_steps_allowed(router, true), SEDS_OK);
    EXPECT_EQ(seds_router_set_local_network_datetime_millis(router, 2026, 11, 16, 16, 0, 0, 0), SEDS_OK);
    EXPECT_EQ(seds_router_get_timesync_status(router, &status), SEDS_OK);
    EXPECT_EQ(status.epoch, 1);
    EXPECT_EQ(status.steps, 1u);
    EXPECT_EQ(status.steps_allowed, 1);
    EXPECT_EQ(status.last_step_reason, timesync::step_reason_code(timesync::TimeSyncStepReason::LocalSource));
    EXPECT_EQ(status.last_step_from_epoch, 0);
    EXPECT_EQ(status.last_step_to_epoch, 1);
    EXPECT_LT(std::llabs(status.last_step_delta_ms - (-4LL * 3'600'000LL)), 1'000);

    // A stamp from before the step is seconds old, not hours in the future.
    uint8_t kind = UINT8_MAX;
    int64_t age = 0;
    EXPECT_EQ(seds_router_network_stamp_age_ms(router, epoch0, before, &kind, &age), SEDS_OK);
    EXPECT_EQ(kind, 0);
    EXPECT_GE(age, 0);
    EXPECT_LT(age, 1'000);
    EXPECT_EQ(seds_router_network_stamp_age_ms(router, 2, before, &kind, &age), SEDS_OK);
    EXPECT_EQ(kind, 1) << "newer epoch";
    EXPECT_NE(seds_router_network_stamp_age_ms(nullptr, 0, 0, &kind, &age), SEDS_OK);

    // The validity-window check.
    bool fresh = false;
    EXPECT_EQ(seds_router_network_stamp_fresh(router, epoch0, before, 5'000, 1'000, &fresh), SEDS_OK);
    EXPECT_TRUE(fresh);
    EXPECT_EQ(seds_router_network_stamp_fresh(router, epoch0, before - 6'000, 5'000, 1'000, &fresh), SEDS_OK);
    EXPECT_FALSE(fresh);
    EXPECT_EQ(seds_router_network_stamp_fresh(router, 2, before, 5'000, 1'000, &fresh), SEDS_OK);
    EXPECT_TRUE(fresh);
    EXPECT_NE(seds_router_network_stamp_fresh(router, 0, 0, 0, 0, nullptr), SEDS_OK);

    // A persisted epoch raises the clock's epoch, never lowers it.
    uint16_t epoch = 0;
    EXPECT_EQ(seds_router_raise_time_epoch(router, 5, &epoch), SEDS_OK);
    EXPECT_EQ(epoch, 5);
    EXPECT_EQ(seds_router_raise_time_epoch(router, 3, nullptr), SEDS_OK);
    EXPECT_EQ(seds_router_get_timesync_status(router, &status), SEDS_OK);
    EXPECT_EQ(status.epoch, 5);
    EXPECT_EQ(status.last_step_reason, timesync::step_reason_code(timesync::TimeSyncStepReason::Raised));
    seds_router_free(router);
}

TEST(CApiRouterTimesync, ConfigureAndSourcesValidateArguments) {
    const int32_t bad = status(TelemetryError::BadArg());
    EXPECT_EQ(seds_router_configure_timesync(nullptr, true, 0, 0, 0, 0, 0), bad);
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    EXPECT_EQ(seds_router_configure_timesync(router, true, 3, 0, 0, 0, 0), bad);
    EXPECT_EQ(seds_router_configure_timesync_ex(router, true, 9, 0, 0, 0, 0, true, 0, 0, 0), bad);
    // Disabled ignores the role.
    EXPECT_EQ(seds_router_configure_timesync(router, false, 9, 0, 0, 0, 0), SEDS_OK);
    SedsTimeSyncStatus st{};
    EXPECT_EQ(seds_router_get_timesync_status(router, &st), status(TelemetryError::Io("time sync not configured")));
    EXPECT_EQ(seds_router_set_timesync_step_policy(router, 10, 0),
              status(TelemetryError::Io("time sync not configured")));
    EXPECT_EQ(seds_router_configure_timesync_ex(router, true, 1, 5, 5'000, 1'000, 1'000, true, 50'000, 1'000, 20),
              SEDS_OK);
    EXPECT_EQ(seds_router_update_network_time_source(router, "gps", 0, 1, true, 2026, true, 1, true, 2, false, 0,
                                                     false, 0, false, 0, false, 0, false, 0),
              bad);
    EXPECT_EQ(seds_router_update_network_time_source(router, nullptr, 3, 1, true, 2026, true, 1, true, 2, false, 0,
                                                     false, 0, false, 0, false, 0, false, 0),
              bad);
    EXPECT_EQ(seds_router_update_network_time_source(router, "gps", 3, 1, true, 2026, true, 1, true, 2, true, 3, true,
                                                     4, true, 5, false, 0, true, 60'000),
              SEDS_OK);
    EXPECT_EQ(seds_router_clear_network_time_source(router, nullptr, 3), bad);
    EXPECT_EQ(seds_router_clear_network_time_source(router, "gps", 3), SEDS_OK);
    EXPECT_EQ(seds_router_clear_local_network_time(router), SEDS_OK);
    EXPECT_EQ(seds_router_get_network_time_ms(router, nullptr), bad);
    EXPECT_EQ(seds_router_get_network_time(router, nullptr), bad);
    EXPECT_EQ(seds_router_note_frame_sent(router, 0, nullptr, 1, 0), bad);
    EXPECT_EQ(seds_router_receive_packed_from_side_at(router, 0, nullptr, 1, 0), bad);
    seds_router_free(router);
}

}  // namespace

#endif  // SEDSNET_FEATURE_TIMESYNC
