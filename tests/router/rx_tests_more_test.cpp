// Port of upstream src/tests/tests_more.rs: its router-driving tests
// (packing/unpacking fast paths, direct receive, TelemetryError payload
// sizing and a zero-timeout drain of large queues). The packet / wire_format
// tests of that file are in tests/unit/packet_more_test.cpp, and
// encode_slice_le_u16_and_f64 is in tests/router/rx_logging_isr_test.cpp.
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "routing_relay_support.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;

/// Upstream `UnixClock` (src/tests/mod.rs): wall-clock milliseconds since
/// the Unix epoch.
class UnixClock final : public router::Clock {
public:
    uint64_t now_ms() const override {
        const auto since_the_epoch = std::chrono::system_clock::now().time_since_epoch();
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(since_the_epoch).count());
    }
};

Packet gps(std::initializer_list<float> vals, std::initializer_list<DataEndpoint> eps, uint64_t ts) {
    return Packet::from_f32_slice(DataType::named("GPS_DATA"), std::span<const float>(vals.begin(), vals.size()),
                                  std::span<const DataEndpoint>(eps.begin(), eps.size()), ts)
        .value();
}

/// If only `Packed` handlers exist, the router must not unpack the payload
/// and just pass the raw bytes.
TEST(RxTestsMore, PackedOnlyHandlersDoNotUnpack) {
    ensure_common_test_schema();
    const Packet pkt = gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD")}, 123);
    const auto wire = wire_format::pack_packet(pkt);

    auto called = std::make_shared<std::atomic<size_t>>(0);
    const size_t header = wire_format::header_size_bytes(pkt);
    auto handler = EndpointHandler::new_packed_handler(DataEndpoint::named("SD_CARD"),
                                                       [called, header](std::span<const uint8_t> bytes) -> Result<void> {
                                                           EXPECT_GE(bytes.size(), header);
                                                           called->fetch_add(1, std::memory_order_seq_cst);
                                                           return Ok();
                                                       });

    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());
    ASSERT_TRUE(r->rx_packed(wire).is_ok());
    EXPECT_EQ(called->load(), 1u);
}

/// When mixing `Packet` and `Packed` handlers, ensure unpacking happens only
/// once and each endpoint handler is invoked exactly once.
TEST(RxTestsMore, PacketHandlersTriggerSingleUnpackAndFanOut) {
    ensure_common_test_schema();
    const Packet pkt = gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}, 5);
    const auto wire = wire_format::pack_packet(pkt);

    auto packet_called = std::make_shared<std::atomic<size_t>>(0);
    auto packed_called = std::make_shared<std::atomic<size_t>>(0);

    auto packet_h = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [packet_called](const Packet&) -> Result<void> {
        packet_called->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });
    auto packed_h = EndpointHandler::new_packed_handler(DataEndpoint::named("RADIO"),
                                                        [packed_called](std::span<const uint8_t>) -> Result<void> {
                                                            packed_called->fetch_add(1, std::memory_order_seq_cst);
                                                            return Ok();
                                                        });

    auto r = Router::new_with_clock(RouterConfig::make({packet_h, packed_h}), zero_clock());

    ASSERT_TRUE(r->rx_packed(wire).is_ok());
    EXPECT_EQ(packet_called->load(), 1u);
    EXPECT_EQ(packed_called->load(), 1u);
}

/// If all addressed endpoints are local `Packet` handlers, the router should
/// avoid serializing at all and never call TX.
TEST(RxTestsMore, SendAvoidsPackingWhenOnlyLocalPacketHandlersExist) {
    ensure_common_test_schema();
    auto tx_called = std::make_shared<std::atomic<size_t>>(0);
    auto tx = [tx_called](std::span<const uint8_t> bytes) -> Result<void> {
        if (packed_frame_type(bytes) == DataType::named("GPS_DATA")) tx_called->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    };

    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [hits](const Packet& pkt) -> Result<void> {
        EXPECT_TRUE(pkt.validate().is_ok());
        hits->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });

    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());
    r->add_side_packed("tx", tx);
    ASSERT_TRUE(r->tx(gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD")}, 0)).is_ok());

    EXPECT_EQ(tx_called->load(), 0u);
    EXPECT_EQ(hits->load(), 1u);
}

/// `Router::receive` for a direct packet should invoke any matching local
/// packet handlers exactly once.
TEST(RxTestsMore, ReceiveDirectPacketInvokesHandlers) {
    ensure_common_test_schema();
    auto called = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [called](const Packet&) -> Result<void> {
        called->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });

    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());
    ASSERT_TRUE(r->rx(gps({0.5f, 0.5f, 0.5f}, {DataEndpoint::named("SD_CARD")}, 0)).is_ok());

    EXPECT_EQ(called->load(), 1u);
}

