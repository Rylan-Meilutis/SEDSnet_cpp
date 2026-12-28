// Discovery, side removal, route policy, queues and periodic service through
// the C ABI (src/c_api/sides.rs, queues.rs, managed.rs). Ports of the router
// tests in upstream src/c_api/tests/discovery_routes.rs,
// `router_c_abi_profile_callback_preserves_priority_through_chunks`
// (tests/stats_profiles.rs) and the router half of
// `latest_value_setters_validate_handles_sides_and_disable` (tests.rs).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>

#include "../unit/test_support.hpp"
#include "discovery.hpp"
#include "router_test_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
extern "C" int32_t seds_router_set_latest_value_side(SedsRouter* r, int32_t side);
#endif

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

class CApiRouterRoutes : public ::testing::Test {
protected:
    void SetUp() override { test::ensure_common_test_schema(); }
};

TEST_F(CApiRouterRoutes, CanAnnounceAndPollDiscovery) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    std::atomic<size_t> hits{0};
    bool did_queue = false;
    SedsRouter* router = router_with_clock(endpoint_101_handler(), now);

    const int32_t side_id = seds_router_add_side_packet(router, "NET", 3, pkt_counter_cb, &hits, false);
    ASSERT_GE(side_id, 0);

    EXPECT_EQ(seds_router_announce_discovery(router), 0);
    EXPECT_EQ(seds_router_process_tx_queue(router), 0);
    EXPECT_EQ(hits.load(), 3u);

    now->store(discovery::DISCOVERY_FAST_INTERVAL_MS);
    EXPECT_EQ(seds_router_poll_discovery(router, &did_queue), 0);
    EXPECT_FALSE(did_queue);
    EXPECT_EQ(seds_router_process_tx_queue(router), 0);
    // Stable cadence does not resend addresses/topology/schema.
    EXPECT_EQ(hits.load(), 3u);
    now->store(discovery::DISCOVERY_SLOW_LINK_PING_INTERVAL_MS);
    EXPECT_EQ(seds_router_poll_discovery(router, &did_queue), 0);
    EXPECT_EQ(seds_router_process_tx_queue(router), 0);
    EXPECT_EQ(hits.load(), 4u);

    seds_router_free(router);
}

TEST_F(CApiRouterRoutes, QueuedPackedIngressRetriesSideTxAndRelays) {
    PackedTxState tx_state;
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);

    const int32_t side_a = seds_router_add_side_packed(router, "can", 3, packed_ok_cb, nullptr, true);
    ASSERT_GE(side_a, 0);
    const int32_t side_b = seds_router_add_side_packed(router, "uart", 4, packed_retry_once_cb, &tx_state, true);
    ASSERT_GE(side_b, 0);

    const auto wire = wire_format::pack_packet(f32_packet({1.0f, 2.0f, 3.0f}, 33));
    EXPECT_EQ(seds_router_rx_packed_packet_to_queue_from_side(router, static_cast<uint32_t>(side_a), wire.data(),
                                                              wire.size()),
              0);
    EXPECT_EQ(seds_router_process_all_queues_with_timeout(router, 0), 0);

    EXPECT_GE(tx_state.attempts.load(), 2u);
    std::vector<std::vector<uint8_t>> delivered;
    {
        std::lock_guard<std::mutex> g(tx_state.mu);
        delivered = tx_state.delivered;
    }
    EXPECT_EQ(count_packed_frames_of_type(delivered, DataType(100)), 1u);
    ASSERT_FALSE(delivered.empty());
    EXPECT_FALSE(delivered[0].empty());

    seds_router_free(router);
}

TEST_F(CApiRouterRoutes, RemoveSideStopsDiscoveryTx) {
    std::atomic<size_t> hits_a{0};
    std::atomic<size_t> hits_b{0};
    SedsRouter* router = router_with_clock(endpoint_101_handler(), std::make_shared<std::atomic<uint64_t>>(0));

    const int32_t side_a = seds_router_add_side_packet(router, "A", 1, pkt_counter_cb, &hits_a, false);
    const int32_t side_b = seds_router_add_side_packet(router, "B", 1, pkt_counter_cb, &hits_b, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);
    EXPECT_EQ(seds_router_remove_side(router, side_a), 0);
    EXPECT_EQ(seds_router_remove_side(router, side_a), status(TelemetryError::BadArg()));

    EXPECT_EQ(seds_router_announce_discovery(router), 0);
    EXPECT_EQ(seds_router_process_tx_queue(router), 0);
    EXPECT_EQ(hits_a.load(), 0u);
    EXPECT_GT(hits_b.load(), 0u);

    seds_router_free(router);
}

