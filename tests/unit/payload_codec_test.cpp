// Port of upstream src/payload_codec.rs (its tests module).
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "payload_codec.hpp"

using sedsnet::payload_codec::Ledger;

TEST(PayloadCodec, AllPeersUnknownAndIncarnationLeases) {
    Ledger l;
    EXPECT_FALSE(l.allowed(1));
    l.observe(1, 1, 100);
    ASSERT_TRUE(l.learn(1, "ONE", 10, 1, true, 2, 100).is_ok());
    EXPECT_TRUE(l.allowed(2));
    ASSERT_TRUE(l.learn(2, "TWO", 20, 1, false, 3, 100).is_ok());
    EXPECT_FALSE(l.allowed(3));
    ASSERT_TRUE(l.learn(2, "TWO", 20, 1, true, 4, 100).is_ok());
    EXPECT_FALSE(l.allowed(4));
    ASSERT_TRUE(l.learn(2, "TWO", 20, 2, true, 5, 100).is_ok());
    EXPECT_TRUE(l.allowed(5));
    EXPECT_FALSE(l.allowed(106));
    l.observe(1, 107, 100);
    EXPECT_FALSE(l.allowed(107));
}

TEST(PayloadCodec, UnknownIngressRevokesWithoutAllocating) {
    Ledger l;
    ASSERT_TRUE(l.learn(1, "ONE", 1, 1, true, 1, 100).is_ok());
    size_t capacity = l.heap_bytes();
    l.observe(9, 2, 100);
    EXPECT_FALSE(l.allowed(2));
    EXPECT_EQ(l.heap_bytes(), capacity);
    ASSERT_TRUE(l.learn(9, "NINE", 9, 1, true, 3, 100).is_ok());
    EXPECT_TRUE(l.allowed(3));
    l.revoke_if_unsupported(9, false, 4, 100);
    EXPECT_FALSE(l.allowed(4));
}

TEST(PayloadCodec, LiveDataRenewsTrustWithoutSchemaRefresh) {
    Ledger l;
    ASSERT_TRUE(l.learn(10, "TEN", 99, 1, true, 1, 100).is_ok());
    uint64_t generation = l.generation();
    for (uint64_t now = 2; now < 500; ++now) {
        l.observe(10, now, 100);
        ASSERT_TRUE(l.allowed(now));
        ASSERT_EQ(l.generation(), generation);
    }
    l.expire(600, 100);
    EXPECT_FALSE(l.allowed(600));
}

TEST(PayloadCodec, CollidingNumericIdsNeverAliasDistinctNames) {
    Ledger l;
    ASSERT_TRUE(l.learn(7, "FIRST", 1, 1, false, 1, 100).is_ok());
    ASSERT_TRUE(l.learn(7, "SECOND", 2, 1, true, 2, 100).is_ok());
    EXPECT_EQ(l.peers().size(), 2u);
    EXPECT_FALSE(l.allowed(2));
    l.observe(7, 3, 100);
    EXPECT_FALSE(l.allowed(3));
}

TEST(PayloadCodec, RepeatedUnchangedSummaryDoesNotInvalidateTx) {
    Ledger l;
    ASSERT_TRUE(l.learn(1, "ONE", 1, 1, true, 0, 100).is_ok());
    uint64_t generation = l.generation();
    for (uint64_t now = 1; now < 500; ++now) {
        ASSERT_TRUE(l.learn(1, "ONE", 1, 1, true, now, 100).is_ok());
        ASSERT_EQ(l.generation(), generation);
        ASSERT_TRUE(l.allowed(now));
    }
}

TEST(PayloadCodec, BudgetEvictionCannotForgetALiveLegacyReceiverIntoCodecPermission) {
    Ledger ledger;
    ASSERT_TRUE(ledger.learn(1, "LEGACY", 1, 1, false, 50, 100).is_ok());
    ASSERT_TRUE(ledger.learn(2, "CAPABLE", 2, 1, true, 1, 100).is_ok());
    EXPECT_TRUE(ledger.evict_for_budget(100));
    EXPECT_EQ(ledger.heap_bytes(), 0u);
    ASSERT_TRUE(ledger.learn(3, "NEW_CAPABLE", 3, 1, true, 80, 100).is_ok());
    EXPECT_FALSE(ledger.allowed(149));
    ledger.expire(151, 100);
    EXPECT_TRUE(ledger.allowed(151));
    ledger.observe(1, 152, 100);
    EXPECT_FALSE(ledger.allowed(152));
    EXPECT_FALSE(ledger.allowed(200));
}

TEST(PayloadCodec, HeapBytesUseUpstreamPeerLayout) {
    Ledger l;
    ASSERT_TRUE(l.learn(1, "ONE", 1, 1, true, 1, 100).is_ok());
    // Vec grows to 4 peers; "ONE" costs round_up(3 + 2 words, word).
    size_t w = sizeof(size_t);
    size_t name = (3 + 2 * w + w - 1) / w * w;
    EXPECT_EQ(l.heap_bytes(), 4 * Ledger::PEER_BYTES + name);
}

#if SEDSNET_FEATURE_STD
// Upstream: #[ignore = "explicit bounded microbenchmark"].
TEST(PayloadCodec, DISABLED_CodecLedgerProfile) {
    for (uint32_t count : {16u, 64u, 256u}) {
        Ledger ledger;
        auto began = std::chrono::steady_clock::now();
        size_t peak = 0;
        for (uint32_t index = 1; index <= count; ++index) {
            size_t before = ledger.heap_bytes();
            char name[16];
            std::snprintf(name, sizeof(name), "PEER_%04u", index);
            ASSERT_TRUE(ledger.learn(index, name, index, 1, true, 1, 100000).is_ok());
            // Conservative allocator peak bound includes overlapping old/new Vec.
            peak = std::max(peak, before + ledger.heap_bytes());
        }
        auto ns = [](auto since) {
            return static_cast<long long>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count());
        };
        long long insert = ns(began);
        began = std::chrono::steady_clock::now();
        uint64_t generation = ledger.generation();
        for (uint32_t index = 0; index < 10000; ++index) ledger.observe(index % count + 1, 2, 100000);
        long long observe = ns(began);
        EXPECT_EQ(generation, ledger.generation());
        began = std::chrono::steady_clock::now();
        const Ledger* volatile black_box = &ledger;
        for (int i = 0; i < 100000; ++i) ASSERT_TRUE(black_box->allowed(2));
        long long tx = ns(began);
        std::printf("codec_ledger peers=%u heap_bytes=%zu peak_upper_bytes=%zu insert_ns=%lld observe_10k_ns=%lld "
                    "tx_100k_ns=%lld\n",
                    count, ledger.heap_bytes(), peak, insert, observe, tx);
    }
}
#endif
