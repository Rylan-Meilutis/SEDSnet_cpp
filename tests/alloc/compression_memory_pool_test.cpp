// Port of upstream tests/rust-system-test/compression_memory_pool_test.rs
// (cargo test target `compression_memory_pool_test`, required features
// std and timesync).
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "packet.hpp"
#include "wire_format.hpp"

// Upstream's LimitedAlloc: a process-wide pool. Every allocation reserves
// its requested size (at least 1 byte) in LIVE_BYTES, tracking the peak;
// while the limit is enabled, a request that would take LIVE_BYTES past
// LIMIT_BYTES is refused. Releases return the reserved size.
namespace {
std::atomic<bool> ENABLE_LIMIT{false};
std::atomic<size_t> LIMIT_BYTES{SIZE_MAX};
std::atomic<size_t> LIVE_BYTES{0};
std::atomic<size_t> PEAK_BYTES{0};

void update_peak(size_t live) {
    size_t cur = PEAK_BYTES.load(std::memory_order_relaxed);
    while (live > cur && !PEAK_BYTES.compare_exchange_weak(cur, live, std::memory_order_relaxed)) {
    }
}

bool try_reserve(size_t bytes) {
    while (true) {
        size_t live = LIVE_BYTES.load(std::memory_order_relaxed);
        size_t next = live > SIZE_MAX - bytes ? SIZE_MAX : live + bytes;
        if (ENABLE_LIMIT.load(std::memory_order_relaxed) && next > LIMIT_BYTES.load(std::memory_order_relaxed)) {
            return false;
        }
        if (LIVE_BYTES.compare_exchange_weak(live, next, std::memory_order_relaxed)) {
            update_peak(next);
            return true;
        }
    }
}

void release(size_t bytes) { LIVE_BYTES.fetch_sub(bytes, std::memory_order_relaxed); }

void enable_limit(size_t limit) {
    LIVE_BYTES.store(0, std::memory_order_relaxed);
    PEAK_BYTES.store(0, std::memory_order_relaxed);
    LIMIT_BYTES.store(limit, std::memory_order_relaxed);
    ENABLE_LIMIT.store(true, std::memory_order_relaxed);
}

void disable_limit() { ENABLE_LIMIT.store(false, std::memory_order_relaxed); }
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) { return try_reserve(size == 0 ? 1 : size); }
void sedsnet_alloc_test::on_dealloc(std::size_t size, std::size_t) { release(size == 0 ? 1 : size); }

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
namespace {

using namespace sedsnet;

Packet make_packet(std::span<const uint8_t> payload, uint64_t ts) {
    const DataEndpoint eps[] = {DataEndpoint::named("POOL_TEST_SINK")};
    auto p = Packet::make(DataType::named("POOL_TEST_DATA"), eps, "POOL_TEST", ts, SharedSlice<uint8_t>::copy_from(payload));
    if (p.is_err()) std::abort();  // "packet build failed"
    return std::move(p).value();
}

TEST(CompressionMemoryPoolTest, CompressionPathIsStableUnderLimitedMemoryPool) {
    // Unique fixture names work with either a blank or preloaded schema;
    // this test must not attempt to redefine the static SD_CARD type.
    ASSERT_TRUE(config::register_endpoint_with_description("POOL_TEST_SINK", "Compression test sink", false).is_ok());
    const DataEndpoint eps[] = {DataEndpoint::named("POOL_TEST_SINK")};
    ASSERT_TRUE(config::register_data_type_with_description(
                    "POOL_TEST_DATA", "Compression memory fixture",
                    MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps, ReliableMode::None, 50)
                    .is_ok());
    // Warm-up outside the cap to initialize one-time internals.
    {
        std::vector<uint8_t> warm_payload(128, 'W');
        auto wire = wire_format::pack_packet(make_packet(warm_payload, 0));
        ASSERT_TRUE(wire_format::unpack_packet(wire).is_ok()) << "warm-up unpack failed";
    }

    // Keep this tight enough to catch regressions, but high enough for stable test runtime.
    const size_t limit_bytes = 32 * 1024;
    bool ok = true;
    enable_limit(limit_bytes);
    for (uint64_t i = 0; i < 1200 && ok; ++i) {
        std::vector<uint8_t> payload;
        if (i % 2 == 0) {
            payload.assign(192, 'R');
        } else {
            payload.reserve(192);
            for (uint16_t j = 0; j < 192; ++j) {
                payload.push_back(static_cast<uint8_t>(32u + static_cast<uint8_t>(static_cast<uint16_t>(i) + j) % 95u));
            }
        }
        auto wire = wire_format::pack_packet(make_packet(payload, i + 1));
        auto decoded = wire_format::unpack_packet(wire);
        ok &= decoded.is_ok();  // "unpack failed"
        ok = ok && std::equal(decoded.value().payload().begin(), decoded.value().payload().end(), payload.begin(),
                              payload.end());
    }
    disable_limit();
    EXPECT_TRUE(ok);
    size_t peak = PEAK_BYTES.load(std::memory_order_relaxed);
    EXPECT_LE(peak, limit_bytes) << "allocator exceeded pool cap: peak=" << peak << " limit=" << limit_bytes;
}

}  // namespace
#endif
