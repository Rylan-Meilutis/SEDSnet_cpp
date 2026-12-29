// Port of src/tests/handler_failure_tests.rs: handler failures and how they
// generate and route `TELEMETRY_ERROR` packets.
#include "tx_support.hpp"

#include "diag_text.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;

/// Pick any valid `DataType` from the enum range for generic tests.
DataType pick_any_type() {
    for (uint32_t i = 0; i <= MAX_VALUE_DATA_TYPE; ++i) {
        if (auto ty = DataType::try_from_u32(i)) return *ty;
    }
    // "No usable DataType found for tests"
    std::abort();
}

/// A zeroed payload of valid length for the given type.
sedsnet::SharedSlice<uint8_t> payload_for(DataType ty) { return bytes_of(std::vector<uint8_t>(test_payload_len_for(ty), 0)); }

std::string debug_error(const TelemetryError& e) {
    std::string out;
    diag_text::push_debug_error(out, e);
    return out;
}

/// Rust `{:?}` of a `&str`.
std::string debug_str(std::string_view s) { return "\"" + std::string(s) + "\""; }

// If a local handler fails, other local endpoints get the original packet,
// and a `TELEMETRY_ERROR` packet with the right text is sent.
TEST(TxHandlerFailure, LocalHandlerFailureSendsErrorPacketToOtherLocals) {
    sedsnet::test::ensure_common_test_schema();
    const DataType ty = pick_any_type();
    const uint64_t ts = 42;
    const DataEndpoint failing_ep = DataEndpoint::named("SD_CARD");
    const DataEndpoint other_ep = DataEndpoint::TELEMETRY_ERROR;

    auto recv_count = std::make_shared<std::atomic<size_t>>(0);
    auto last_payload = std::make_shared<std::pair<std::mutex, std::string>>();

    auto failing = EndpointHandler::new_packet_handler(
        failing_ep, [](const Packet&) -> Result<void> { return Err(TelemetryError::BadArg()); });
    auto capturing =
        EndpointHandler::new_packet_handler(other_ep, [recv_count, last_payload](const Packet& pkt) -> Result<void> {
            if (pkt.data_type() == DataType::TELEMETRY_ERROR) {
                std::lock_guard<std::mutex> lk(last_payload->first);
                last_payload->second = pkt.as_string();
            }
            recv_count->fetch_add(1);
            return Ok();
        });

    auto router = Router::new_with_clock(RouterConfig::make({failing, capturing}), StepClock::new_default_box());

    const DataEndpoint eps[] = {failing_ep, other_ep};
    auto pkt = Packet::make(ty, eps, config::DEVICE_IDENTIFIER, ts, payload_for(ty));
    ASSERT_TRUE(pkt.is_ok());

    handle_errors(router->tx(pkt.value()));

    EXPECT_GE(recv_count->load(), 1u) << "capturing handler should have been invoked at least once";

    // Verify exact payload text produced by handle_callback_error(Some(dest), e)
    const std::string expected =
        "{Type: SEDSNET_ERROR, Data Size: 69, Sender: TEST_PLATFORM, Endpoints: [SEDSNET_ERROR], Timestamp: 0 (0s "
        "000ms), Error: (\"Handler for endpoint " +
        failing_ep.debug_string() + " failed on device " + debug_str(config::DEVICE_IDENTIFIER) + ": " +
        debug_error(TelemetryError::BadArg()) + "\")}";
    std::lock_guard<std::mutex> lk(last_payload->first);
    EXPECT_EQ(last_payload->second, expected) << "mismatch in TelemetryError payload text";
}

// If the TX callback fails, a `TELEMETRY_ERROR` is generated, delivered to
// all local endpoints, and the error text matches expectation.
TEST(TxHandlerFailure, TxFailureSendsErrorPacketToAllLocalEndpoints) {
    sedsnet::test::ensure_common_test_schema();
    const DataType ty = pick_any_type();
    const uint64_t ts = 31415;

    // One local endpoint (to receive error), one "remote" endpoint (not in handlers)
    const DataEndpoint local_ep = DataEndpoint::named("SD_CARD");
    const DataEndpoint remote_ep = DataEndpoint::named("RADIO");

    auto saw_error = std::make_shared<std::atomic<size_t>>(0);
    auto last_payload = std::make_shared<std::pair<std::mutex, std::string>>();

    auto capturing =
        EndpointHandler::new_packet_handler(local_ep, [saw_error, last_payload](const Packet& pkt) -> Result<void> {
            if (pkt.data_type() == DataType::TELEMETRY_ERROR) {
                {
                    std::lock_guard<std::mutex> lk(last_payload->first);
                    last_payload->second = pkt.as_string();
                }
                saw_error->fetch_add(1);
            }
            return Ok();
        });

    auto router = Router::new_with_clock(RouterConfig::make({capturing}), StepClock::new_default_box());
    router->add_side_packed("tx", [](std::span<const uint8_t>) -> Result<void> { return Err(TelemetryError::Io("boom")); });

    // include both a local and a non-local endpoint so any_remote == true
    const DataEndpoint eps[] = {local_ep, remote_ep};
    auto pkt = Packet::make(ty, eps, "router_test", ts, payload_for(ty));
    ASSERT_TRUE(pkt.is_ok());

    handle_errors(router->tx(pkt.value()));

    EXPECT_GE(saw_error->load(), 1u) << "local handler should have received TelemetryError after TX failures";

    // Exact text from handle_callback_error(None, e)
    const std::string expected =
        "{Type: SEDSNET_ERROR, Data Size: 55, Sender: TEST_PLATFORM, Endpoints: [SD_CARD], Timestamp: 0 (0s 000ms), "
        "Error: (\"TX Handler failed on device " +
        debug_str(config::DEVICE_IDENTIFIER) + ": " + debug_error(TelemetryError::Io("boom")) + "\")}";
    std::lock_guard<std::mutex> lk(last_payload->first);
    EXPECT_EQ(last_payload->second, expected) << "mismatch in TelemetryError payload text";
}

TEST(TxHandlerFailure, RemoteOnlyTxFailureIsBoundedAndNotReportedOverFailedSide) {
    sedsnet::test::ensure_common_test_schema();
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(RouterConfig(), StepClock::new_default_box());
    router->add_side_packed("failed", [attempts](std::span<const uint8_t>) -> Result<void> {
        attempts->fetch_add(1);
        return Err(TelemetryError::Io("transport unavailable"));
    });

    const DataType ty = pick_any_type();
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    auto packet = Packet::make(ty, eps, "isolated_board", 0, payload_for(ty));
    ASSERT_TRUE(packet.is_ok());

    EXPECT_TRUE(router->tx(packet.value()).is_err());
    EXPECT_EQ(attempts->load(), config::MAX_HANDLER_RETRIES)
        << "a failed transport must not recursively transmit its own error report";
}

}  // namespace
