// Port of upstream tests/frozen_shape_allocations.rs.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "alloc_support.hpp"
#include "packet.hpp"
#include "wire_format.hpp"

// Upstream's allocator counts `alloc`, `alloc_zeroed` and `realloc` while
// this thread's TRACK flag is set.
namespace {
thread_local bool TRACK = false;
thread_local size_t ALLOCATIONS = 0;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t, std::size_t) {
    if (TRACK) ++ALLOCATIONS;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if !SEDSNET_FEATURE_STD
// Upstream's file has no feature gate. An embedded (no_std) build of it
// needs the application's lock hooks, which a firmware provides; these are
// the no-op hooks upstream's single-threaded no_std tests define.
extern "C" void telemetry_lock(void) {}
extern "C" void telemetry_unlock(void) {}
#endif

namespace {

using namespace sedsnet;

TEST(FrozenShapeAllocations, UnknownTypeWithFrozenWireShapeValidatesWithoutFallbackAllocations) {
    // A self-describing frame (SEDSnet 10 layout: an unstamped origin field
    // before the payload) for a type absent from this node's registry.
    // Its frozen UInt8[8] shape must work while runtime schema is incomplete.
    static const uint8_t WIRE[] = {
        44, 129, 128, 252, 255, 7, 133, 184, 224, 176, 2, 202, 1, 12, 3, 66, 8, 1, 34, 17, 0, 0, 0,
        0,  0,   0,   1,   1,   0, 0,   0,   1,   2,   3, 4,   5, 6,  7, 140, 100, 106, 212,
    };
    auto packet = wire_format::unpack_packet(WIRE);
    ASSERT_TRUE(packet.is_ok());
    const std::vector<uint8_t> expected{0, 1, 2, 3, 4, 5, 6, 7};
    EXPECT_EQ(std::vector<uint8_t>(packet.value().payload().begin(), packet.value().payload().end()), expected);
    ALLOCATIONS = 0;
    TRACK = true;
    bool all_ok = true;
    for (int i = 0; i < 64; ++i) {
        const Packet* volatile p = &packet.value();  // std::hint::black_box
        all_ok &= p->validate().is_ok();
    }
    TRACK = false;
    size_t allocations = ALLOCATIONS;
    EXPECT_TRUE(all_ok);
    EXPECT_EQ(allocations, 0u) << "a frozen shape must not allocate UNKNOWN_TYPE metadata on each validation";
}

}  // namespace
