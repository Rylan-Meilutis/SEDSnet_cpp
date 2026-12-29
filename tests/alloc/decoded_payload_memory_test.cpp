// Port of upstream tests/decoded_payload_memory.rs.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "wire_format.hpp"

namespace {
constexpr size_t PAYLOAD_LEN = 3600;
// Upstream counts this thread's allocations of at least PAYLOAD_LEN bytes
// while LARGE is Some.
thread_local std::optional<size_t> LARGE;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (size >= PAYLOAD_LEN && LARGE) ++*LARGE;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;

struct Reset {
    ~Reset() { memory_admission::set_probe(nullptr); }
};

bool deny_large(size_t, size_t largest) { return largest < 1024; }

TEST(DecodedPayloadMemory, DecodedPayloadIsRefusedBeforeLargeAllocationAndCanRetry) {
    uint32_t state = 42;
    std::vector<uint8_t> random(PAYLOAD_LEN);
    for (auto& b : random) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        b = static_cast<uint8_t>(state);
    }
    // Exercise plain and compressible frames; with compression disabled both
    // are plain. Direct decode also covers completed side reassembly, where
    // the original fragment ingress checks cannot account for the full copy.
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    for (const auto& payload : {random, std::vector<uint8_t>(PAYLOAD_LEN, 0)}) {
        auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, eps, "PEER", 1, SharedSlice<uint8_t>::copy_from(payload));
        ASSERT_TRUE(packet.is_ok());
        auto wire = wire_format::pack_packet(packet.value());
        Reset reset;
        memory_admission::set_probe(&deny_large);
        LARGE = 0;
        auto rejected = wire_format::unpack_packet(wire);
        size_t allocations = *LARGE;
        LARGE.reset();
        memory_admission::set_probe(nullptr);
        ASSERT_TRUE(rejected.is_err());
        EXPECT_EQ(rejected.error(), TelemetryError::Io("memory pressure"));
        EXPECT_EQ(allocations, 0u) << "payload allocated before admission refusal";
        auto back = wire_format::unpack_packet(wire);
        ASSERT_TRUE(back.is_ok());
        EXPECT_EQ(std::vector<uint8_t>(back.value().payload().begin(), back.value().payload().end()), payload);
    }
}

}  // namespace
#endif
