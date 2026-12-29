// Port of upstream tests/topology_recovery_headroom.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "alloc_bridge.hpp"
#include "alloc_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"

// Upstream's allocator, per thread: while TRACK is set every allocation and
// release charges its size to LIVE, and PEAK records LIVE's maximum.
namespace {
thread_local bool TRACK = false;
thread_local std::ptrdiff_t LIVE = 0;
thread_local std::ptrdiff_t PEAK = 0;

void charge(std::ptrdiff_t bytes) {
    if (TRACK) {
        LIVE += bytes;
        PEAK = std::max(PEAK, LIVE);
    }
}
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    charge(static_cast<std::ptrdiff_t>(size));
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t size, std::size_t) { charge(-static_cast<std::ptrdiff_t>(size)); }

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using sedsnet_alloc_test::Bridge;
using sedsnet_alloc_test::Captures;

std::mutex LOCK;
std::atomic<bool> ENFORCE{false};
std::atomic<std::ptrdiff_t> CEILING{PTRDIFF_MAX};
std::atomic<size_t> MAX_WORK{0};

bool probe(size_t additional, size_t) {
    size_t cur = MAX_WORK.load(std::memory_order_relaxed);
    while (additional > cur && !MAX_WORK.compare_exchange_weak(cur, additional, std::memory_order_relaxed)) {
    }
    if (!ENFORCE.load(std::memory_order_relaxed)) return true;
    std::ptrdiff_t add = additional > static_cast<size_t>(PTRDIFF_MAX) ? PTRDIFF_MAX : static_cast<std::ptrdiff_t>(additional);
    std::ptrdiff_t total = LIVE > PTRDIFF_MAX - add ? PTRDIFF_MAX : LIVE + add;  // saturating_add
    return total <= CEILING.load(std::memory_order_relaxed);
}

struct Reset {
    ~Reset() {
        memory_admission::set_probe(nullptr);
        TRACK = false;
        ENFORCE.store(false, std::memory_order_relaxed);
    }
};

void check(bool relay, size_t edges, size_t pad) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    // The remote receiver is outside the board's pool. Preallocate capture
    // buffers before metering; the physical callback only copies wire bytes.
    auto captures = std::make_shared<Captures>();
    LIVE = 0;
    PEAK = 0;
    TRACK = true;
    auto output = sedsnet_alloc_test::capture_output(captures);
    auto ok_side = ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    Bridge bridge;
    size_t ingress = 0;
    size_t egress = 0;
    if (relay) {
        bridge.relay = std::make_unique<relay::Relay>(relay::RelayConfig().with_sender("GB"),
                                                      router::make_fn_clock([] { return uint64_t{0}; }));
        ingress = bridge.relay->add_side_packed("can", ok_side);
        egress = bridge.relay->add_side_packed("uart", output);
    } else {
        bridge.router = router::Router::new_with_clock(
            router::RouterConfig().with_sender("GB").with_preferred_discovery_master("GS"),
            router::make_fn_clock([] { return uint64_t{0}; }));
        ingress = bridge.router->add_side_packed("can", ok_side);
        egress = bridge.router->add_side_packed("uart", output);
    }
    auto ep = config::register_endpoint_with_description(relay ? "CACHE_RELAY_DEST" : "CACHE_ROUTER_DEST", "", false);
    ASSERT_TRUE(ep.is_ok());
    std::vector<discovery::TopologyBoardNode> graph;
    for (const char* name : {"AB", "DAQ", "VB"}) {
        discovery::TopologyBoardNode node;
        node.sender_id = name;
        node.reachable_endpoints = {ep.value()};
        for (size_t i = 0; i < edges; ++i) node.connections.push_back("EDGE_" + std::to_string(i) + "_" + std::string(pad, 'x'));
        graph.push_back(std::move(node));
    }
    auto topology = discovery::build_discovery_topology("CAN_PEER", 0, graph);
    ASSERT_TRUE(topology.is_ok());
    ASSERT_TRUE(bridge.receive(topology.value(), ingress).is_ok());
    ASSERT_TRUE(bridge.drain().is_ok());
    // Record the unchanged recovery operation's conservative working estimate.
    MAX_WORK.store(0, std::memory_order_relaxed);
    std::ptrdiff_t start = LIVE;
    PEAK = start;
    memory_admission::set_probe(&probe);
    auto request1 = discovery::build_discovery_topology_request("GS", 1);
    ASSERT_TRUE(request1.is_ok());
    ASSERT_TRUE(bridge.receive(request1.value(), egress).is_ok());
    ASSERT_TRUE(bridge.drain().is_ok());
    memory_admission::set_probe(nullptr);
    std::fprintf(stderr, "relay=%s estimate=%zu measured_peak=%td\n", relay ? "true" : "false",
                 MAX_WORK.load(std::memory_order_relaxed), PEAK - start);
    EXPECT_TRUE(sedsnet_alloc_test::contains_name(sedsnet_alloc_test::captured_names(*captures), "VB"));
    {
        std::lock_guard<std::mutex> l(captures->mu);
        captures->count = 0;
    }
    memory_admission::set_probe(&probe);
    auto baseline = bridge.topology();
    size_t work = MAX_WORK.load(std::memory_order_relaxed);
    ASSERT_GT(work, 1024u);
    std::ptrdiff_t before = LIVE;
    // A small retained graph must recover within 5 KiB of additional work.
    // Meter actual allocations as well as admission; do not relax app reserves.
    std::ptrdiff_t ceiling = before + 5120;
    CEILING.store(ceiling, std::memory_order_relaxed);
    ENFORCE.store(true, std::memory_order_relaxed);
    PEAK = before;
    auto request2 = discovery::build_discovery_topology_request("GS", 2);
    ASSERT_TRUE(request2.is_ok());
    auto result = bridge.receive(request2.value(), egress);
    if (result.is_ok()) result = bridge.drain();
    std::ptrdiff_t peak = PEAK;
    memory_admission::set_probe(nullptr);
    TRACK = false;
    ASSERT_TRUE(result.is_ok()) << result.error().to_string();
    auto got = sedsnet_alloc_test::captured_names(*captures);
    for (const char* name : {"AB", "DAQ", "VB", "GB"}) {
        EXPECT_TRUE(sedsnet_alloc_test::contains_name(got, name))
            << "missing " << name << "; got " << sedsnet_alloc_test::join_names(got);
    }
    EXPECT_FALSE(captures->overflow);
    EXPECT_LE(peak, ceiling) << "materialized recovery used " << peak << " bytes with " << ceiling << " available";
    EXPECT_TRUE(bridge.topology().routes == baseline.routes) << "recovery discarded live routes";
}

}  // namespace
#endif

#if SEDSNET_FEATURE_STD
namespace {
TEST(TopologyRecoveryHeadroom, RouterRecoversSmallGraphUnderBoundedHeadroom) { check(false, 2, 0); }
TEST(TopologyRecoveryHeadroom, RelayRecoversSmallGraphUnderBoundedHeadroom) { check(true, 2, 0); }
}  // namespace
#endif
