// Relay discovery, side removal, route policy and periodic service through
// the C ABI (src/c_api/relay.rs). Ports of the relay tests in upstream
// src/c_api/tests/discovery_routes.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>

#include "../unit/test_support.hpp"
#include "discovery.hpp"
#include "relay_test_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

class CApiRelayRoutes : public ::testing::Test {
protected:
    void SetUp() override { test::ensure_common_test_schema(); }
};

TEST_F(CApiRelayRoutes, RemoveSideStopsDiscoveryTx) {
    std::atomic<size_t> hits_a{0};
    std::atomic<size_t> hits_b{0};
    SedsRelay* relay = relay_at_zero();

    const int32_t side_a = seds_relay_add_side_packet(relay, "A", 1, pkt_counter_cb, &hits_a, false);
    const int32_t side_b = seds_relay_add_side_packet(relay, "B", 1, pkt_counter_cb, &hits_b, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);
    EXPECT_EQ(seds_relay_remove_side(relay, side_a), 0);
    EXPECT_EQ(seds_relay_remove_side(relay, side_a), status(TelemetryError::BadArg()));

    relay_rx(relay, side_b, discovery_101("REMOTE_A", 0));
    EXPECT_EQ(seds_relay_process_rx_queue(relay), 0);
    hits_a.store(0);
    hits_b.store(0);

    EXPECT_EQ(seds_relay_announce_discovery(relay), 0);
    EXPECT_EQ(seds_relay_process_tx_queue(relay), 0);
    EXPECT_EQ(hits_a.load(), 0u);
    EXPECT_GT(hits_b.load(), 0u);

    seds_relay_free(relay);
}

TEST_F(CApiRelayRoutes, CanAnnounceAndPollDiscovery) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    std::atomic<size_t> hits{0};
    bool did_queue = false;
    SedsRelay* relay = relay_with_clock(now);

    const int32_t side_a = seds_relay_add_side_packet(relay, "A", 1, pkt_counter_cb, &hits, false);
    const int32_t side_b = seds_relay_add_side_packet(relay, "B", 1, pkt_counter_cb, &hits, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);
    EXPECT_EQ(seds_relay_set_route(relay, side_a, side_b, false), 0);

    relay_rx(relay, side_a, discovery_101("REMOTE_A", 0));
    EXPECT_EQ(seds_relay_process_rx_queue(relay), 0);
    EXPECT_EQ(seds_relay_process_tx_queue(relay), 0);
    const size_t hits_after_learning = hits.load();

    EXPECT_EQ(seds_relay_announce_discovery(relay), 0);
    EXPECT_EQ(seds_relay_process_tx_queue(relay), 0);
    EXPECT_GT(hits.load(), hits_after_learning);

    now->store(discovery::DISCOVERY_FAST_INTERVAL_MS);
    EXPECT_EQ(seds_relay_poll_discovery(relay, &did_queue), 0);
    if (did_queue) {
        EXPECT_EQ(seds_relay_process_tx_queue(relay), 0);
        EXPECT_GT(hits.load(), hits_after_learning);
    }

    seds_relay_free(relay);
}

TEST_F(CApiRelayRoutes, PeriodicRunsDiscoveryAndQueueProcessing) {
    std::atomic<size_t> hits{0};
    SedsRelay* relay = relay_at_zero();

    const int32_t side_a = seds_relay_add_side_packet(relay, "A", 1, pkt_counter_cb, &hits, false);
    const int32_t side_b = seds_relay_add_side_packet(relay, "B", 1, pkt_counter_cb, &hits, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);

    relay_rx(relay, side_a, discovery_101("REMOTE_A", 0));

    EXPECT_EQ(seds_relay_periodic(relay, 0), 0);
    const size_t hits_after_learning = hits.load();
    EXPECT_EQ(seds_relay_periodic(relay, 0), 0);
    // Each healthy side receives a compact reachability summary plus the
    // changed topology nodes, not a complete topology restart.
    EXPECT_EQ(hits.load(), hits_after_learning + 4);

    seds_relay_free(relay);
}

TEST_F(CApiRelayRoutes, RuntimeRoutesCanLimitDiscoveryToOneSide) {
    std::atomic<size_t> hits_a{0};
    std::atomic<size_t> hits_b{0};
    SedsRelay* relay = relay_at_zero();

    const int32_t side_a = seds_relay_add_side_packet(relay, "A", 1, pkt_counter_cb, &hits_a, false);
    const int32_t side_b = seds_relay_add_side_packet(relay, "B", 1, pkt_counter_cb, &hits_b, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);

    relay_rx(relay, side_a, discovery_101("REMOTE_A", 0));
    EXPECT_EQ(seds_relay_process_rx_queue(relay), 0);
    EXPECT_EQ(seds_relay_process_tx_queue(relay), 0);
    hits_a.store(0);
    hits_b.store(0);

    EXPECT_EQ(seds_relay_set_route(relay, -1, side_b, false), 0);
    EXPECT_EQ(seds_relay_announce_discovery(relay), 0);
    EXPECT_EQ(seds_relay_process_tx_queue(relay), 0);
    EXPECT_GT(hits_a.load(), 0u);
    EXPECT_EQ(hits_b.load(), 0u);

    seds_relay_free(relay);
}

TEST_F(CApiRelayRoutes, TypedRoutesCanTargetSelectedSides) {
    PacketTypeCounter hits_a;
    PacketTypeCounter hits_b;
    PacketTypeCounter hits_c;
    PacketTypeCounter hits_d;
    for (auto* c : {&hits_a, &hits_b, &hits_c, &hits_d}) {
        c->ty = DataType(100);
    }
    SedsRelay* relay = relay_at_zero();

    const int32_t side_a = seds_relay_add_side_packet(relay, "A", 1, pkt_type_counter_cb, &hits_a, false);
    const int32_t side_b = seds_relay_add_side_packet(relay, "B", 1, pkt_type_counter_cb, &hits_b, false);
    const int32_t side_c = seds_relay_add_side_packet(relay, "C", 1, pkt_type_counter_cb, &hits_c, false);
    const int32_t side_d = seds_relay_add_side_packet(relay, "D", 1, pkt_type_counter_cb, &hits_d, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);
    ASSERT_GE(side_c, 0);
    ASSERT_GE(side_d, 0);
    relay_rx(relay, side_b, discovery_101("REMOTE_B", 0));
    relay_rx(relay, side_d, discovery_101("REMOTE_D", 1));
    EXPECT_EQ(seds_relay_process_all_queues(relay), 0);
    for (auto* c : {&hits_a, &hits_b, &hits_c, &hits_d}) {
        c->hits.store(0);
    }

    EXPECT_EQ(seds_relay_set_typed_route(relay, side_a, DataType(100).as_u32(), side_b, true), 0);
    EXPECT_EQ(seds_relay_set_typed_route(relay, side_a, DataType(100).as_u32(), side_d, true), 0);
    EXPECT_EQ(seds_relay_set_source_route_mode(relay, side_a, static_cast<SedsRouteSelectionMode>(0)), 0);

    relay_rx(relay, side_a, f32_packet({1.0f, 2.0f, 3.0f}, 1));
    EXPECT_EQ(seds_relay_process_all_queues(relay), 0);
    EXPECT_EQ(hits_a.hits.load(), 0u);
    EXPECT_EQ(hits_b.hits.load(), 1u);
    EXPECT_EQ(hits_c.hits.load(), 0u);
    EXPECT_EQ(hits_d.hits.load(), 1u);

    seds_relay_free(relay);
}

}  // namespace
