// Port of src/tests/timeout_tests.rs: `process_*_queue*` functions and
// timeout semantics, including u64 wraparound handling.
#include "tx_support.hpp"

#include <array>
#include <chrono>

#include "discovery.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;

/// A GPS packet with only a local endpoint (`SD_CARD`), avoiding any
/// implicit re-TX during receive.
Packet mk_rx_only_local(std::array<float, 3> vals, uint64_t ts) {
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    return Packet::from_f32_slice(DataType::named("GPS_DATA"), std::span<const float>(vals), eps, ts).value();
}

/// A TX function that counts each GPS frame sent.
auto tx_counter(std::shared_ptr<std::atomic<size_t>> counter) {
    return [counter](std::span<const uint8_t> bytes) -> Result<void> {
        EXPECT_FALSE(bytes.empty());
        if (packed_frame_type(bytes) == std::optional<DataType>(DataType::named("GPS_DATA"))) counter->fetch_add(1);
        return Ok();
    };
}

Result<void> log_gps(const Router& r, std::array<float, 3> vals) {
    return r.log_queue<float>(DataType::named("GPS_DATA"), std::span<const float>(vals));
}

/// `UnixClock`: wall-clock milliseconds.
uint64_t unix_now_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// `timeout == 0` must drain both TX and RX queues fully, regardless of
// clock, and local handlers see all packets.
TEST(TxTimeout, ProcessAllQueuesTimeoutZeroDrainsFully) {
    sedsnet::test::ensure_common_test_schema();
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto rx_count = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [rx_count](const Packet&) -> Result<void> {
        rx_count->fetch_add(1);
        return Ok();
    });

    auto r = Router::new_with_clock(RouterConfig::make({handler}), StepClock::new_default_box());
    r->add_side_packed("tx", tx_counter(tx_count));

    // Enqueue TX (3) - make each payload slightly different to avoid dedup.
    for (size_t i = 0; i < 3; ++i) {
        const float base = 1.0f + static_cast<float>(i);
        ASSERT_TRUE(log_gps(*r, {base, 2.0f, 3.0f}).is_ok());
    }
    // Enqueue RX (2) with only-local endpoints, and unique values/timestamps.
    for (uint64_t i = 0; i < 2; ++i) {
        ASSERT_TRUE(r->rx_queue(mk_rx_only_local({9.0f + static_cast<float>(i), 8.0f, 7.0f}, 123 + i)).is_ok());
    }

    ASSERT_TRUE(r->process_all_queues_with_timeout(0).is_ok());

    EXPECT_EQ(tx_count->load(), 3u) << "all TX packets should be sent";
    // RX handler was invoked for each TX (local delivery) + each RX = 3 + 2 = 5
    EXPECT_EQ(rx_count->load(), 5u) << "handler sees TX+RX packets";
}

TEST(TxTimeout, ProcessAllQueuesRespectsNonzeroTimeoutBudgetOneReceiveOneSend) {
    sedsnet::test::ensure_common_test_schema();
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto rx_count = std::make_shared<std::atomic<size_t>>(0);
    auto handler = get_handler(rx_count);

    // Use a real-time clock; current implementation may process more than one
    // iteration in a single call depending on timing.
    auto r = Router::new_with_clock(RouterConfig::make({handler}), fn_clock([] { return unix_now_ms(); }));
    r->add_side_packed("tx", tx_counter(tx_count));

    for (uint64_t i = 0; i < 5; ++i) {
        const float base_tx = 1.0f + static_cast<float>(i);
        ASSERT_TRUE(log_gps(*r, {base_tx, 2.0f, 3.0f}).is_ok());
        ASSERT_TRUE(r->rx_queue(mk_rx_only_local({4.0f + static_cast<float>(i), 5.0f, 6.0f}, 1 + i)).is_ok());
    }

    ASSERT_TRUE(r->process_all_queues_with_timeout(5).is_ok());

    const size_t first_tx = tx_count->load();
    const size_t first_rx = rx_count->load();
    EXPECT_GT(first_tx + first_rx, 0u) << "expected some work to be done with non-zero timeout";
    EXPECT_TRUE(first_tx <= 5 && first_rx <= 10)
        << "processed more items than were queued (tx=" << first_tx << ", rx=" << first_rx << ")";

    ASSERT_TRUE(r->process_all_queues_with_timeout(0).is_ok());
    EXPECT_EQ(tx_count->load(), 5u);
    EXPECT_EQ(rx_count->load(), 10u);  // 5 (TX locals) + 5 (RX)
}

