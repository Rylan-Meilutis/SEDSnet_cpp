// Port of upstream src/tests/router_tests/mod.rs (its #[test] functions).
#include <atomic>
#include <mutex>

#include "routing_discovery_helpers.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;

Packet gps_packet(std::initializer_list<DataEndpoint> endpoints, uint64_t ts) {
    const float vals[] = {1.0f, 2.0f, 3.0f};
    const std::vector<DataEndpoint> eps(endpoints);
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

TEST(RoutingRouterTestsDeathTest, UserCannotRegisterDiscoveryEndpointHandler) {
    // should_panic(expected = "reserved internal endpoint handlers must not be user-registered")
    EXPECT_DEATH((void)EndpointHandler::new_packet_handler(
                     DataEndpoint::DISCOVERY, [](const Packet&) -> Result<void> { return Ok(); }),
                 "");
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(RoutingRouterTestsDeathTest, UserCannotRegisterTimesyncEndpointHandler) {
    EXPECT_DEATH((void)EndpointHandler::new_packet_handler(
                     DataEndpoint::TIME_SYNC, [](const Packet&) -> Result<void> { return Ok(); }),
                 "");
}
#endif

/// Receiving a packet that includes at least one non-local endpoint should
/// cause the router to forward it by default.
TEST(RoutingRouterTests, RelayModeRetransmitsWhenRemoteEndpointPresent) {
    ensure_common_test_schema();
    static std::atomic<size_t> TX_CALLS{0};

    // Local handler on SD_CARD so the router considers SD_CARD "local".
    auto local_calls = std::make_shared<std::atomic<size_t>>(0);
    auto sd_handler = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"),
                                                          [local_calls](const Packet&) -> Result<void> {
                                                              local_calls->fetch_add(1);
                                                              return Ok();
                                                          });

    auto router = Router::new_with_clock(RouterConfig::make({sd_handler}), StepClock::new_default_box());
    router->add_side_packed("tx", [](std::span<const uint8_t>) -> Result<void> {
        TX_CALLS.fetch_add(1);
        return Ok();
    });

    // Include one local + one remote endpoint.
    const Packet pkt = gps_packet({DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}, 0);
    ASSERT_TRUE(router->rx(pkt).is_ok());

    // Local handler should fire once.
    EXPECT_EQ(local_calls->load(), 1u);
    // Default routing should transmit once.
    EXPECT_EQ(TX_CALLS.load(), 1u);
}

TEST(RoutingRouterTests, QueuedPackedIngressRetriesSideTxAndRelaysBetweenRouterSides) {
    ensure_common_test_schema();
    struct TxState {
        std::atomic<size_t> attempts{0};
        std::mutex mu;
        std::vector<std::vector<uint8_t>> delivered;
    };

    auto router = Router::new_with_clock(RouterConfig{}, StepClock::new_default_box());
    auto tx_state = std::make_shared<TxState>();

    const RouterSideId side_a = router->add_side_packed_with_options("can", drop_frames(), reliable_side());
    router->add_side_packed_with_options(
        "uart",
        [tx_state](std::span<const uint8_t> bytes) -> Result<void> {
            const size_t attempt = tx_state->attempts.fetch_add(1);
            if (attempt == 0) return Err(TelemetryError::Io("busy"));
            std::lock_guard<std::mutex> lock(tx_state->mu);
            tx_state->delivered.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        reliable_side());

    const Packet pkt = gps_packet({DataEndpoint::named("RADIO")}, 7);
    const auto wire = wire_format::pack_packet(pkt);

    ASSERT_TRUE(router->rx_packed_queue_from_side(wire, side_a).is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());

    std::vector<std::vector<uint8_t>> delivered;
    {
        std::lock_guard<std::mutex> lock(tx_state->mu);
        delivered = tx_state->delivered;
    }
    EXPECT_GE(tx_state->attempts.load(), 2u);
    EXPECT_EQ(count_packed_frames_of_type(delivered, DataType::named("GPS_DATA")), 1u);
    ASSERT_FALSE(delivered.empty());
    EXPECT_FALSE(delivered[0].empty());
}

/// Explicit route disables should suppress remote forwarding.
TEST(RoutingRouterTests, DisabledRoutePreventsRetransmitOnReceive) {
    ensure_common_test_schema();
    static std::atomic<size_t> TX_CALLS{0};

    auto router = Router::new_with_clock(RouterConfig::make({noop_packet_handler(DataEndpoint::named("SD_CARD"))}),
                                         StepClock::new_default_box());
    const RouterSideId side = router->add_side_packed("tx", [](std::span<const uint8_t>) -> Result<void> {
        TX_CALLS.fetch_add(1);
        return Ok();
    });
    ASSERT_TRUE(router->set_route(std::nullopt, side, false).is_ok());

    const Packet pkt = gps_packet({DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}, 0);
    ASSERT_TRUE(router->rx(pkt).is_ok());

    EXPECT_EQ(TX_CALLS.load(), 0u);
}

/// Receiving the exact same packed packet twice should be deduped and only
/// delivered to local handlers once.
TEST(RoutingRouterTests, ReceiveDedupesIdenticalPackedFrames) {
    ensure_common_test_schema();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto sd_handler = EndpointHandler::new_packed_handler(DataEndpoint::named("SD_CARD"),
                                                          [hits](std::span<const uint8_t>) -> Result<void> {
                                                              hits->fetch_add(1);
                                                              return Ok();
                                                          });

    auto router = Router::new_with_clock(RouterConfig::make({sd_handler}), StepClock::new_default_box());

    const Packet pkt = gps_packet({DataEndpoint::named("SD_CARD")}, 0);
    const auto bytes = wire_format::pack_packet(pkt);

    ASSERT_TRUE(router->rx_packed(bytes).is_ok());
    ASSERT_TRUE(router->rx_packed(bytes).is_ok());

    EXPECT_EQ(hits->load(), 1u);
}

/// When only a packed handler exists for an endpoint, `rx_packed` should
/// still deliver the raw bytes.
TEST(RoutingRouterTests, RxPackedDeliversToPackedHandlers) {
    ensure_common_test_schema();
    auto seen = std::make_shared<std::optional<std::vector<uint8_t>>>();
    auto sd_handler = EndpointHandler::new_packed_handler(DataEndpoint::named("SD_CARD"),
                                                          [seen](std::span<const uint8_t> b) -> Result<void> {
                                                              *seen = std::vector<uint8_t>(b.begin(), b.end());
                                                              return Ok();
                                                          });

    auto router = Router::new_with_clock(RouterConfig::make({sd_handler}), StepClock::new_default_box());

    const Packet pkt = gps_packet({DataEndpoint::named("SD_CARD")}, 0);
    const auto bytes = wire_format::pack_packet(pkt);

    ASSERT_TRUE(router->rx_packed(bytes).is_ok());
    ASSERT_TRUE(seen->has_value()) << "no bytes delivered";
    EXPECT_EQ(**seen, to_vec(bytes));
}

}  // namespace
}  // namespace sedsnet::routing_test
