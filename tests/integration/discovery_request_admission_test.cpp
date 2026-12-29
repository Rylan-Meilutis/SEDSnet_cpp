// Port of upstream tests/discovery_request_admission.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// `#![cfg(feature = "std")]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::discovery_request_admission_test {
namespace {

using router::Router;
using router::RouterConfig;
using relay::Relay;
using relay::RelayConfig;

// Upstream's tests share one process and serialize on LOCK around the
// process-wide probe; kept for fidelity.
std::mutex LOCK;
std::atomic<size_t> PROTECTED{0};

bool probe(size_t additional, size_t /*largest*/, uint32_t kind) {
    if (kind == memory_admission::WORK_SMALL_PROTECTED) {
        PROTECTED.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return !(additional >= 2048 && additional <= 2432);
}

struct Reset {
    ~Reset() { memory_admission::set_probe_v2(nullptr); }
};

template <class T>
T must(Result<T> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
    return std::move(r).value();
}

std::vector<Packet> requests() {
    return {must(discovery::build_discovery_topology_request("GS", 1)),
            must(discovery::build_discovery_schema_request("GS", 1))};
}

Result<void> ignore_bytes(std::span<const uint8_t>) { return Ok(); }

TEST(DiscoveryRequestAdmission, EmptyDiscoveryRequestsReachRouterAndRelayUnderControlOnlyHeadroom) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    auto router = Router::make(RouterConfig{}.with_sender("GB"));
    const auto rs = router->add_side_packed("uart", ignore_bytes);
    Relay relay(RelayConfig{}.with_sender("RF"), router::make_fn_clock([] { return uint64_t{1}; }));
    const auto ls = relay.add_side_packed("radio", ignore_bytes);
    for (const Packet& packet : requests()) {
        auto wire = wire_format::pack_packet(packet);
        memory_admission::set_probe_v2(&probe);
        PROTECTED.store(0, std::memory_order_relaxed);
        auto entered = router->rx_packed_queue_from_side(wire, rs);
        ASSERT_TRUE(entered.is_ok()) << "restart request must enter router: " << entered.error().to_string();
        auto relayed = relay.rx_packed_from_side(ls, wire);
        ASSERT_TRUE(relayed.is_ok()) << "restart request must enter relay: " << relayed.error().to_string();
        auto decoded = wire_format::unpack_packet(wire);
        ASSERT_TRUE(decoded.is_ok()) << "request decode must retain its admission class: "
                                     << decoded.error().to_string();
        EXPECT_GE(PROTECTED.load(std::memory_order_relaxed), 3u);
        memory_admission::set_probe_v2(nullptr);
        ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    }
}

TEST(DiscoveryRequestAdmission, NonemptyWrongEndpointAndCorruptRequestsCannotUseControlReserve) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    auto router = Router::make(RouterConfig{}.with_sender("GB"));
    const auto side = router->add_side_packed("uart", ignore_bytes);
    const DataEndpoint other = must(config::register_endpoint("OTHER_REQUEST_DESTINATION", false));
    std::vector<std::vector<uint8_t>> invalid;
    auto push = [&](const SharedSlice<uint8_t>& wire) { invalid.emplace_back(wire.begin(), wire.end()); };
    for (const Packet& request : requests()) {
        const DataEndpoint discovery_only[] = {DataEndpoint::DISCOVERY};
        push(wire_format::pack_packet(
            must(Packet::make(request.data_type(), discovery_only, "GS", 1, SharedSlice<uint8_t>::copy_from(std::initializer_list<uint8_t>{1})))));
        const DataEndpoint wrong[] = {other};
        push(wire_format::pack_packet(
            must(Packet::make(request.data_type(), wrong, "GS", 1, SharedSlice<uint8_t>{}))));
        auto packed = wire_format::pack_packet(request);
        std::vector<uint8_t> corrupt(packed.begin(), packed.end());
        corrupt.back() ^= 1;
        invalid.push_back(std::move(corrupt));
    }
    {
        const DataEndpoint discovery_only[] = {DataEndpoint::DISCOVERY};
        push(wire_format::pack_packet(must(Packet::make(DataType::DISCOVERY_TOPOLOGY, discovery_only, "GS", 1,
                                                        SharedSlice<uint8_t>{}))));
    }
    memory_admission::set_probe_v2(&probe);
    for (const auto& wire : invalid) {
        PROTECTED.store(0, std::memory_order_relaxed);
        EXPECT_TRUE(router->rx_packed_queue_from_side(wire, side).is_err());
        EXPECT_EQ(PROTECTED.load(std::memory_order_relaxed), 0u);
    }
}

bool legacy(size_t additional, size_t /*largest*/) { return additional < 2048; }

TEST(DiscoveryRequestAdmission, LegacyProbeRetainsFullIngressEstimateForDiscoveryRequests) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    auto router = Router::make(RouterConfig{}.with_sender("GB"));
    const auto side = router->add_side_packed("uart", ignore_bytes);
    memory_admission::set_probe(&legacy);
    for (const Packet& request : requests()) {
        auto wire = wire_format::pack_packet(request);
        EXPECT_TRUE(router->rx_packed_queue_from_side(wire, side).is_err());
    }
}

}  // namespace
}  // namespace sedsnet::discovery_request_admission_test
#endif
