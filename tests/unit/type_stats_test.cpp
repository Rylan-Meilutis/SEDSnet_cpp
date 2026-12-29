// Port of upstream src/type_stats.rs (its #[cfg(test)] tests).
#include <gtest/gtest.h>

#include "type_stats.hpp"

using namespace sedsnet::type_stats;

namespace {
uint64_t sat(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }
}  // namespace

TEST(TypeStats, DirectionalSizeAndFullWidth) {
    EXPECT_LE(sizeof(TypeRuntimeStatsInner), 48u);
    TypeRuntimeStatsInner a;
    a.tx(UINT64_MAX, false, 0);
    a.tx(1, true, 0);
    EXPECT_EQ(a.direction(), TypeRuntimeStatsInner::Direction::Tx);
    EXPECT_EQ(a.counters().tx_bytes, UINT64_MAX);
    a.rx(7, true);
    EXPECT_EQ(a.counters().tx_bytes, UINT64_MAX);
    EXPECT_EQ(a.counters().rx_bytes, 7u);
    EXPECT_NE(a.extra(), nullptr);
}

TEST(TypeStats, MatchesFullModelForMixedRetriesFailuresAndSaturation) {
    TypeRuntimeStatsInner a;
    Counters b;
    uint64_t seed = 53;
    for (int i = 0; i < 10000; ++i) {
        seed = seed * 6364136223846793005ull + 1;
        uint64_t bytes = i % 97 == 0 ? UINT64_MAX : seed % 4097;
        bool relayed = (seed & 8) != 0;
        uint64_t retries = seed % 5;
        switch (seed % 5) {
            case 0:
            case 1:
                a.tx(bytes, relayed, retries);
                b.tx_packets = sat(b.tx_packets, 1);
                b.tx_bytes = sat(b.tx_bytes, bytes);
                b.tx_retries = sat(b.tx_retries, retries);
                if (relayed) {
                    b.relayed_tx_packets = sat(b.relayed_tx_packets, 1);
                    b.relayed_tx_bytes = sat(b.relayed_tx_bytes, bytes);
                }
                break;
            case 2:
            case 3:
                a.rx(bytes, relayed);
                b.rx_packets = sat(b.rx_packets, 1);
                b.rx_bytes = sat(b.rx_bytes, bytes);
                if (relayed) {
                    b.relayed_rx_packets = sat(b.relayed_rx_packets, 1);
                    b.relayed_rx_bytes = sat(b.relayed_rx_bytes, bytes);
                }
                break;
            default:
                a.failure(retries);
                b.handler_failures = sat(b.handler_failures, 1);
                b.tx_retries = sat(b.tx_retries, retries);
        }
        ASSERT_EQ(a.counters(), b);
    }
}

TEST(TypeStats, DirectionalUpdatesDoNotAllocateAndPromotionIsReused) {
    for (bool transmit : {true, false}) {
        TypeRuntimeStatsInner stats;
        for (int i = 0; i < 1000; ++i) {
            if (transmit) {
                stats.tx(42, true, 0);
            } else {
                stats.rx(42, true);
            }
        }
        EXPECT_EQ(stats.heap_bytes(), 0u);
        EXPECT_EQ(stats.extra(), nullptr);
        stats.failure(3);
        const auto* address = stats.extra();
        EXPECT_EQ(stats.heap_bytes(), 48u);
        for (int i = 0; i < 1000; ++i) {
            stats.tx(1, false, 2);
            stats.rx(1, false);
            stats.failure(1);
        }
        EXPECT_EQ(stats.extra(), address);
        EXPECT_EQ(stats.counters().handler_failures, 1001u);
    }
}

TEST(TypeStats, FailureBeforeFirstPacketPreservesDirectionAndTotals) {
    for (bool transmit : {true, false}) {
        TypeRuntimeStatsInner stats;
        stats.failure(7);
        EXPECT_EQ(stats.counters().handler_failures, 1u);
        if (transmit) {
            stats.tx(42, true, 0);
            stats.rx(13, false);
        } else {
            stats.rx(13, false);
            stats.tx(42, true, 0);
        }
        Counters expected;
        expected.tx_packets = 1;
        expected.tx_bytes = 42;
        expected.rx_packets = 1;
        expected.rx_bytes = 13;
        expected.relayed_tx_packets = 1;
        expected.relayed_tx_bytes = 42;
        expected.tx_retries = 7;
        expected.handler_failures = 1;
        EXPECT_EQ(stats.counters(), expected);
    }
}
