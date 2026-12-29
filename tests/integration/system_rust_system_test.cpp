// Port of upstream tests/rust-system-test/rust_system_test.rs.
//
// Upstream builds this file as the `rust-system-test` test target with
// `required-features = ["std", "timesync"]`, against the public crate.
#include "system_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <cstdio>
#include <thread>

#include "discovery.hpp"
#include "relay.hpp"
#include "wire_format.hpp"

namespace sedsnet::system_test {
namespace {

using router::EndpointHandler;
using router::Router;
using router::RouterConfig;

/// A thread-safe `Arc<Mutex<Vec<Packet>>>`.
struct SeenPackets {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<Packet>> pkts = std::make_shared<std::vector<Packet>>();

    void push(const Packet& pkt) const {
        std::lock_guard<std::mutex> lock(*mu);
        pkts->push_back(pkt);
    }
    void clear() const {
        std::lock_guard<std::mutex> lock(*mu);
        pkts->clear();
    }
    size_t count(DataType ty) const {
        std::lock_guard<std::mutex> lock(*mu);
        return count_packets_of_type(*pkts, ty);
    }
};

/// `SharedClock { now_ms: Arc<AtomicU64> }`.
std::unique_ptr<router::Clock> shared_clock(std::shared_ptr<std::atomic<uint64_t>> now) {
    return router::make_fn_clock([now] { return now->load(std::memory_order_seq_cst); });
}

Packet gps_to_radio(uint64_t seq) {
    const float vals[3] = {static_cast<float>(seq), static_cast<float>(seq) + 1.0f, static_cast<float>(seq) + 2.0f};
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    return Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, std::span<const DataEndpoint>(&radio, 1), seq)
        .value();
}

Packet battery_failover_packet() {
    const float vals[2] = {7.0f, 8.0f};
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    return Packet::from_f32_slice(DataType::named("BATTERY_STATUS"), vals, std::span<const DataEndpoint>(&radio, 1),
                                  99)
        .value();
}

TEST(SystemRustSystem, RouterRuntimeRouteModesWorkInSystemFlow) {
    ensure_common_test_schema();
    auto now_ms = std::make_shared<std::atomic<uint64_t>>(0);
    SeenPackets seen_a;
    SeenPackets seen_b;

    auto router = Router::new_with_clock(RouterConfig(), shared_clock(now_ms));
    const auto side_a = router->add_side_packet("A", [seen_a](const Packet& pkt) -> Result<void> {
        seen_a.push(pkt);
        return Ok();
    });
    const auto side_b = router->add_side_packet("B", [seen_b](const Packet& pkt) -> Result<void> {
        seen_b.push(pkt);
        return Ok();
    });

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto discovery_a = discovery::build_discovery_announce("REMOTE_A", 0, std::span<const DataEndpoint>(&radio, 1));
    ASSERT_TRUE(discovery_a.is_ok());
    ASSERT_TRUE(router->rx_packed_queue_from_side(wire_format::pack_packet(discovery_a.value()), side_a).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    now_ms->store(discovery::DISCOVERY_ROUTE_TTL_MS / 2, std::memory_order_seq_cst);
    auto discovery_b = discovery::build_discovery_announce("REMOTE_B", discovery::DISCOVERY_ROUTE_TTL_MS / 2,
                                                           std::span<const DataEndpoint>(&radio, 1));
    ASSERT_TRUE(discovery_b.is_ok());
    ASSERT_TRUE(router->rx_packed_queue_from_side(wire_format::pack_packet(discovery_b.value()), side_b).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_a, 2).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_b, 1).is_ok());

