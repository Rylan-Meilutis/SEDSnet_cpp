// Port of upstream tests/rust-system-test/single_threaded_test.rs.
//
// Upstream builds this file as the `rust_single_threaded_test` test target
// with `required-features = ["std", "timesync"]`, against the public crate.
#include "system_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <cstdio>
#include <string>

#include "relay.hpp"

namespace sedsnet::system_test {
namespace {

using router::EndpointHandler;
using router::Router;
using router::RouterConfig;

/// `env_usize`: the variable parsed as an unsigned integer, else `fallback`.
size_t env_usize(const char* name, size_t fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return fallback;
    size_t value = 0;
    for (const char* p = raw; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return fallback;
        const size_t digit = static_cast<size_t>(*p - '0');
        if (value > (SIZE_MAX - digit) / 10) return fallback;
        value = value * 10 + digit;
    }
    return value;
}

/// Simulated node in the Rust system test (single-threaded).
struct SimNode {
    std::shared_ptr<Router> router;
    std::shared_ptr<std::atomic<size_t>> radio_hits;
    std::shared_ptr<std::atomic<size_t>> sd_hits;
};

using BusMsg = std::pair<size_t, std::vector<uint8_t>>;
using Bus = Channel<BusMsg>;
constexpr size_t FROM_RELAY = SIZE_MAX;  // `usize::MAX`

void expect_ok(const Result<void>& r, const char* what) {
    if (r.is_err()) {
        std::fprintf(stderr, "%s: %s\n", what, r.error().to_string().c_str());
        std::abort();
    }
}

/// One bus delivery to `node`, retrying once after draining its queues when
/// the priority queue is saturated (upstream's `TelemetryError::Io("priority
/// queue saturated")` arm).
void deliver_to_node(SimNode& node, const std::vector<uint8_t>& frame, const char* bus) {
    auto r = node.router->rx_packed_queue(frame);
    if (r.is_ok()) return;
    if (r.error().is(TelemetryError::Kind::Io, "priority queue saturated")) {
        expect_ok(node.router->process_all_queues_with_timeout(0), "process queues before retry failed");
        expect_ok(node.router->rx_packed_queue(frame), "rx_packed_queue retry failed");
        return;
    }
    std::fprintf(stderr, "%s: rx_packed_packet_to_queue failed: %s\n", bus, r.error().to_string().c_str());
    std::abort();
}

/// Drain both buses once and run the relay once.
///
/// This is intentionally "one pass": we call it repeatedly inside the main
/// loop and again in the final drain phase to converge all traffic.
void drain_buses_and_relay_once(std::vector<SimNode>& nodes, Bus& bus1_rx, Bus& bus2_rx, relay::Relay& relay,
                                relay::RelaySideId bus1_side_id, relay::RelaySideId bus2_side_id) {
    // bus1 has nodes 0 and 1
    while (auto msg = bus1_rx.try_recv()) {
        const auto& [from, frame] = *msg;
        for (size_t idx = 0; idx < nodes.size(); ++idx) {
            if (idx > 1) continue;     // only nodes 0 and 1 live on bus1
            if (idx == from) continue;  // no loopback to sender on this bus
            deliver_to_node(nodes[idx], frame, "bus1");
        }
        // Feed into relay from bus1 side (even if it came from relay,
        // dedupe in Relay will ignore duplicates).
        expect_ok(relay.rx_packed_from_side(bus1_side_id, frame), "bus1 -> relay failed");
    }

    // bus2 has node 2
    while (auto msg = bus2_rx.try_recv()) {
        const auto& [from, frame] = *msg;
        for (size_t idx = 0; idx < nodes.size(); ++idx) {
            if (idx != 2) continue;  // only node 2 lives on bus2
            if (idx == from) continue;
            deliver_to_node(nodes[idx], frame, "bus2");
        }
        expect_ok(relay.rx_packed_from_side(bus2_side_id, frame), "bus2 -> relay failed");
    }

    // Let relay fan out whatever it has queued (both RX and TX).
    expect_ok(relay.process_all_queues_with_timeout(0), "relay process_all_queues_with_timeout failed");
}

/// Single-threaded stress test to profile router + relay performance.
///
/// This is intentionally heavy; run it explicitly (e.g. under a profiler).
TEST(SystemSingleThreaded, SingleThreadedRouterStress) {
    ensure_common_test_schema();
    // ---------- 1) Two buses + Relay ----------
    auto bus1 = std::make_shared<Bus>();
    auto bus2 = std::make_shared<Bus>();

    // Relay bridges bus1 <-> bus2.
    relay::Relay relay(zero_clock());
    // from = usize::MAX so we never skip this in bus1 delivery
    const auto bus1_side_id = relay.add_side_packed("bus1", [bus1](std::span<const uint8_t> bytes) -> Result<void> {
        bus1->send({FROM_RELAY, to_vec(bytes)});
        return Ok();
    });
    const auto bus2_side_id = relay.add_side_packed("bus2", [bus2](std::span<const uint8_t> bytes) -> Result<void> {
        bus2->send({FROM_RELAY, to_vec(bytes)});
        return Ok();
    });

    // ---------- 2) Build nodes (same topology as threaded test) ----------
    // Node 0: "Radio Board" (radio_hits via Radio endpoint) on bus1
    // Node 1: "Flight Controller Board" (sd_hits via SdCard endpoint) on bus1
    // Node 2: "Power Board" (no local endpoints) on bus2
    std::vector<SimNode> nodes;
    for (size_t idx = 0; idx < 3; ++idx) {
        auto radio_hits = std::make_shared<std::atomic<size_t>>(0);
        auto sd_hits = std::make_shared<std::atomic<size_t>>(0);
        std::vector<EndpointHandler> handlers;
        if (idx == 0) handlers.push_back(make_counter_handler(DataEndpoint::named("RADIO"), radio_hits));
        if (idx == 1) handlers.push_back(make_counter_handler(DataEndpoint::named("SD_CARD"), sd_hits));

        auto local_bus = idx <= 1 ? bus1 : bus2;
        auto router = handlers.empty() ? Router::new_with_clock(RouterConfig(), zero_clock())
                                       : Router::new_with_clock(RouterConfig::make(std::move(handlers)), zero_clock());
        router->add_side_packed("bus", [local_bus, idx](std::span<const uint8_t> bytes) -> Result<void> {
            local_bus->send({idx, to_vec(bytes)});
            return Ok();
        });
        nodes.push_back(SimNode{router, radio_hits, sd_hits});
    }

    // ---------- 3) Stress loop: single-threaded send + route + relay ----------
    //
    // Each iteration:
    //   A: GPS
    //   B: GYRO + BARO
    //   C: BATTERY + MESSAGE
    // -> 5 packets / iteration, all with [SD_CARD, Radio] endpoints.
    const size_t repeats = env_usize("SEDSNET_SINGLE_THREADED_REPEATS", 1);
    const size_t iters = env_usize("SEDSNET_SINGLE_THREADED_ITERS", 10);
    constexpr size_t PACKETS_PER_ITER = 5;

    float gps_buf[8] = {};
    float gyro_buf[8] = {};
    float baro_buf[8] = {};
    float batt_buf[8] = {};
    const char* msg = "hello world!";

    for (size_t repeat_idx = 0; repeat_idx < repeats; ++repeat_idx) {
        for (size_t i = 0; i < iters; ++i) {
            const uint64_t seq_base = static_cast<uint64_t>(repeat_idx * iters + i);
            {
                make_series(std::span<float>(gps_buf, 3), 10.0f);
                ASSERT_TRUE(nodes[0]
                                .router->tx(make_packet(DataType::named("GPS_DATA"),
                                                        std::span<const float>(gps_buf, 3), seq_base))
                                .is_ok());
            }
            {
                make_series(std::span<float>(gyro_buf, 3), 0.5f);
                ASSERT_TRUE(nodes[1]
                                .router->tx(make_packet(DataType::named("GPS_DATA"),
                                                        std::span<const float>(gyro_buf, 3), seq_base + 10'000))
                                .is_ok());

                make_series(std::span<float>(baro_buf, 3), 101.3f);
                ASSERT_TRUE(nodes[1]
                                .router->tx(make_packet(DataType::named("GPS_DATA"),
                                                        std::span<const float>(baro_buf, 3), seq_base + 20'000))
                                .is_ok());
            }
            {
                make_series(std::span<float>(batt_buf, 2), 3.7f);
                ASSERT_TRUE(nodes[2]
                                .router->tx(make_packet(DataType::named("BATTERY_STATUS"),
                                                        std::span<const float>(batt_buf, 2), seq_base + 30'000))
                                .is_ok());

                ASSERT_TRUE(
                    nodes[2].router->tx(make_str_packet(DataType::TELEMETRY_ERROR, msg, seq_base + 40'000)).is_ok());
            }

            drain_buses_and_relay_once(nodes, *bus1, *bus2, relay, bus1_side_id, bus2_side_id);

            for (SimNode& node : nodes) {
                ASSERT_TRUE(node.router->process_all_queues_with_timeout(0).is_ok())
                    << "process_all_queues_with_timeout failed";
            }
        }
    }

    // ---------- 4) Final drain: repeat bus + relay + router passes ----------
    for (int pass = 0; pass < 10; ++pass) {
        drain_buses_and_relay_once(nodes, *bus1, *bus2, relay, bus1_side_id, bus2_side_id);
        for (SimNode& node : nodes) {
            ASSERT_TRUE(node.router->process_all_queues_with_timeout(0).is_ok())
                << "process_all_queues_with_timeout failed in final drain";
        }
    }

    // ---------- 5) Assertions (scaled by ITERS) ----------
    const size_t expected_total = repeats * iters * PACKETS_PER_ITER;

    const size_t a_radio = nodes[0].radio_hits->load();
    const size_t b_sd = nodes[1].sd_hits->load();
    const size_t c_radio = nodes[2].radio_hits->load();
    const size_t c_sd = nodes[2].sd_hits->load();

    std::printf(
        "single-threaded (with relay): repeats=%zu, iters=%zu, A.radio_hits=%zu, B.sd_hits=%zu, C.radio_hits=%zu, "
        "C.sd_hits=%zu\n",
        repeats, iters, a_radio, b_sd, c_radio, c_sd);

    EXPECT_GE(a_radio, expected_total) << "Radio Board hit count should be at least " << expected_total;
    EXPECT_GE(b_sd, expected_total) << "Flight Controller SD hit count should be at least " << expected_total;
    EXPECT_EQ(c_radio, 0u) << "Power Board must not have a radio handler";
    EXPECT_EQ(c_sd, 0u) << "Power Board must not have an SD handler";
}

}  // namespace
}  // namespace sedsnet::system_test

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