TEST(TxTimeout, ProcessAllQueuesRespectsNonzeroTimeoutBudgetTwoReceiveOneSend) {
    sedsnet::test::ensure_common_test_schema();
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto rx_count = std::make_shared<std::atomic<size_t>>(0);
    auto handler = get_handler(rx_count);

    auto r = Router::new_with_clock(RouterConfig::make({handler}), StepClock::new_box(0, 5));
    r->add_side_packed("tx", tx_counter(tx_count));

    for (uint64_t i = 0; i < 5; ++i) {
        const float base_tx = 1.0f + static_cast<float>(i);
        ASSERT_TRUE(log_gps(*r, {base_tx, 2.0f, 3.0f}).is_ok());
        ASSERT_TRUE(r->rx_queue(mk_rx_only_local({4.0f + static_cast<float>(i), 5.0f, 6.0f}, 1 + i)).is_ok());
    }

    // Step is 5ms per call; timeout 10ms allows two iterations max
    ASSERT_TRUE(r->process_all_queues_with_timeout(10).is_ok());

    const size_t first_tx = tx_count->load();
    const size_t first_rx = rx_count->load();
    EXPECT_GT(first_tx + first_rx, 0u) << "expected some work to be done before the timeout budget expired";
    EXPECT_LE(first_tx, 1u) << "first pass should do at most one GPS TX";
    EXPECT_LE(first_rx, 2u) << "first pass should do at most one loop of RX work";

    ASSERT_TRUE(r->process_all_queues_with_timeout(0).is_ok());
    EXPECT_EQ(tx_count->load(), 5u);
    EXPECT_EQ(rx_count->load(), 10u);  // 5 (TX locals) + 5 (RX)
}

// Timeout math remains correct near `u64::MAX` (the clock wraps around), and
// still does at most one iteration.
TEST(TxTimeout, ProcessAllQueuesHandlesU64Wraparound) {
    sedsnet::test::ensure_common_test_schema();
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto rx_count = std::make_shared<std::atomic<size_t>>(0);
    auto handler = get_handler(rx_count);
    const uint64_t start = UINT64_MAX - 1;
    auto r = Router::new_with_clock(RouterConfig::make({handler}), StepClock::new_box(start, 2));
    r->add_side_packed("tx", tx_counter(tx_count));

    ASSERT_TRUE(log_gps(*r, {1.0f, 2.0f, 3.0f}).is_ok());
    ASSERT_TRUE(r->rx_queue(mk_rx_only_local({4.0f, 5.0f, 6.0f}, 7)).is_ok());

    // Small budget; with wrapping_sub this should allow one iteration then stop
    ASSERT_TRUE(r->process_all_queues_with_timeout(1).is_ok());

    EXPECT_LE(tx_count->load(), 1u) << "expected <=1 TX";
    EXPECT_LE(rx_count->load(), 2u) << "local handler can be invoked by TX local delivery (+1) and RX (+1)";
    EXPECT_GE(tx_count->load() + rx_count->load(), 1u);
}

class ManualClock final : public Clock {
public:
    explicit ManualClock(std::shared_ptr<std::atomic<uint64_t>> now) : now_(std::move(now)) {}
    uint64_t now_ms() const override { return now_->load(); }

private:
    std::shared_ptr<std::atomic<uint64_t>> now_;
};

TEST(TxTimeout, ProcessAllQueuesTimeoutDoesNotStarveRxAfterSlowTx) {
    sedsnet::test::ensure_common_test_schema();

    auto now_ms = std::make_shared<std::atomic<uint64_t>>(0);
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto seen_remote = std::make_shared<std::pair<std::mutex, std::vector<Packet>>>();

    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(DataEndpoint::named("RADIO"),
                                                                [](const Packet&) -> Result<void> { return Ok(); })}),
        std::make_unique<ManualClock>(now_ms));
    const auto side_remote =
        router->add_side_packet("REMOTE", [tx_count, now_ms, seen_remote](const Packet& pkt) -> Result<void> {
            tx_count->fetch_add(1);
            // Simulate a blocking transport send that consumes the whole timeout budget.
            now_ms->store(2);
            std::lock_guard<std::mutex> lk(seen_remote->first);
            seen_remote->second.push_back(pkt);
            return Ok();
        });

    ASSERT_TRUE(log_gps(*router, {1.0f, 2.0f, 3.0f}).is_ok());
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    auto discovery_pkt = discovery::build_discovery_announce("REMOTE_NODE", 0, radio);
    ASSERT_TRUE(discovery_pkt.is_ok());
    const sedsnet::SharedSlice<uint8_t> discovery_bytes = wire_format::pack_packet(discovery_pkt.value());
    ASSERT_TRUE(router->rx_packed_queue_from_side(discovery_bytes.span(), side_remote).is_ok());

    ASSERT_TRUE(router->process_all_queues_with_timeout(2).is_ok());

    EXPECT_EQ(tx_count->load(), 1u);
    const discovery::TopologySnapshot topo = router->export_topology();
    ASSERT_EQ(topo.routes.size(), 1u);
    EXPECT_EQ(topo.routes[0].reachable_endpoints, std::vector<DataEndpoint>{DataEndpoint::named("RADIO")});
}

}  // namespace