/// Ensure the router's internal TelemetryError payload is truncated to meta
/// size and doesn't grow without bound.
TEST(RxTestsMore, ErrorPayloadIsTruncatedToMetaSize) {
    ensure_common_test_schema();
    auto failing_tx = [](std::span<const uint8_t>) -> Result<void> { return Err(TelemetryError::Io("boom")); };

    auto mu = std::make_shared<std::mutex>();
    auto captured = std::make_shared<std::string>();
    auto handler = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [mu, captured](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::TELEMETRY_ERROR) {
            std::lock_guard<std::mutex> lock(*mu);
            *captured = pkt.as_string();
        }
        return Ok();
    });

    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());
    r->add_side_packed("tx", failing_tx);
    (void)r->tx(gps({1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}, 1));

    std::string s;
    {
        std::lock_guard<std::mutex> lock(*mu);
        s = *captured;
    }
    EXPECT_FALSE(s.empty());
    EXPECT_LT(s.size(), 8'192u);
}

/// With a large number of TX and RX items,
/// `process_all_queues_with_timeout(0)` must flush all TX and deliver all
/// packets to handlers.
TEST(RxTestsMore, ProcessAllQueuesTimeoutZeroHandlesLargeQueues) {
    ensure_common_test_schema();
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto tx = [tx_count](std::span<const uint8_t> bytes) -> Result<void> {
        if (packed_frame_type(bytes) == DataType::named("GPS_DATA")) tx_count->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    };

    auto rx_count = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [rx_count](const Packet&) -> Result<void> {
        rx_count->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });

    // This tests a complete zero-timeout drain, not eviction. Reserve room
    // for all samples, the process-wide schema and recent-ID cache growth;
    // bounded-pressure admission has separate tests.
    const size_t budget = router::sat_add(config::schema_bytes_used(), 256 * 1024);
    auto memory = config::RuntimeMemoryConfig::make(budget, 16, 512, 1.5);
    ASSERT_TRUE(memory.is_ok());
    auto cfg = RouterConfig::make({handler}).with_memory_config(memory.value());
    ASSERT_TRUE(cfg.is_ok());
    auto router = Router::new_with_clock(std::move(cfg).value(), std::make_unique<UnixClock>());
    router->add_side_packed("tx", tx);

    // Enqueue many TX and RX items with unique payloads/timestamps.
    constexpr size_t N = 200;
    for (size_t i = 0; i < N; ++i) {
        const float base_tx = 1.0f + static_cast<float>(i) * 0.01f;
        const float tx_vals[] = {base_tx, 2.0f, 3.0f};
        ASSERT_TRUE(router->log_queue<float>(DataType::named("GPS_DATA"), tx_vals).is_ok());

        ASSERT_TRUE(router
                        ->rx_queue(gps({9.0f + static_cast<float>(i) * 0.01f, 8.0f, 7.0f},
                                       {DataEndpoint::named("SD_CARD")}, static_cast<uint64_t>(i)))
                        .is_ok());
    }

    const auto [queued_rx, queued_tx, queued_recent] = debug_queue_lengths(*router);
    (void)queued_recent;
    EXPECT_EQ(queued_rx, N) << "all RX samples must be admitted for this drain test";
    EXPECT_GE(queued_tx, N) << "all application TX samples must be admitted";
    EXPECT_LE(debug_shared_queue_bytes_used(*router), budget) << "shared queue budget should cap retained queued bytes";

    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());

    EXPECT_EQ(tx_count->load(), N) << "all queued GPS TX should flush";
    EXPECT_EQ(rx_count->load(), N + queued_rx)
        << "each retained GPS TX local delivery + retained RX packet should invoke handler";
}

}  // namespace
}  // namespace sedsnet::routing_test
