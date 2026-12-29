// Port of upstream src/tests/tests_extra.rs: its router-driving tests (queue
// clearing, local handler retries, the generic routing/receipt contract and
// TX failure reporting). The packet / wire_format tests of that file are in
// tests/unit/packet_test.cpp.
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "routing_relay_support.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::build_discovery_topology;
using discovery::TopologyBoardNode;
using router::EndpointHandler;

/// A shared string slot (`Arc<Mutex<String>>`).
struct StringSlot {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::string> value = std::make_shared<std::string>();
    std::string get() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *value;
    }
};

/// After calling `clear_queues`, no pending TX/RX items should be processed.
TEST(TxTestsExtra, ClearQueuesPreventsFurtherProcessing) {
    ensure_common_test_schema();
    // Transmit "bus" that counts frames sent.
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto tx = [tx_count](std::span<const uint8_t> bytes) -> Result<void> {
        EXPECT_FALSE(bytes.empty());
        tx_count->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    };

    // Local handler that counts receives.
    auto rx_count = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [rx_count](const Packet&) -> Result<void> {
        rx_count->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });

    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());
    r->add_side_packed("tx", tx);

    // Enqueue one TX and one RX
    const float tx_vals[] = {1.0f, 2.0f, 3.0f};
    const DataEndpoint tx_eps[] = {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")};
    const Packet pkt_tx = Packet::from_f32_slice(DataType::named("GPS_DATA"), tx_vals, tx_eps, 0).value();
    const float rx_vals[] = {4.0f, 5.0f, 6.0f};
    // only local to avoid extra TX during receive
    const DataEndpoint rx_eps[] = {DataEndpoint::named("SD_CARD")};
    const Packet pkt_rx = Packet::from_f32_slice(DataType::named("GPS_DATA"), rx_vals, rx_eps, 0).value();

    ASSERT_TRUE(r->tx_queue(pkt_tx).is_ok());
    ASSERT_TRUE(r->rx_queue(pkt_rx).is_ok());

    // Clearing should drop both queues before any processing.
    r->clear_queues();

    ASSERT_TRUE(r->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(tx_count->load(), 0u) << "should not TX after clear";
    EXPECT_EQ(rx_count->load(), 0u) << "should not RX after clear";
}

/// Verify local handler retry count matches `MAX_NUMBER_OF_RETRYS` (assumed
/// 3), and that the final error is a `HandlerError`.
TEST(TxTestsExtra, LocalHandlerRetryAttemptsAreThree) {
    ensure_common_test_schema();
    // This test assumes MAX_NUMBER_OF_RETRYS == 3 in router. If that constant
    // changes, update the expected count below.
    constexpr size_t EXPECTED_ATTEMPTS = 3;  // initial try + retries

    auto counter = std::make_shared<std::atomic<size_t>>(0);

    // A handler that always fails but bumps a counter on each attempt.
    auto failing = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [counter](const Packet&) -> Result<void> {
        counter->fetch_add(1, std::memory_order_seq_cst);
        return Err(TelemetryError::BadArg());
    });

    // Router with no TX (we only care about local handler invocation count).
    auto r = Router::new_with_clock(RouterConfig::make({failing}), zero_clock());

    // Build a valid packet addressed to the failing endpoint.
    const float vals[] = {1.0f, 2.0f, 3.0f};
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    const Packet pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 0).value();

    // Sending should surface a HandlerError after all retries.
    const Result<void> res = r->tx(pkt);
    ASSERT_TRUE(res.is_err()) << "expected HandlerError after retries, got Ok";
    EXPECT_EQ(res.error().kind(), TelemetryError::Kind::HandlerError)
        << "expected HandlerError after retries, got " << res.error().to_string();

    EXPECT_EQ(counter->load(), EXPECTED_ATTEMPTS) << "handler should be invoked exactly " << EXPECTED_ATTEMPTS << " times";
}

