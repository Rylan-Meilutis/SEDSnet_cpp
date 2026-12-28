// src/diagnostics.rs has no upstream tests; this checks the structs' value
// semantics and the `#[repr(C)]` row layout.
#include <gtest/gtest.h>

#include <cstddef>

#include "diagnostics.hpp"

using namespace sedsnet::diagnostics;

TEST(Diagnostics, ReliablePendingRowIsReprC) {
    EXPECT_EQ(offsetof(ReliablePendingRow, packet_id), 0u);
    EXPECT_EQ(offsetof(ReliablePendingRow, last_send_ms), 8u);
    EXPECT_EQ(offsetof(ReliablePendingRow, data_type), 16u);
    EXPECT_EQ(offsetof(ReliablePendingRow, flags), 28u);
    EXPECT_EQ(offsetof(ReliablePendingRow, pending_owners), 32u);
    ReliablePendingRow row;
    EXPECT_EQ(row, ReliablePendingRow{});
}

TEST(Diagnostics, SnapshotsCompareByValue) {
    RuntimeStatsSnapshot a;
    a.queues.tx_len = 3;
    a.sides.emplace_back();
    a.sides[0].adaptive.health = "healthy";
    RuntimeStatsSnapshot b = a;
    EXPECT_EQ(a, b);
    std::string other = "healthy";
    b.sides[0].adaptive.health = other.c_str();
    EXPECT_EQ(a, b);  // `&'static str` compares by content
    b.reliable.anti_replay.duplicates = 1;
    EXPECT_NE(a, b);
}
