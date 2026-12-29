// Port of upstream tests/discovery_clone_workspace.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "alloc_bridge.hpp"
#include "alloc_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "wire_format.hpp"

// Upstream's allocator, per thread: while TRACK is set every allocation and
// release charges its size to LIVE, PEAK records LIVE's maximum and
// LARGEST the largest single request.
namespace {
thread_local bool TRACK = false;
thread_local std::ptrdiff_t LIVE = 0;
thread_local std::ptrdiff_t PEAK = 0;
thread_local size_t LARGEST = 0;

void charge(std::ptrdiff_t bytes) {
    if (TRACK) {
        LIVE += bytes;
        PEAK = std::max(PEAK, LIVE);
        if (bytes > 0) LARGEST = std::max(LARGEST, static_cast<size_t>(bytes));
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
using discovery::TopologyBoardNode;
using sedsnet_alloc_test::Bridge;

std::mutex LOCK;
std::atomic<bool> ENFORCE{false};
std::atomic<std::ptrdiff_t> CEILING{PTRDIFF_MAX};
std::atomic<size_t> DECLARED{0};
std::atomic<size_t> DECLARED_LARGEST{0};

void fetch_max(std::atomic<size_t>& a, size_t v) {
    size_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}

std::ptrdiff_t saturating_add(std::ptrdiff_t a, std::ptrdiff_t b) {
    if (b > 0 && a > PTRDIFF_MAX - b) return PTRDIFF_MAX;
    return a + b;
}

bool probe(size_t additional, size_t largest) {
    fetch_max(DECLARED, additional);
    fetch_max(DECLARED_LARGEST, largest);
    if (!ENFORCE.load(std::memory_order_relaxed)) return true;
    auto add = additional > static_cast<size_t>(PTRDIFF_MAX) ? PTRDIFF_MAX : static_cast<std::ptrdiff_t>(additional);
    return saturating_add(LIVE, add) <= CEILING.load(std::memory_order_relaxed);
}

struct Reset {
    ~Reset() {
        memory_admission::set_probe(nullptr);
        TRACK = false;
        ENFORCE.store(false, std::memory_order_relaxed);
    }
};

enum class Kind { Router, Relay };
const char* kind_name(Kind k) { return k == Kind::Router ? "Router" : "Relay"; }

ArcFn<Result<void>(std::span<const uint8_t>)> ok_side() {
    return ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); });
}

Bridge bridge(Kind kind) {
    Bridge b;
    if (kind == Kind::Router) {
        b.router = router::Router::new_with_clock(
            router::RouterConfig().with_sender("GB").with_preferred_discovery_master("GS"),
            router::make_fn_clock([] { return uint64_t{0}; }));
        EXPECT_EQ(b.router->add_side_packed("can", ok_side()), 0u);
        b.router->add_side_packed("uart", ok_side());
    } else {
        b.relay = std::make_unique<relay::Relay>(relay::RelayConfig().with_sender("GB"),
                                                 router::make_fn_clock([] { return uint64_t{0}; }));
        EXPECT_EQ(b.relay->add_side_packed("can", ok_side()), 0u);
        b.relay->add_side_packed("uart", ok_side());
    }
    return b;
}

void install(const Bridge& n, const std::string& sender, const std::vector<TopologyBoardNode>& graph) {
    auto packet = discovery::build_discovery_topology(sender, 0, graph);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(n.receive_packed(wire_format::pack_packet(packet.value()), 0).is_ok());
    ASSERT_TRUE(n.drain().is_ok());
}

struct Measured {
    Result<void> result = Ok();
    std::ptrdiff_t peak = 0;
    size_t declared = 0;
    size_t largest = 0;
    size_t declared_largest = 0;
};

Measured run_measured(const Bridge& n, const Packet& packet, std::optional<std::ptrdiff_t> limit) {
    auto wire = wire_format::pack_packet(packet);
    std::ptrdiff_t before = LIVE;
    PEAK = before;
    LARGEST = 0;
    DECLARED.store(0, std::memory_order_relaxed);
    DECLARED_LARGEST.store(0, std::memory_order_relaxed);
    ENFORCE.store(limit.has_value(), std::memory_order_relaxed);
    CEILING.store(saturating_add(before, limit.value_or(PTRDIFF_MAX / 2)), std::memory_order_relaxed);
    memory_admission::set_probe(&probe);
    Measured out;
    out.result = n.receive_packed(wire, 0);
    if (out.result.is_ok()) out.result = n.drain();
    memory_admission::set_probe(nullptr);
    ENFORCE.store(false, std::memory_order_relaxed);
    out.peak = PEAK - before;
    out.declared = DECLARED.load(std::memory_order_relaxed);
    out.largest = LARGEST;
    out.declared_largest = DECLARED_LARGEST.load(std::memory_order_relaxed);
    return out;
}

