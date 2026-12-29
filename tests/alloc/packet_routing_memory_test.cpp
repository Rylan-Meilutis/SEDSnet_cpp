// Port of upstream tests/packet_routing_memory.rs.
//
// Allocation bounds for forwarding INCOMPRESSIBLE payloads. Compression is
// always built in; these frames carry raw payloads (tiny values, or bytes
// zstd cannot shrink), so transit must not decode or copy them.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "lib.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// Upstream's allocator, per thread: while each slot is Some it counts
// allocations (COUNT), records the largest request (MAX_ALLOC), sums the
// requested bytes (BYTE_SUM) and counts requests of at least 3000 bytes
// (LARGE).
namespace {
thread_local std::optional<size_t> COUNT;
thread_local std::optional<size_t> MAX_ALLOC;
thread_local std::optional<size_t> BYTE_SUM;
thread_local std::optional<size_t> LARGE;

size_t take(std::optional<size_t>& slot) {
    size_t v = *slot;
    slot.reset();
    return v;
}
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (COUNT) ++*COUNT;
    if (MAX_ALLOC) *MAX_ALLOC = std::max(*MAX_ALLOC, size);
    if (BYTE_SUM) *BYTE_SUM += size;
    if (size >= 3000 && LARGE) ++*LARGE;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using router::Router;
using router::RouterConfig;
using PackedTx = ArcFn<Result<void>(std::span<const uint8_t>)>;

std::unique_ptr<router::Clock> zero_clock() {
    return router::make_fn_clock([] { return uint64_t{0}; });
}

PackedTx counting_side(std::shared_ptr<std::atomic<size_t>> counter) {
    return PackedTx([counter](std::span<const uint8_t>) -> Result<void> {
        counter->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
}

Packet topology_for(const std::string& name, DataEndpoint ep) {
    discovery::TopologyBoardNode board;
    board.sender_id = name;
    board.reachable_endpoints = {ep};
    auto topology = discovery::build_discovery_topology(name, 0, std::span<const discovery::TopologyBoardNode>(&board, 1));
    if (topology.is_err()) std::abort();
    return std::move(topology).value();
}

Packet f32_packet(DataType ty, float value, std::span<const DataEndpoint> eps, uint64_t ts) {
    auto p = Packet::from_f32_slice(ty, std::span<const float>(&value, 1), eps, ts);
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

/// The warm forwarding measurement shared by the single- and multi-endpoint
/// tests (upstream repeats the body in both).
void bounded_forwarding(DataType ty, DataEndpoint route_ep, std::span<const DataEndpoint> endpoints) {
    auto router = Router::new_with_clock(RouterConfig(), zero_clock());
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    auto echoes = std::make_shared<std::atomic<size_t>>(0);
    auto ingress = router->add_side_packed("can", counting_side(echoes));
    auto egress = router->add_side_packed("uart", counting_side(sent));
    ASSERT_TRUE(router->rx_from_side(topology_for("GS", route_ep), egress).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    std::vector<SharedSlice<uint8_t>> frames;
    for (uint64_t i = 1; i <= 1000; ++i) {
        frames.push_back(wire_format::pack_packet(f32_packet(ty, static_cast<float>(i), endpoints, i)));
    }
    ASSERT_TRUE(router->rx_packed_from_side(wire_format::pack_packet(f32_packet(ty, 0.0f, endpoints, 0)), ingress).is_ok());
    size_t before = sent->load(std::memory_order_relaxed);
    size_t before_echoes = echoes->load(std::memory_order_relaxed);
    bool ok = true;
    COUNT = 0;
    MAX_ALLOC = 0;
    BYTE_SUM = 0;
    auto started = std::chrono::steady_clock::now();
    for (const auto& frame : frames) ok &= router->rx_packed_from_side(frame, ingress).is_ok();
    auto elapsed = std::chrono::steady_clock::now() - started;
    size_t allocations = take(COUNT);
    size_t largest = take(MAX_ALLOC);
    size_t allocated_bytes = take(BYTE_SUM);
    EXPECT_TRUE(ok);
    std::printf("largest warm allocation: %zu; bytes per packet: %zu\n", largest, allocated_bytes / 1000);
    EXPECT_LE(largest, 256u) << "warm forwarding unexpectedly needs a large block: " << largest;
    EXPECT_LE(allocated_bytes, 1024u * 1000u) << "warm scratch exceeds budget: " << allocated_bytes;
    EXPECT_EQ(sent->load(std::memory_order_relaxed) - before, 1000u);
    EXPECT_EQ(echoes->load(std::memory_order_relaxed), before_echoes);
    std::printf("allocations per forwarded packet: %zu; host nanoseconds per packet: %lld\n", allocations / 1000,
                static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 1000));
    // Ordinary transit needs no owned empty targets or schema definitions.
    // Keep this bound identical with and without compiled IPC/schema fixtures.
    const size_t allocation_limit = 4'000;
    EXPECT_LE(allocations, allocation_limit) << "excessive routing allocations: " << allocations;
    // Reject a corrupted checksum; do not forward or silently accept it.
    std::vector<uint8_t> corrupt(frames[0].begin(), frames[0].end());
    corrupt[3] ^= 1;
    EXPECT_TRUE(router->rx_packed_from_side(corrupt, ingress).is_err());
    EXPECT_EQ(sent->load(std::memory_order_relaxed) - before, 1000u);
}

TEST(PacketRoutingMemory, PackedBestEffortForwardingHasBoundedAllocationWork) {
    auto ep = config::register_endpoint_with_description("PERF_SINK", "", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type_with_description(
        "PERF_VALUE", "", MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty.is_ok());
    bounded_forwarding(ty.value(), ep.value(), eps);
}

TEST(PacketRoutingMemory, LargeTransitPayloadIsNotDecodedByAckRouteChecks) {
    auto ep = config::register_endpoint_with_description("LARGE_TRANSIT", "", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type_with_description(
        "LARGE_TRANSIT_DATA", "", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty.is_ok());
    auto router = Router::new_with_clock(RouterConfig(), zero_clock());
    auto ingress = router->add_side_packed("can", PackedTx([](std::span<const uint8_t>) -> Result<void> { return Ok(); }));
    auto count = std::make_shared<std::atomic<size_t>>(0);
    auto egress = router->add_side_packed("uart", counting_side(count));
    ASSERT_TRUE(router->rx_from_side(topology_for("GS", ep.value()), egress).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    uint32_t state = 0x0bad'5eedu;
    std::vector<uint8_t> payload(3600);
    for (auto& b : payload) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        b = static_cast<uint8_t>(state);
    }
    auto packet = Packet::make(ty.value(), eps, "DAQ", 1, SharedSlice<uint8_t>::copy_from(payload));
    ASSERT_TRUE(packet.is_ok());
    auto packed = wire_format::pack_packet(packet.value());
    // A frame that kept its payload raw is longer than the payload itself.
    ASSERT_GT(packed.size(), payload.size()) << "fixture payload must be incompressible";
    size_t before = count->load(std::memory_order_relaxed);
    LARGE = 0;
    auto result = router->rx_packed_from_side(packed, ingress);
    size_t large = take(LARGE);
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(count->load(std::memory_order_relaxed) - before, 1u);
    // Own ingress once; forwarding must share it, not decode its payload.
    EXPECT_EQ(large, 1u) << "transit retained extra full-size payload buffers";
}

TEST(PacketRoutingMemory, PackedTransitSelectsWeightedRouteOncePerPacket) {
    auto ep = config::register_endpoint_with_description("ONCE_SINK", "", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto ty_r = config::register_data_type_with_description(
        "ONCE_VALUE", "", MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto router = Router::new_with_clock(RouterConfig(), zero_clock());
    auto ingress = router->add_side_packed("can", PackedTx([](std::span<const uint8_t>) -> Result<void> { return Ok(); }));
    auto counts = std::make_shared<std::array<std::atomic<size_t>, 2>>();
    for (size_t index = 0; index < 2; ++index) {
        auto side = router->add_side_packed(
            "path-" + std::to_string(index), PackedTx([counts, index, ty](std::span<const uint8_t> bytes) -> Result<void> {
                auto frame = wire_format::peek_envelope(bytes);
                if (frame.is_ok() && frame.value().ty == ty) (*counts)[index].fetch_add(1, std::memory_order_relaxed);
                return Ok();
            }));
        ASSERT_TRUE(router->rx_from_side(topology_for("SINK_" + std::to_string(index), ep.value()), side).is_ok());
    }
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(router->set_source_route_mode(ingress, RouteSelectionMode::Weighted).is_ok());
    for (uint64_t timestamp = 1; timestamp <= 20; ++timestamp) {
        ASSERT_TRUE(router
                        ->rx_packed_from_side(
                            wire_format::pack_packet(f32_packet(ty, static_cast<float>(timestamp), eps, timestamp)),
                            ingress)
                        .is_ok());
    }
    EXPECT_EQ((*counts)[0].load(std::memory_order_relaxed), 10u);
    EXPECT_EQ((*counts)[1].load(std::memory_order_relaxed), 10u);
    for (uint64_t timestamp = 21; timestamp <= 40; ++timestamp) {
        ASSERT_TRUE(router
                        ->rx_packed_queue_from_side(
                            wire_format::pack_packet(f32_packet(ty, static_cast<float>(timestamp), eps, timestamp)),
                            ingress)
                        .is_ok());
    }
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ((*counts)[0].load(std::memory_order_relaxed), 20u);
    EXPECT_EQ((*counts)[1].load(std::memory_order_relaxed), 20u);
}

void multi_endpoint_forwarding(size_t endpoint_count) {
    const std::string n = std::to_string(endpoint_count);
    auto ep = config::register_endpoint_with_description("PERF_MULTI_SINK_" + n, "", false);
    auto ep2 = config::register_endpoint_with_description("PERF_MULTI_SD_CARD_" + n, "", false);
    auto ep3 = config::register_endpoint_with_description("PERF_MULTI_HEARTBEAT_" + n, "", false);
    ASSERT_TRUE(ep.is_ok() && ep2.is_ok() && ep3.is_ok());
    const DataEndpoint all[] = {ep.value(), ep2.value(), ep3.value()};
    std::span<const DataEndpoint> endpoints(all, endpoint_count);
    auto ty = config::register_data_type_with_description(
        "PERF_MULTI_VALUE_" + n, "", MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), endpoints,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty.is_ok());
    bounded_forwarding(ty.value(), ep.value(), endpoints);
}

TEST(PacketRoutingMemory, TwoAndThreeEndpointPackedForwardingHaveBoundedAllocationWork) {
    for (size_t endpoint_count : {2, 3}) multi_endpoint_forwarding(endpoint_count);
}

}  // namespace
#endif
