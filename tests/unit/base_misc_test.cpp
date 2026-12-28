// Tests for const_parse.rs, memory_admission.rs, shared_bytes.rs, lock.rs
// and peer_record.rs behaviour.
#include <gtest/gtest.h>

#include "const_parse.hpp"
#include "lock.hpp"
#include "memory_admission.hpp"
#include "peer_record.hpp"
#include "sedsnet.h"
#include "shared_bytes.hpp"

using namespace sedsnet;

TEST(ConstParse, ParsesLikeUpstream) {
    static_assert(parse_usize("1024") == 1024);
    static_assert(parse_u8("255") == 255);
    static_assert(parse_f64("3.2") == 3.2);
    static_assert(parse_f64("-0.5") == -0.5);
    constexpr u128 big = parse_u128("340282366920938463463374607431768211455");
    static_assert(big.lo == UINT64_MAX && big.hi == UINT64_MAX);
    constexpr u128 mid = parse_u128("18446744073709551616");
    static_assert(mid.lo == 0 && mid.hi == 1);
    EXPECT_EQ(parse_strings("x"), "x");
}

namespace {
size_t g_calls = 0;
bool g_allow = true;
bool probe(size_t, size_t) {
    ++g_calls;
    return g_allow;
}
uint32_t g_last_work = 99;
bool probe_v2(size_t, size_t, uint32_t work) {
    g_last_work = work;
    return g_allow;
}
}  // namespace

TEST(MemoryAdmission, ProbesGateWorkAndCountRejections) {
    EXPECT_TRUE(memory_admission::check(1, 1).is_ok());
    seds_set_memory_admission_probe(&probe);
    EXPECT_TRUE(memory_admission::has_probe());
    EXPECT_FALSE(memory_admission::supports_work_kinds());
    g_allow = false;
    size_t rejected = seds_memory_admission_rejected();
    auto r = memory_admission::check(10, 10);
    ASSERT_TRUE(r.is_err());
    EXPECT_EQ(r.error(), TelemetryError::Io("memory pressure"));
    EXPECT_EQ(seds_memory_admission_rejected(), rejected + 1);
    EXPECT_TRUE(memory_admission::allow_drain(Result<void>(r.error())).is_ok());
    seds_set_memory_admission_probe_v2(&probe_v2);
    EXPECT_TRUE(memory_admission::supports_work_kinds());
    g_allow = true;
    EXPECT_TRUE(memory_admission::check_cached_transit(10).is_ok());
    EXPECT_EQ(g_last_work, SEDS_MEMORY_WORK_CACHED_TRANSIT);
    EXPECT_TRUE(memory_admission::check_small_protected_decode(10).is_ok());
    EXPECT_EQ(g_last_work, SEDS_MEMORY_WORK_SMALL_PROTECTED);
    seds_set_memory_admission_probe_v2(nullptr);
    EXPECT_FALSE(memory_admission::has_probe());
}

TEST(SharedBytes, EqualityAndOwnership) {
    using shared_bytes::convert;
    SharedBytes a = convert<SharedBytes>(SharedSlice<uint8_t>::copy_from({1, 2, 3}));
    SharedBytes b = a;
    SharedBytes c = convert<SharedBytes>(SharedSlice<uint8_t>::copy_from({1, 2, 3}));
    EXPECT_TRUE(shared_bytes::same_owner(a, b));
    EXPECT_FALSE(shared_bytes::same_owner(a, c));
    EXPECT_TRUE(shared_bytes::equal_bytes(a, c).value());
    std::vector<uint8_t> big(100, 7);
    EXPECT_FALSE(shared_bytes::equal_bytes(a, SharedBytes::from_vector(big)).value());
    EXPECT_EQ(SharedStr("abc"), "abc");
}

TEST(Lock, RouterMutexGuardsValue) {
    lock::RouterMutex<int> m(5);
    {
        auto g = m.lock();
        *g += 1;
    }
    EXPECT_EQ(*m.lock(), 6);
#if SEDSNET_FEATURE_STD
    EXPECT_TRUE(m.try_lock().has_value());
#endif
}

TEST(PeerRecord, CloneAndAllocationEstimate) {
    peer_record::PeerMap<int> map;
    map.emplace("a", std::make_unique<int>(3));
    auto cloned = peer_record::try_clone_map(map);
    ASSERT_TRUE(cloned.is_ok());
    EXPECT_EQ(*cloned.value().at("a"), 3);
    EXPECT_EQ(peer_record::allocation_bytes<uint64_t>(), 8 + sizeof(void*) + 4 * sizeof(size_t));
}

#include "config/tuning.hpp"

TEST(Tuning, BatchFieldsOnlyTakeEffectWithBatchDelta) {
    auto saved = config::runtime_tuning_config();
    auto cfg = saved;
    cfg.batch_max_delay_ms = 50;
    cfg.batch_bypass_priority = 7;
    cfg.batch_max_bytes = 99;
    cfg.batch_zstd_min_items = 3;
    ASSERT_TRUE(config::set_runtime_tuning_config(cfg).is_ok());
    auto read = config::runtime_tuning_config();
#if SEDSNET_FEATURE_BATCH_DELTA
    EXPECT_EQ(read.batch_max_delay_ms, 50u);
    EXPECT_EQ(read.batch_max_bytes, 99u);
#else
    // Upstream 6b8f12a: accepted, ignored, read back as the build defaults.
    EXPECT_EQ(read.batch_max_delay_ms, config::BATCH_MAX_DELAY_MS);
    EXPECT_EQ(read.batch_bypass_priority, config::BATCH_BYPASS_PRIORITY);
    EXPECT_EQ(read.batch_max_bytes, config::BATCH_MAX_BYTES);
    EXPECT_EQ(read.batch_zstd_min_items, config::BATCH_ZSTD_MIN_ITEMS);
#endif
    ASSERT_TRUE(config::set_runtime_tuning_config(saved).is_ok());
}