std::pair<Bridge, std::vector<TopologyBoardNode>> setup(Kind kind, bool rich) {
    auto ep = config::register_endpoint_with_description(
        std::string("CLONE_WORK_") + kind_name(kind) + "_" + (rich ? "true" : "false"), "", false);
    if (ep.is_err()) std::abort();
    LIVE = 0;
    TRACK = true;
    Bridge n = bridge(kind);
    std::vector<std::string> names = rich ? std::vector<std::string>{"AB", "DAQ", "VB", "GB", "FC", "PB", "RF"}
                                          : std::vector<std::string>{"AB", "DAQ", "VB"};
    std::vector<TopologyBoardNode> graph;
    for (const auto& name : names) {
        TopologyBoardNode node;
        node.sender_id = name;
        node.reachable_endpoints = {ep.value()};
        if (rich) node.reachable_timesync_sources = {"UTC", "GPS"};
        if (rich) {
            for (const auto& peer : names) {
                if (peer != name) node.connections.push_back(peer);
            }
        } else {
            node.connections = {"GB"};
        }
        graph.push_back(std::move(node));
    }
    std::vector<std::string> peers = rich ? std::vector<std::string>{"AB", "DAQ", "VB", "FC", "PB", "RF"}
                                          : std::vector<std::string>{"AB", "DAQ", "VB"};
    for (const auto& peer : peers) install(n, peer, graph);
    return {std::move(n), std::move(graph)};
}

TopologyBoardNode changed(const std::vector<TopologyBoardNode>& graph, const std::string& edge) {
    TopologyBoardNode node = graph[0];
    node.connections = {edge};
    return node;
}

const discovery::TopologyAnnouncerRoute* find_peer(const std::vector<discovery::TopologySideRoute>& routes,
                                                   const std::string& peer) {
    auto route = std::find_if(routes.begin(), routes.end(), [](const auto& r) { return r.side_id == 0; });
    if (route == routes.end()) return nullptr;
    auto it = std::find_if(route->announcers.begin(), route->announcers.end(),
                           [&](const auto& p) { return p.sender_id == peer; });
    return it == route->announcers.end() ? nullptr : &*it;
}

void assert_node(const Bridge& n, const std::string& peer, const std::string& id,
                 const std::vector<std::string>& connections) {
    auto view = n.topology();
    auto* sender = find_peer(view.routes, peer);
    ASSERT_NE(sender, nullptr);
    auto node = std::find_if(sender->routers.begin(), sender->routers.end(),
                             [&](const auto& b) { return b.sender_id == id; });
    ASSERT_NE(node, sender->routers.end());
    EXPECT_EQ(node->connections, connections);
}

Packet delta(const std::string& sender, uint64_t ts, TopologyBoardNode node) {
    auto p = discovery::build_discovery_topology_delta(sender, ts, std::span<const TopologyBoardNode>(&node, 1),
                                                       std::span<const std::string>());
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

void small_case(Kind kind) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    auto [n, graph] = setup(kind, false);
    auto before = n.topology().routes;
    Packet packet = delta("AB", 1, changed(graph, "NEW_EDGE"));
    EXPECT_LE(packet.payload().size(), 128u);
    auto m = run_measured(n, packet, 8192);
    ASSERT_TRUE(m.result.is_ok()) << m.result.error().to_string();
    EXPECT_LE(m.peak, 8192);
    EXPECT_LE(static_cast<size_t>(m.peak), m.declared);
    EXPECT_LE(m.largest, m.declared_largest);
    assert_node(n, "AB", "AB", {"NEW_EDGE"});
    auto after = n.topology();
    for (const char* peer : {"DAQ", "VB"}) {
        auto* prior = find_peer(before, peer);
        auto* current = find_peer(after.routes, peer);
        ASSERT_NE(prior, nullptr);
        ASSERT_NE(current, nullptr);
        EXPECT_TRUE(current->routers == prior->routers) << "another peer's graph changed";
    }
    // New owners, oversized updates and malformed bodies do not inherit a
    // previously known peer's bounded metadata operation.
    auto stable = n.topology().routes;
    Packet unknown = delta("UNKNOWN", 2, changed(graph, "OTHER"));
    EXPECT_TRUE(run_measured(n, unknown, 8192).result.is_err());
    EXPECT_TRUE(n.topology().routes == stable);
    TopologyBoardNode large_node = changed(graph, "OTHER");
    large_node.connections = {std::string(1024, 'x')};
    Packet large = delta("AB", 3, large_node);
    EXPECT_GT(large.payload().size(), 128u);
    EXPECT_TRUE(run_measured(n, large, 8192).result.is_err());
    EXPECT_TRUE(n.topology().routes == stable);
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    auto malformed = Packet::make(DataType::DISCOVERY_TOPOLOGY, eps, "AB", 4, SharedSlice<uint8_t>::copy_from({0xff}));
    ASSERT_TRUE(malformed.is_ok());
    EXPECT_TRUE(run_measured(n, malformed.value(), 8192).result.is_err());
    EXPECT_TRUE(n.topology().routes == stable);
}

