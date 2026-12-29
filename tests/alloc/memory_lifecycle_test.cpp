// Port of upstream tests/rust-system-test/memory_lifecycle_test.rs (cargo
// test target `memory_lifecycle_test`, required feature std).
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "alloc_support.hpp"
#include "config.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// Upstream's TrackingAllocator: process-wide counts of live allocations and
// live requested bytes (at least 1 per allocation), with the peak bytes.
namespace {
std::atomic<size_t> LIVE_ALLOCATIONS{0};
std::atomic<size_t> LIVE_BYTES{0};
std::atomic<size_t> PEAK_BYTES{0};

void update_peak(size_t live) {
    size_t peak = PEAK_BYTES.load(std::memory_order_relaxed);
    while (live > peak && !PEAK_BYTES.compare_exchange_weak(peak, live, std::memory_order_relaxed)) {
    }
}
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    size_t requested = size == 0 ? 1 : size;
    LIVE_ALLOCATIONS.fetch_add(1, std::memory_order_relaxed);
    size_t live = LIVE_BYTES.fetch_add(requested, std::memory_order_relaxed) + requested;
    update_peak(live);
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t size, std::size_t) {
    LIVE_ALLOCATIONS.fetch_sub(1, std::memory_order_relaxed);
    LIVE_BYTES.fetch_sub(size == 0 ? 1 : size, std::memory_order_relaxed);
}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using config::RuntimeMemoryConfig;

struct HeapSnapshot {
    size_t allocations = 0;
    size_t bytes = 0;
    bool operator==(const HeapSnapshot&) const = default;
};

HeapSnapshot heap_snapshot() {
    return HeapSnapshot{LIVE_ALLOCATIONS.load(std::memory_order_relaxed), LIVE_BYTES.load(std::memory_order_relaxed)};
}

constexpr std::string_view LIFECYCLE_SCHEMA = R"({
    "endpoints": [{
        "rust": "MemoryLifecycleEndpoint",
        "name": "MEMORY_LIFECYCLE_ENDPOINT",
        "description": "temporary allocator lifecycle endpoint"
    }],
    "types": [{
        "rust": "MemoryLifecycleType",
        "name": "MEMORY_LIFECYCLE_TYPE",
        "description": "temporary allocator lifecycle type",
        "class": "Data",
        "element": {"kind": "Dynamic", "data_type": "Binary"},
        "endpoints": ["MemoryLifecycleEndpoint"],
        "reliable": "Off"
    }]
})";

constexpr std::string_view INVALID_LIFECYCLE_SCHEMA = R"({
    "endpoints": [{
        "rust": "MemoryFailedEndpoint",
        "name": "MEMORY_FAILED_ENDPOINT",
        "description": "must be reclaimed during rollback"
    }],
    "types": [{
        "rust": "MemoryFailedType",
        "name": "MEMORY_FAILED_TYPE",
        "class": "InvalidClass",
        "element": {"kind": "Dynamic", "data_type": "Binary"},
        "endpoints": ["MemoryFailedEndpoint"],
        "reliable": "Off"
    }]
})";

std::span<const uint8_t> bytes(std::string_view s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

void register_lifecycle_schema() {
    ASSERT_TRUE(config::register_schema_json_bytes_with_budget(bytes(LIFECYCLE_SCHEMA), 256 * 1024).is_ok());
}

void remove_lifecycle_schema() {
    auto ty = config::remove_data_type_by_name("MEMORY_LIFECYCLE_TYPE");
    ASSERT_TRUE(ty.is_ok() && ty.value());
    auto ep = config::remove_endpoint_by_name("MEMORY_LIFECYCLE_ENDPOINT");
    ASSERT_TRUE(ep.is_ok() && ep.value());
}

void exercise_failed_schema_rollbacks() {
    for (int i = 0; i < 16; ++i) {
        ASSERT_TRUE(config::register_schema_json_bytes_with_budget(bytes(INVALID_LIFECYCLE_SCHEMA), 256 * 1024).is_err());
        ASSERT_TRUE(config::register_schema_json_bytes_with_budget(bytes(LIFECYCLE_SCHEMA), 1).is_err())
            << "a schema larger than the retained-memory budget must be rejected";
    }
}

ArcFn<Result<void>(std::span<const uint8_t>)> ok_side() {
    return ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); });
}