TEST(TxTestsExtra, OrdinaryApplicationNamesShareTheSameRoutingAndReceiptContract) {
    ensure_common_test_schema();

    // Merely naming an application type HEARTBEAT must not alter shortest
    // paths or suppress destination receipt tracking. Compare equal payload,
    // reliability, priority and endpoint contracts under arbitrary names.
    FrameLog seen_a;
    FrameLog seen_b;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId side_a = router->add_side_packed("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packed("B", seen_b.handler());
    const DataEndpoint endpoint = DataEndpoint::named("SD_CARD");
    std::optional<DataType> heartbeat_opt = DataType::try_named("HEARTBEAT");
    if (!heartbeat_opt) {
        auto registered = config::register_data_type_with_description(
            "HEARTBEAT", "test network heartbeat",
            MessageElement::Static(0, MessageDataType::NoData, MessageClass::Data),
            std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 255);
        ASSERT_TRUE(registered.is_ok()) << "register HEARTBEAT";
        heartbeat_opt = registered.value();
    }
    const DataType heartbeat = *heartbeat_opt;

    {
        const std::vector<TopologyBoardNode> boards = {TopologyBoardNode{"REMOTE_A", {endpoint}, {}, {}}};
        ASSERT_TRUE(router->rx_from_side(build_discovery_topology("REMOTE_A", 1, boards).value(), side_a).is_ok());
    }
    {
        const std::vector<TopologyBoardNode> boards = {TopologyBoardNode{"BRIDGE_B", {}, {}, {"REMOTE_B"}},
                                                       TopologyBoardNode{"REMOTE_B", {endpoint}, {}, {"BRIDGE_B"}}};
        ASSERT_TRUE(router->rx_from_side(build_discovery_topology("BRIDGE_B", 1, boards).value(), side_b).is_ok());
    }
    ASSERT_TRUE(router->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(
        router->tx(Packet::from_no_data(heartbeat, std::span<const DataEndpoint>(&endpoint, 1), 2).value()).is_ok());

    const std::pair<size_t, size_t> heartbeat_delivery{seen_a.len(), seen_b.len()};
    const size_t heartbeat_receipts = debug_end_to_end_tracked_count(*router);
    EXPECT_EQ(heartbeat_delivery, (std::pair<size_t, size_t>{1, 0})) << "ordinary types obey shortest paths";
    seen_a.clear();
    seen_b.clear();
    const MessageMeta metadata = config::get_message_meta(heartbeat);
    auto ordinary = config::register_data_type_with_description_and_e2e_encryption(
        "ARBITRARY_APPLICATION_PULSE", metadata.description.view(), metadata.element, metadata.endpoints.span(),
        metadata.reliable, metadata.priority, metadata.e2e_encryption);
    ASSERT_TRUE(ordinary.is_ok());
    ASSERT_TRUE(router->tx(Packet::from_no_data(ordinary.value(), std::span<const DataEndpoint>(&endpoint, 1), 3).value())
                    .is_ok());
    EXPECT_EQ((std::pair<size_t, size_t>{seen_a.len(), seen_b.len()}), heartbeat_delivery);
    EXPECT_EQ(debug_end_to_end_tracked_count(*router) - heartbeat_receipts, heartbeat_receipts)
        << "application names cannot disable the generic receipt contract";
}

/// Smoke test: TX failure should emit a `TelemetryError` packet to local
/// endpoints (exact string validated by more specific tests).
TEST(TxTestsExtra, TxFailureEmitsErrorToLocalEndpoints) {
    ensure_common_test_schema();
    // A transmitter that always fails.
    auto failing_tx = [](std::span<const uint8_t>) -> Result<void> { return Err(TelemetryError::Io("boom")); };

    // Capture what the local endpoint sees (should include a TelemetryError).
    StringSlot last_payload;
    auto capturing = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [last_payload](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::TELEMETRY_ERROR) {
            std::lock_guard<std::mutex> lock(*last_payload.mu);
            *last_payload.value = pkt.as_string();
        }
        return Ok();
    });

    auto r = Router::new_with_clock(RouterConfig::make({capturing}), zero_clock());
    r->add_side_packed("tx", failing_tx);

    // Include both a local and a non-local endpoint to force remote TX.
    const float vals[] = {1.0f, 2.0f, 3.0f};
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")};
    const Packet pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 7).value();

    const Result<void> res = r->tx(pkt);
    ASSERT_TRUE(res.is_err()) << "expected HandlerError from TX failure, got Ok";
    // TX path wraps as HandlerError
    EXPECT_EQ(res.error().kind(), TelemetryError::Kind::HandlerError)
        << "expected HandlerError from TX failure, got " << res.error().to_string();

    // Ensure something was captured (exact string is covered elsewhere)
    EXPECT_FALSE(last_payload.get().empty()) << "expected TelemetryError to be delivered locally after TX failure";
}

}  // namespace
}  // namespace sedsnet::routing_test