void peak_case(Kind kind) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    auto [n, graph] = setup(kind, true);
    Packet packet = delta("AB", 1, changed(graph, "NEW_EDGE"));
    auto m = run_measured(n, packet, std::nullopt);
    ASSERT_TRUE(m.result.is_ok()) << m.result.error().to_string();
    std::fprintf(stderr, "%s: %td requested bytes peak, %zu declared, largest %zu/%zu\n", kind_name(kind), m.peak,
                 m.declared, m.largest, m.declared_largest);
    EXPECT_LE(static_cast<size_t>(m.peak), m.declared)
        << "topology transaction allocated " << m.peak << " bytes after declaring only " << m.declared;
    EXPECT_LE(m.largest, m.declared_largest);
    assert_node(n, "AB", "AB", {"NEW_EDGE"});
}

void replace_case(Kind kind) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    LIVE = 0;
    TRACK = true;
    Bridge n = bridge(kind);
    std::vector<TopologyBoardNode> graph;
    for (int i = 0; i < 100; ++i) {
        TopologyBoardNode node;
        if (i == 0) {
            node.sender_id = "AB";
        } else {
            char name[16];
            std::snprintf(name, sizeof name, "NODE%03d", i);
            node.sender_id = name;
        }
        node.connections = {"GB"};
        graph.push_back(std::move(node));
    }
    install(n, "AB", graph);
    TopologyBoardNode replacement;
    replacement.sender_id = "AB";
    replacement.connections = {"GS"};
    auto packet = discovery::build_discovery_topology("AB", 1, std::span<const TopologyBoardNode>(&replacement, 1));
    ASSERT_TRUE(packet.is_ok());
    auto m = run_measured(n, packet.value(), 8192);
    ASSERT_TRUE(m.result.is_ok()) << m.result.error().to_string();
    EXPECT_LE(m.peak, 8192);
    EXPECT_LE(static_cast<size_t>(m.peak), m.declared);
    EXPECT_LE(m.largest, m.declared_largest);
    auto view = n.topology();
    auto route = std::find_if(view.routes.begin(), view.routes.end(), [](const auto& r) { return r.side_id == 0; });
    ASSERT_NE(route, view.routes.end());
    ASSERT_FALSE(route->announcers.empty());
    const auto& sender = route->announcers[0];
    EXPECT_EQ(sender.sender_id, "AB");
    EXPECT_EQ(sender.routers.size(), 1u);
    assert_node(n, "AB", "AB", {"GS"});
}

TEST(DiscoveryCloneWorkspace, RouterKnownUpdateFitsAndPreservesOtherPeers) { small_case(Kind::Router); }
TEST(DiscoveryCloneWorkspace, RelayKnownUpdateFitsAndPreservesOtherPeers) { small_case(Kind::Relay); }
TEST(DiscoveryCloneWorkspace, RouterDeclaresAllTransactionWork) { peak_case(Kind::Router); }
TEST(DiscoveryCloneWorkspace, RelayDeclaresAllTransactionWork) { peak_case(Kind::Relay); }
TEST(DiscoveryCloneWorkspace, RouterReplacesLargeCatalogWithoutCloningIt) { replace_case(Kind::Router); }
TEST(DiscoveryCloneWorkspace, RelayReplacesLargeCatalogWithoutCloningIt) { replace_case(Kind::Relay); }

}  // namespace
#endif
