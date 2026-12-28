// Port of upstream src/tests/router_tests/timesync_tests.rs.
#include <gtest/gtest.h>

#include "timesync.hpp"

namespace {

using namespace sedsnet::timesync;

TEST(TimesyncTests, timesync_request_roundtrip) {
    auto pkt = build_timesync_request(7, 1234);
    ASSERT_TRUE(pkt.is_ok());
    auto decoded = decode_timesync_request(pkt.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value().seq, 7u);
    EXPECT_EQ(decoded.value().t1_ms, 1234u);
}

TEST(TimesyncTests, timesync_response_roundtrip) {
    auto pkt = build_timesync_response(9, 100, 110, 115);
    ASSERT_TRUE(pkt.is_ok());
    auto decoded = decode_timesync_response(pkt.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value().seq, 9u);
    EXPECT_EQ(decoded.value().t1_ms, 100u);
    EXPECT_EQ(decoded.value().t2_ms, 110u);
    EXPECT_EQ(decoded.value().t3_ms, 115u);
}

TEST(TimesyncTests, timesync_offset_delay_math) {
    const auto sample = compute_offset_delay(10, 20, 30, 40);
    EXPECT_EQ(sample.offset_ms, 0);
    EXPECT_EQ(sample.delay_ms, 20u);
}

}  // namespace