    for (uint64_t seq = 0; seq < 6; ++seq) ASSERT_TRUE(router->tx_queue(gps_to_radio(seq)).is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_EQ(seen_a.count(DataType::named("GPS_DATA")), 4u);
    EXPECT_EQ(seen_b.count(DataType::named("GPS_DATA")), 2u);

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_a, 0).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_b, 1).is_ok());
    now_ms->store(discovery::DISCOVERY_ROUTE_TTL_MS + 1, std::memory_order_seq_cst);

    ASSERT_TRUE(router->tx_queue(battery_failover_packet()).is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    EXPECT_EQ(seen_a.count(DataType::named("GPS_DATA")), 4u);
    EXPECT_EQ(seen_b.count(DataType::named("GPS_DATA")), 2u);
    EXPECT_EQ(seen_b.count(DataType::named("BATTERY_STATUS")), 1u);
}

TEST(SystemRustSystem, RelayRuntimeRouteModesWorkInSystemFlow) {
    ensure_common_test_schema();
    auto now_ms = std::make_shared<std::atomic<uint64_t>>(0);
    SeenPackets seen_a;
    SeenPackets seen_b;

    relay::Relay relay(shared_clock(now_ms));
    const auto side_a = relay.add_side_packet("A", [seen_a](const Packet& pkt) -> Result<void> {
        seen_a.push(pkt);
        return Ok();
    });
    const auto side_b = relay.add_side_packet("B", [seen_b](const Packet& pkt) -> Result<void> {
        seen_b.push(pkt);
        return Ok();
    });
    const auto ingress = relay.add_side_packet("INGRESS", [](const Packet&) -> Result<void> { return Ok(); });

    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto discovery_a = discovery::build_discovery_announce("REMOTE_A", 0, std::span<const DataEndpoint>(&radio, 1));
    ASSERT_TRUE(discovery_a.is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(side_a, wire_format::pack_packet(discovery_a.value())).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    now_ms->store(discovery::DISCOVERY_ROUTE_TTL_MS / 2, std::memory_order_seq_cst);
    auto discovery_b = discovery::build_discovery_announce("REMOTE_B", discovery::DISCOVERY_ROUTE_TTL_MS / 2,
                                                           std::span<const DataEndpoint>(&radio, 1));
    ASSERT_TRUE(discovery_b.is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(side_b, wire_format::pack_packet(discovery_b.value())).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay.set_source_route_mode(ingress, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(relay.set_route_weight(ingress, side_a, 2).is_ok());
    ASSERT_TRUE(relay.set_route_weight(ingress, side_b, 1).is_ok());

    for (uint64_t seq = 0; seq < 6; ++seq) ASSERT_TRUE(relay.rx_from_side(ingress, gps_to_radio(seq)).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    EXPECT_EQ(seen_a.count(DataType::named("GPS_DATA")), 4u);
    EXPECT_EQ(seen_b.count(DataType::named("GPS_DATA")), 2u);

    ASSERT_TRUE(relay.set_source_route_mode(ingress, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(relay.set_route_priority(ingress, side_a, 0).is_ok());
    ASSERT_TRUE(relay.set_route_priority(ingress, side_b, 1).is_ok());
    ASSERT_TRUE(relay.remove_side(side_a).is_ok());

    ASSERT_TRUE(relay.rx_from_side(ingress, battery_failover_packet()).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());

    EXPECT_EQ(seen_a.count(DataType::named("GPS_DATA")), 4u);
    EXPECT_EQ(seen_b.count(DataType::named("GPS_DATA")), 2u);
    EXPECT_EQ(seen_b.count(DataType::named("BATTERY_STATUS")), 1u);
}

/// Simulated node in the Rust system test.
struct SimNode {
    std::shared_ptr<Router> router;
    std::shared_ptr<std::atomic<size_t>> radio_hits;
    std::shared_ptr<std::atomic<size_t>> sd_hits;
};

/// (from_node_idx, wire_bytes).
using BusMsg = std::pair<size_t, std::vector<uint8_t>>;
constexpr size_t FROM_RELAY = SIZE_MAX;  // `usize::MAX`

/// Threaded system test that mirrors `main.c` but now uses the Rust
/// Relay in addition to the buses.
TEST(SystemRustSystem, ThreadedSystemSimRust) {
    ensure_common_test_schema();
    // Leave enough time for the bus and router workers to drain between
    // bursts on small shared CI runners. The test verifies lossless normal
    // traffic, not intentional queue overload (covered separately).
    constexpr auto SEND_INTERVAL = std::chrono::milliseconds(10);

    // ------------- 1) Relay + two buses -------------
    auto bus1 = std::make_shared<Channel<BusMsg>>();
    auto bus2 = std::make_shared<Channel<BusMsg>>();

    auto relay = std::make_shared<relay::Relay>(zero_clock());
    // Frames sent out of the relay on "bus1" go onto bus1
    // (from = usize::MAX so we don't accidentally "skip" any node).
    const auto bus1_side_id = relay->add_side_packed("bus1", [bus1](std::span<const uint8_t> bytes) -> Result<void> {
        bus1->send({FROM_RELAY, to_vec(bytes)});
        return Ok();
    });
    const auto bus2_side_id = relay->add_side_packed("bus2", [bus2](std::span<const uint8_t> bytes) -> Result<void> {
        bus2->send({FROM_RELAY, to_vec(bytes)});
        return Ok();
    });
    ASSERT_TRUE(relay->set_route(bus1_side_id, bus2_side_id, true).is_ok());
    ASSERT_TRUE(relay->set_route(bus2_side_id, bus1_side_id, true).is_ok());

    // ------------- 2) Build nodes -------------
    std::atomic<bool> stop_flag{false};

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

    // ------------- 3) Bus threads -------------
    auto deliver = [&](const std::vector<size_t>& bus_nodes, relay::RelaySideId side, const BusMsg& msg) {
        for (size_t idx : bus_nodes) {
            if (idx != msg.first) {
                auto r = nodes[idx].router->rx_packed_queue(msg.second);
                if (r.is_err()) {
                    ADD_FAILURE() << "bus: rx_packed_queue failed: " << r.error().to_string();
                    std::abort();
                }
            }
        }
        auto r = relay->rx_packed_from_side(side, msg.second);
        if (r.is_err()) {
            ADD_FAILURE() << "bus -> relay failed: " << r.error().to_string();
            std::abort();
        }
    };
    auto bus_loop = [&](std::shared_ptr<Channel<BusMsg>> rx, std::vector<size_t> bus_nodes, relay::RelaySideId side) {
        while (!stop_flag.load(std::memory_order_seq_cst)) {
            if (auto msg = rx->recv_timeout(std::chrono::milliseconds(10))) deliver(bus_nodes, side, *msg);
        }
        // Final drain (non-blocking)
        while (auto msg = rx->try_recv()) deliver(bus_nodes, side, *msg);
    };
    std::thread bus1_handle(bus_loop, bus1, std::vector<size_t>{0, 1}, bus1_side_id);
    std::thread bus2_handle(bus_loop, bus2, std::vector<size_t>{2}, bus2_side_id);

    // ------------- 4) Relay processor thread -------------
    std::thread relay_handle([&] {
        while (!stop_flag.load(std::memory_order_seq_cst)) {
            if (relay->process_all_queues_with_timeout(5).is_err()) std::abort();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (int i = 0; i < 50; ++i) {
            if (relay->process_all_queues_with_timeout(0).is_err()) std::abort();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    // ------------- 5) Processor threads (one per node) -------------
    std::vector<std::thread> proc_handles;
    for (const SimNode& node : nodes) {
        auto r = node.router;
        proc_handles.emplace_back([r, &stop_flag] {
            while (!stop_flag.load(std::memory_order_seq_cst)) {
                if (r->process_all_queues_with_timeout(5).is_err()) std::abort();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            for (int i = 0; i < 50; ++i) {
                if (r->process_all_queues_with_timeout(0).is_err()) std::abort();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }

    // ------------- 6) Sender threads (A, B, C) -------------
    auto radio_router = nodes[0].router;
    auto flight_router = nodes[1].router;
    auto power_router = nodes[2].router;

    // Sender A: GPS-like data
    std::thread sender_a([radio_router, SEND_INTERVAL] {
        float buf[8] = {};
        for (uint64_t i = 0; i < 5; ++i) {
            make_series(std::span<float>(buf, 3), 10.0f);
            if (radio_router->tx(make_packet(DataType::named("GPS_DATA"), std::span<const float>(buf, 3), i))
                    .is_err())
                std::abort();
            std::this_thread::sleep_for(SEND_INTERVAL);
        }
    });

    // Sender B: IMU + BARO-like data
    std::thread sender_b([flight_router, SEND_INTERVAL] {
        float buf[8] = {};
        for (uint64_t i = 0; i < 5; ++i) {
            make_series(std::span<float>(buf, 3), 0.5f);
            if (flight_router->tx(make_packet(DataType::named("GPS_DATA"), std::span<const float>(buf, 3), i))
                    .is_err())
                std::abort();
            std::this_thread::sleep_for(SEND_INTERVAL);

            make_series(std::span<float>(buf, 3), 101.3f);
            if (flight_router->tx(make_packet(DataType::named("GPS_DATA"), std::span<const float>(buf, 3), i + 100))
                    .is_err())
                std::abort();
            std::this_thread::sleep_for(SEND_INTERVAL);
        }
    });

    // Sender C: battery + message
    std::thread sender_c([power_router, SEND_INTERVAL] {
        float buf[8] = {};
        for (uint64_t i = 0; i < 5; ++i) {
            make_series(std::span<float>(buf, 2), 3.7f);
            if (power_router
                    ->tx(make_packet(DataType::named("BATTERY_STATUS"), std::span<const float>(buf, 2), i + 200))
                    .is_err())
                std::abort();
            std::this_thread::sleep_for(SEND_INTERVAL);

            if (power_router->tx(make_str_packet(DataType::TELEMETRY_ERROR, "hello world!", i + 300)).is_err())
                std::abort();
            std::this_thread::sleep_for(SEND_INTERVAL);
        }
    });

    // ------------- 7) Join senders -------------
    sender_a.join();
    sender_b.join();
    sender_c.join();

    // ------------- 8) Wait for expected hits or timeout -------------
    // Each endpoint receives 15 packets produced by the other nodes.
    // A router intentionally does not reflect its own five transmissions
    // back through its local endpoint.
    const size_t expected_total = 15;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        const size_t a_radio = nodes[0].radio_hits->load(std::memory_order_seq_cst);
        const size_t b_sd = nodes[1].sd_hits->load(std::memory_order_seq_cst);
        if (a_radio >= expected_total && b_sd >= expected_total) break;
        if (std::chrono::steady_clock::now() > deadline) {
            std::fprintf(stderr, "Timeout waiting for processors: A.radio_hits=%zu, B.sd_hits=%zu\n", a_radio, b_sd);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // ------------- 9) Stop processors + buses + relay and join -------------
    stop_flag.store(true, std::memory_order_seq_cst);
    for (auto& handle : proc_handles) handle.join();
    bus1_handle.join();
    bus2_handle.join();
    relay_handle.join();

    // ------------- 10) Assertions (mirror C system test) -------------
    const SimNode& radio_board = nodes[0];
    const SimNode& flight_board = nodes[1];
    const SimNode& power_board = nodes[2];
    std::printf("A.radio_hits=%zu, B.sd_hits=%zu, C.radio_hits=%zu, C.sd_hits=%zu\n", radio_board.radio_hits->load(),
                flight_board.sd_hits->load(), power_board.radio_hits->load(), power_board.sd_hits->load());

    EXPECT_GE(radio_board.radio_hits->load(), expected_total)
        << "Radio Board should see at least " << expected_total << " packets";
    EXPECT_GE(flight_board.sd_hits->load(), expected_total)
        << "Flight Controller Board should see at least " << expected_total << " SD packets";
    EXPECT_EQ(power_board.radio_hits->load(), 0u) << "Power Board must not have a radio handler";
    EXPECT_EQ(power_board.sd_hits->load(), 0u) << "Power Board must not have an SD handler";
}

}  // namespace
}  // namespace sedsnet::system_test

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