TEST_F(CApiRouterRoutes, RuntimeRoutesCanLimitLocalTxToOneSide) {
    std::atomic<size_t> hits{0};
    SedsRouter* router = router_with_clock(endpoint_101_handler(), std::make_shared<std::atomic<uint64_t>>(0));

    const int32_t side_a = seds_router_add_side_packet(router, "A", 1, pkt_counter_cb, &hits, false);
    const int32_t side_b = seds_router_add_side_packet(router, "B", 1, pkt_counter_cb, &hits, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);
    EXPECT_EQ(seds_router_set_route(router, -1, side_b, false), 0);

    EXPECT_EQ(seds_router_announce_discovery(router), 0);
    EXPECT_EQ(seds_router_process_tx_queue(router), 0);
    EXPECT_EQ(hits.load(), 3u);

    seds_router_free(router);
}

TEST_F(CApiRouterRoutes, WeightedRouteModeSplitsLocalTx) {
    std::atomic<size_t> hits_a{0};
    std::atomic<size_t> hits_b{0};
    SedsRouter* router = router_with_clock({}, std::make_shared<std::atomic<uint64_t>>(0));

    const int32_t side_a = seds_router_add_side_packet(router, "A", 1, pkt_counter_cb, &hits_a, false);
    const int32_t side_b = seds_router_add_side_packet(router, "B", 1, pkt_counter_cb, &hits_b, false);
    const DataEndpoint ep(101);
    auto discovery_a =
        discovery::build_discovery_announce("REMOTE_A", 0, std::span<const DataEndpoint>(&ep, 1)).value();
    auto discovery_b =
        discovery::build_discovery_announce("REMOTE_B", 1, std::span<const DataEndpoint>(&ep, 1)).value();
    ASSERT_TRUE(router->inner->rx_from_side(discovery_a, static_cast<size_t>(side_a)).is_ok());
    ASSERT_TRUE(router->inner->rx_from_side(discovery_b, static_cast<size_t>(side_b)).is_ok());
    hits_a.store(0);
    hits_b.store(0);

    EXPECT_EQ(seds_router_set_source_route_mode(router, -1, Seds_RSM_Weighted), 0);
    EXPECT_EQ(seds_router_set_route_weight(router, -1, side_a, 2), 0);
    EXPECT_EQ(seds_router_set_route_weight(router, -1, side_b, 1), 0);

    for (int seq = 0; seq < 6; ++seq) {
        const float f = static_cast<float>(seq);
        ASSERT_TRUE(router->inner->tx(f32_packet({f, f + 1.0f, f + 2.0f}, static_cast<uint64_t>(seq))).is_ok());
    }

    EXPECT_EQ(hits_a.load(), 4u);
    EXPECT_EQ(hits_b.load(), 2u);

    seds_router_free(router);
}

TEST_F(CApiRouterRoutes, TypedRoutesCanTargetSelectedSides) {
    PacketTypeCounter hits_a;
    hits_a.ty = DataType(100);
    PacketTypeCounter hits_b;
    hits_b.ty = DataType(100);
    PacketTypeCounter hits_c;
    hits_c.ty = DataType(100);
    SedsRouter* router = router_with_clock({}, std::make_shared<std::atomic<uint64_t>>(0));

    const int32_t side_a = seds_router_add_side_packet(router, "A", 1, pkt_type_counter_cb, &hits_a, false);
    const int32_t side_b = seds_router_add_side_packet(router, "B", 1, pkt_type_counter_cb, &hits_b, false);
    const int32_t side_c = seds_router_add_side_packet(router, "C", 1, pkt_type_counter_cb, &hits_c, false);
    ASSERT_GE(side_a, 0);
    ASSERT_GE(side_b, 0);
    ASSERT_GE(side_c, 0);

    const DataEndpoint ep(101);
    auto discovery_b =
        discovery::build_discovery_announce("REMOTE_B", 0, std::span<const DataEndpoint>(&ep, 1)).value();
    auto discovery_c =
        discovery::build_discovery_announce("REMOTE_C", 1, std::span<const DataEndpoint>(&ep, 1)).value();
    EXPECT_TRUE(router->inner->rx_from_side(discovery_b, static_cast<size_t>(side_b)).is_ok());
    EXPECT_TRUE(router->inner->rx_from_side(discovery_c, static_cast<size_t>(side_c)).is_ok());

    EXPECT_EQ(seds_router_set_typed_route(router, -1, DataType(100).as_u32(), side_b, true), 0);
    EXPECT_EQ(seds_router_set_typed_route(router, -1, DataType(100).as_u32(), side_c, true), 0);
    EXPECT_EQ(seds_router_set_source_route_mode(router, -1, Seds_RSM_Fanout), 0);

    EXPECT_TRUE(router->inner->tx(f32_packet({1.0f, 2.0f, 3.0f}, 1)).is_ok());
    EXPECT_EQ(hits_a.hits.load(), 0u);
    EXPECT_EQ(hits_b.hits.load(), 1u);
    EXPECT_EQ(hits_c.hits.load(), 1u);

    EXPECT_EQ(seds_router_clear_typed_route(router, -1, DataType(100).as_u32(), side_b), 0);
    EXPECT_EQ(seds_router_clear_typed_route(router, -1, DataType(100).as_u32(), side_c), 0);

    EXPECT_TRUE(router->inner->tx(f32_packet({4.0f, 5.0f, 6.0f}, 2)).is_ok());
    EXPECT_EQ(hits_a.hits.load(), 0u);
    EXPECT_EQ(hits_b.hits.load() + hits_c.hits.load(), 4u);

    seds_router_free(router);
}