void exercise_router_and_relay_lifecycle() {
    auto memory = RuntimeMemoryConfig::make(16 * 1024, 8, 256, 1.5);
    ASSERT_TRUE(memory.is_ok());
    const DataType data_type = DataType::TELEMETRY_ERROR;
    const DataEndpoint eps[] = {DataEndpoint::TELEMETRY_ERROR};
    auto payload = SharedSlice<uint8_t>::copy_from(bytes("bounded-memory-lifecycle"));
    auto packet = [&](uint64_t timestamp) {
        auto p = Packet::make(data_type, eps, "MEMORY_TEST", timestamp, payload);
        if (p.is_err()) std::abort();
        return std::move(p).value();
    };

    {
        auto cfg = router::RouterConfig().with_memory_config(memory.value());
        ASSERT_TRUE(cfg.is_ok());
        auto router = router::Router::make(cfg.value());
        auto router_side = router->add_side_packed("reused-link", ok_side());
        for (uint64_t timestamp = 0; timestamp < 48; ++timestamp) {
            ASSERT_TRUE(router->rx_queue_from_side(packet(timestamp), router_side).is_ok());
        }
        router->clear_queues();
        ASSERT_TRUE(router->remove_side(router_side).is_ok());
        for (int i = 0; i < 64; ++i) {
            auto side = router->add_side_packed("reused-link", ok_side());
            ASSERT_TRUE(router->remove_side(side).is_ok());
        }
    }

    {
        auto cfg = relay::RelayConfig().with_memory_config(memory.value());
        ASSERT_TRUE(cfg.is_ok());
        relay::Relay relay(cfg.value(), router::make_fn_clock([] { return uint64_t{0}; }));
        auto relay_side = relay.add_side_packed("reused-link", ok_side());
        for (uint64_t timestamp = 0; timestamp < 48; ++timestamp) {
            ASSERT_TRUE(relay.rx_from_side(relay_side, packet(timestamp)).is_ok());
        }
        relay.clear_queues();
        ASSERT_TRUE(relay.remove_side(relay_side).is_ok());
        for (int i = 0; i < 64; ++i) {
            auto side = relay.add_side_packed("reused-link", ok_side());
            ASSERT_TRUE(relay.remove_side(side).is_ok());
        }
    }

    for (uint64_t timestamp = 0; timestamp < 64; ++timestamp) {
        auto packed = wire_format::pack_packet(packet(timestamp));
        auto unpacked = wire_format::unpack_packet(packed);
        ASSERT_TRUE(unpacked.is_ok());
        ASSERT_TRUE(std::equal(unpacked.value().payload().begin(), unpacked.value().payload().end(), payload.begin(),
                               payload.end()));
    }
}

void exercise_full_lifecycle() {
    exercise_failed_schema_rollbacks();
    register_lifecycle_schema();
    exercise_router_and_relay_lifecycle();
    remove_lifecycle_schema();
}

TEST(MemoryLifecycleTest, RepeatedRuntimeChurnReturnsAllTemporaryAllocations) {
    // Initialize process-wide schema and any one-time library state before the
    // baseline. Warm-up also lets reusable global registry vectors reach their
    // steady-state capacity; that capacity belongs to the registry, not a leak.
    for (int i = 0; i < 3; ++i) {
        exercise_full_lifecycle();
        ASSERT_FALSE(HasFatalFailure());
    }

    auto baseline = heap_snapshot();
    PEAK_BYTES.store(baseline.bytes, std::memory_order_relaxed);

    for (int cycle = 0; cycle < 64; ++cycle) {
        exercise_full_lifecycle();
        ASSERT_FALSE(HasFatalFailure());
        auto now = heap_snapshot();
        ASSERT_TRUE(now == baseline) << "temporary allocations remained live after lifecycle cycle " << cycle
                                     << ": allocations " << now.allocations << " vs " << baseline.allocations
                                     << ", bytes " << now.bytes << " vs " << baseline.bytes;
    }

    size_t peak = PEAK_BYTES.load(std::memory_order_relaxed);
    EXPECT_LE(peak > baseline.bytes ? peak - baseline.bytes : 0, 256u * 1024u)
        << "lifecycle transient heap use exceeded the embedded-oriented bound: baseline=" << baseline.bytes
        << " peak=" << peak;
}

}  // namespace
#endif
