// Port of upstream src/tests/c_api_timesync_epoch.rs: the C surface of steps
// and epochs. It exercises the C ABI declared in C-Headers/sedsnet.h over the
// time sync router code; it links once src/c_api/*.cpp is ported.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>

#include "sedsnet.h"
#include "timesync.hpp"

namespace {

int64_t abs_diff_i64(int64_t a, int64_t b) { return a > b ? a - b : b - a; }

/// Configure a source, set its time, step it four hours back, and read the
/// epoch, the status step fields and the age of a pre-step stamp translated
/// across the step.
TEST(TimesyncCApiEpoch, c_station_step_reports_epoch_status_and_translated_stamp_age) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    ASSERT_EQ(seds_router_configure_timesync(router, true, 1, 10, 5'000, 1'000, 1'000), SEDS_OK);
    ASSERT_EQ(seds_router_set_timesync_step_policy(router, 0, 0), SEDS_OK);
    ASSERT_EQ(seds_router_set_local_network_datetime_millis(router, 2026, 11, 16, 20, 0, 0, 0), SEDS_OK);
    uint64_t before = 0;
    uint16_t epoch0 = UINT16_MAX;
    ASSERT_EQ(seds_router_get_network_time_ms_with_epoch(router, &before, &epoch0), SEDS_OK);
    EXPECT_EQ(epoch0, 0);

    // Inhibited, four hours are slewed: still epoch 0.
    ASSERT_EQ(seds_router_set_timesync_steps_allowed(router, false), SEDS_OK);
    ASSERT_EQ(seds_router_set_local_network_datetime_millis(router, 2026, 11, 16, 16, 0, 0, 0), SEDS_OK);
    SedsTimeSyncStatus status{};
    ASSERT_EQ(seds_router_get_timesync_status(router, &status), SEDS_OK);
    EXPECT_EQ(status.epoch, 0);
    EXPECT_EQ(status.steps, 0u);
    EXPECT_EQ(status.steps_allowed, 0);
    EXPECT_EQ(status.last_step_reason, 0);
    EXPECT_EQ(status.last_step_age_ms, UINT32_MAX);

    // Allowed: the same correction steps into epoch 1.
    ASSERT_EQ(seds_router_set_timesync_steps_allowed(router, true), SEDS_OK);
    ASSERT_EQ(seds_router_set_local_network_datetime_millis(router, 2026, 11, 16, 16, 0, 0, 0), SEDS_OK);
    ASSERT_EQ(seds_router_get_timesync_status(router, &status), SEDS_OK);
    EXPECT_EQ(status.epoch, 1);
    EXPECT_EQ(status.steps, 1u);
    EXPECT_EQ(status.steps_allowed, 1);
    EXPECT_EQ(status.last_step_reason,
              sedsnet::timesync::step_reason_code(sedsnet::timesync::TimeSyncStepReason::LocalSource));
    EXPECT_EQ(status.last_step_from_epoch, 0);
    EXPECT_EQ(status.last_step_to_epoch, 1);
    EXPECT_LT(abs_diff_i64(status.last_step_delta_ms, -4 * 3'600'000), 1'000) << status.last_step_delta_ms;

    // A stamp from before the step is seconds old, not hours in the future.
    uint8_t kind = UINT8_MAX;
    int64_t age = 0;
    ASSERT_EQ(seds_router_network_stamp_age_ms(router, epoch0, before, &kind, &age), SEDS_OK);
    EXPECT_EQ(kind, 0);
    EXPECT_TRUE(age >= 0 && age < 1'000) << "age " << age;
    ASSERT_EQ(seds_router_network_stamp_age_ms(router, 2, before, &kind, &age), SEDS_OK);
    EXPECT_EQ(kind, 1) << "newer epoch";
    EXPECT_NE(seds_router_network_stamp_age_ms(nullptr, 0, 0, &kind, &age), SEDS_OK);

    // The validity-window check: the pre-step stamp is fresh within 5 s; a 6 s
    // old one is not; a newer epoch passes while just heard of.
    bool fresh = false;
    ASSERT_EQ(seds_router_network_stamp_fresh(router, epoch0, before, 5'000, 1'000, &fresh), SEDS_OK);
    EXPECT_TRUE(fresh);
    ASSERT_EQ(seds_router_network_stamp_fresh(router, epoch0, before - 6'000, 5'000, 1'000, &fresh), SEDS_OK);
    EXPECT_FALSE(fresh);
    ASSERT_EQ(seds_router_network_stamp_fresh(router, 2, before, 5'000, 1'000, &fresh), SEDS_OK);
    EXPECT_TRUE(fresh);
    EXPECT_NE(seds_router_network_stamp_fresh(router, 0, 0, 0, 0, nullptr), SEDS_OK);

    // A persisted epoch raises the clock's epoch, never lowers it.
    uint16_t epoch = 0;
    ASSERT_EQ(seds_router_raise_time_epoch(router, 5, &epoch), SEDS_OK);
    EXPECT_EQ(epoch, 5);
    ASSERT_EQ(seds_router_raise_time_epoch(router, 3, nullptr), SEDS_OK);
    ASSERT_EQ(seds_router_get_timesync_status(router, &status), SEDS_OK);
    EXPECT_EQ(status.epoch, 5);
    EXPECT_EQ(status.last_step_reason,
              sedsnet::timesync::step_reason_code(sedsnet::timesync::TimeSyncStepReason::Raised));
    seds_router_free(router);
}

}  // namespace