TEST_F(CApiRouterRoutes, PeriodicRunsDiscoveryAndQueueProcessing) {
    std::atomic<size_t> hits{0};
    SedsRouter* router = router_with_clock(endpoint_101_handler(), std::make_shared<std::atomic<uint64_t>>(0));
    const int32_t side_id = seds_router_add_side_packet(router, "NET", 3, pkt_counter_cb, &hits, false);
    ASSERT_GE(side_id, 0);

    EXPECT_EQ(seds_router_periodic_no_timesync(router, 0), 0);
    EXPECT_EQ(hits.load(), 2u);

    seds_router_free(router);
}

TEST_F(CApiRouterRoutes, ProfileCallbackPreservesPriorityThroughChunks) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    PriorityLog log;
    const char name[] = "PRIORITY_UPLINK";
    const int32_t side_id = seds_router_add_side_packed_profile_with_priority(
        router, name, sizeof(name) - 1, packed_priority_cb, &log, false, SEDS_SIDE_TRANSPORT_PROFILE_IPV6_LIKE, 24, 0,
        8);
    ASSERT_GE(side_id, 0);
    EXPECT_EQ(seds_router_announce_discovery(router), 0);
    EXPECT_EQ(seds_router_process_tx_queue(router), 0);
    {
        std::lock_guard<std::mutex> g(log.mu);
        const auto& p = log.priorities;
        ASSERT_GT(p.size(), 1u) << "discovery should be chunked";
        EXPECT_EQ(p.front(), 255);
        EXPECT_TRUE(std::all_of(p.begin(), p.end(), [](uint8_t v) { return v >= 254; }));
        EXPECT_NE(std::find(p.begin(), p.end(), 254), p.end())
            << "chunked schema transfer should yield to route discovery";
    }
    seds_router_free(router);
}

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
// Router half (the relay half waits for the relay C API port).
TEST_F(CApiRouterRoutes, LatestValueSetterValidatesHandlesSidesAndDisable) {
    const int32_t bad = status(TelemetryError::BadArg());
    EXPECT_EQ(seds_router_set_latest_value_side(nullptr, -1), bad);
    auto r = router::Router::new_with_clock(router::RouterConfig::make({}),
                                            std::make_unique<TestClock>(std::make_shared<std::atomic<uint64_t>>(0)));
    const auto side = r->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    SedsRouter* handle = wrap(r);
    EXPECT_EQ(seds_router_set_latest_value_side(handle, -2), bad);
    EXPECT_EQ(seds_router_set_latest_value_side(handle, 127), bad);
    EXPECT_EQ(seds_router_set_latest_value_side(handle, 126), bad);
    EXPECT_EQ(seds_router_set_latest_value_side(handle, static_cast<int32_t>(side)), 0);
    EXPECT_EQ(seds_router_set_latest_value_side(handle, -1), 0);
    delete handle;
}
#endif

TEST_F(CApiRouterRoutes, QueueEntryPointsValidateArguments) {
    const int32_t bad = status(TelemetryError::BadArg());
    const uint8_t byte = 0;
    EXPECT_EQ(seds_router_receive_packed(nullptr, &byte, 1), bad);
    EXPECT_EQ(seds_router_process_all_queues(nullptr), bad);
    EXPECT_EQ(seds_router_clear_queues(nullptr), bad);
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    EXPECT_EQ(seds_router_receive_packed(router, nullptr, 1), bad);
    EXPECT_EQ(seds_router_receive(router, nullptr), bad);
    EXPECT_EQ(seds_router_transmit_packed_message(router, nullptr, 0), bad);
    EXPECT_EQ(seds_router_transmit_packed_message_queue(router, nullptr, 0), bad);
    EXPECT_EQ(seds_router_rx_packed_packet_to_queue_isr(router, &byte, 0), bad);
    EXPECT_EQ(seds_router_rx_packed_packet_to_queue_from_side_isr(router, 0, nullptr, 1), bad);
    SedsPacketView view{};
    view.ty = 0xFFFF'FFF0u;
    EXPECT_EQ(seds_router_receive(router, &view), status(TelemetryError::InvalidType()));
    EXPECT_EQ(seds_router_transmit_message(router, &view), status(TelemetryError::InvalidType()));
    EXPECT_EQ(seds_router_clear_queues(router), 0);
    EXPECT_EQ(seds_router_clear_rx_queue(router), 0);
    EXPECT_EQ(seds_router_clear_tx_queue(router), 0);
    seds_router_free(router);
}

}  // namespace
