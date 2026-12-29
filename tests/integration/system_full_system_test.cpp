// Port of upstream tests/rust-system-test/full_system_test.rs.
//
// Upstream builds this file as the `full_system_test` test target with
// `required-features = ["std", "timesync"]`, against the public crate.
#include "system_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <cstdio>
#include <string>
#include <thread>

#include "relay.hpp"
#include "wire_format.hpp"

namespace sedsnet::system_test {
namespace {

using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using wire_format::pack_packet;

/// (from, wire_bytes).
using BusMsg = std::pair<const char*, std::vector<uint8_t>>;
using Bus = std::shared_ptr<Channel<BusMsg>>;

ArcFn<Result<void>(std::span<const uint8_t>)> bus_sender(Bus bus, const char* from) {
    return [bus, from](std::span<const uint8_t> bytes) -> Result<void> {
        bus->send({from, to_vec(bytes)});
        return Ok();
    };
}

void must(const Result<void>& r) {
    if (r.is_err()) {
        std::fprintf(stderr, "unexpected error: %s\n", r.error().to_string().c_str());
        std::abort();
    }
}

TEST(SystemFullSystem, MultibusRelayAndRouterRelayModeBothEndpointsExercised) {
    ensure_common_test_schema();
    // 1) Create the 3 buses
    auto bus_a = std::make_shared<Channel<BusMsg>>();
    auto bus_b = std::make_shared<Channel<BusMsg>>();
    auto bus_c = std::make_shared<Channel<BusMsg>>();

    // 2) Relay bridging all 3 buses
    auto relay = std::make_shared<relay::Relay>(zero_clock());
    const auto relay_side_a = relay->add_side_packed("bus_a", bus_sender(bus_a, "relay"));
    const auto relay_side_b = relay->add_side_packed("bus_b", bus_sender(bus_b, "relay"));
    const auto relay_side_c = relay->add_side_packed("bus_c", bus_sender(bus_c, "relay"));

    // 3) Stop + stats
    std::atomic<bool> stop{false};
    auto a_radio_hits = std::make_shared<std::atomic<size_t>>(0);
    auto a_sd_hits = std::make_shared<std::atomic<size_t>>(0);
    auto b_radio_hits = std::make_shared<std::atomic<size_t>>(0);
    auto b_sd_hits = std::make_shared<std::atomic<size_t>>(0);
    auto c_radio_hits = std::make_shared<std::atomic<size_t>>(0);
    auto c_sd_hits = std::make_shared<std::atomic<size_t>>(0);

    // Track TX counts only; link-specific tracking is no longer available.

    // 4) Three sink routers, each has BOTH endpoint handlers
    auto make_sink = [](const char* name, const char* bus_name, Bus bus, std::shared_ptr<std::atomic<size_t>> radio,
                        std::shared_ptr<std::atomic<size_t>> sd) {
        std::vector<EndpointHandler> handlers;
        handlers.push_back(make_counter_handler(DataEndpoint::named("RADIO"), std::move(radio)));
        handlers.push_back(make_counter_handler(DataEndpoint::named("SD_CARD"), std::move(sd)));
        auto router = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender(name), zero_clock());
        router->add_side_packed(bus_name, bus_sender(std::move(bus), name));
        return router;
    };
    auto node_a_router = make_sink("node_a", "bus_a", bus_a, a_radio_hits, a_sd_hits);
    auto node_b_router = make_sink("node_b", "bus_b", bus_b, b_radio_hits, b_sd_hits);
    auto node_c_router = make_sink("node_c", "bus_c", bus_c, c_radio_hits, c_sd_hits);

    // 5) Hub router in RELAY mode (no local handlers)
    auto hub_router = Router::new_with_clock(RouterConfig().with_sender("hub"), zero_clock());
    const auto hub_side_a = hub_router->add_side_packed("bus_a", bus_sender(bus_a, "hub_router"));
    const auto hub_side_b = hub_router->add_side_packed("bus_b", bus_sender(bus_b, "hub_router"));
    const auto hub_side_c = hub_router->add_side_packed("bus_c", bus_sender(bus_c, "hub_router"));

    // 6) Bus threads deliver to:
    //   - local sink router
    //   - relay (fanout)
    //   - hub router (link-aware receive)
    auto spawn_bus = [&stop](const char* name, Bus rx, std::shared_ptr<Router> local_node,
                             std::shared_ptr<relay::Relay> relay, relay::RelaySideId relay_side,
                             std::shared_ptr<Router> hub, router::RouterSideId hub_side) {
        return std::thread([=, &stop] {
            auto deliver = [&](const BusMsg& msg) {
                must(local_node->rx_packed_queue(msg.second));
                must(hub->rx_packed_queue_from_side(msg.second, hub_side));
                must(relay->rx_packed_from_side(relay_side, msg.second));
            };
            while (!stop.load(std::memory_order_seq_cst)) {
                if (auto msg = rx->recv_timeout(std::chrono::milliseconds(10))) deliver(*msg);
            }
            while (auto msg = rx->try_recv()) deliver(*msg);
            std::fprintf(stderr, "bus thread %s exiting\n", name);
        });
    };

    std::thread bus_a_handle = spawn_bus("bus_a", bus_a, node_a_router, relay, relay_side_a, hub_router, hub_side_a);
    std::thread bus_b_handle = spawn_bus("bus_b", bus_b, node_b_router, relay, relay_side_b, hub_router, hub_side_b);
    std::thread bus_c_handle = spawn_bus("bus_c", bus_c, node_c_router, relay, relay_side_c, hub_router, hub_side_c);

    // 7) Processor threads (relay + routers)
    std::thread relay_proc([relay, &stop] {
        while (!stop.load(std::memory_order_seq_cst)) {
            must(relay->process_all_queues_with_timeout(5));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (int i = 0; i < 50; ++i) {
            must(relay->process_all_queues_with_timeout(0));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    auto spawn_router_proc = [&stop](std::shared_ptr<Router> r) {
        return std::thread([r, &stop] {
            while (!stop.load(std::memory_order_seq_cst)) {
                must(r->process_all_queues_with_timeout(5));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            for (int i = 0; i < 50; ++i) {
                must(r->process_all_queues_with_timeout(0));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    };

    std::thread proc_a = spawn_router_proc(node_a_router);
    std::thread proc_b = spawn_router_proc(node_b_router);
    std::thread proc_c = spawn_router_proc(node_c_router);
    std::thread proc_hub = spawn_router_proc(hub_router);

    // Exercise learned routing, not silent success before any destination
    // exists. Each physical node needs a distinct discovery identity.
    bool discovered = false;
    {
        for (const auto& router : {node_a_router, node_b_router, node_c_router, hub_router})
            must(router->announce_discovery());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (;;) {
            const auto topology = hub_router->export_topology();
            bool all = true;
            for (const char* name : {"node_a", "node_b", "node_c"}) {
                bool found = false;
                for (const auto& route : topology.routes) {
                    for (const auto& announcer : route.announcers) found = found || announcer.sender_id == name;
                }
                all = all && found;
            }
            if (all) {
                discovered = true;
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    // Upstream asserts inside the wait loop (a panic there unwinds without
    // joining). Here the threads are stopped and joined before failing.
    if (!discovered) {
        stop.store(true, std::memory_order_seq_cst);
        for (std::thread* t : {&proc_a, &proc_b, &proc_c, &proc_hub, &relay_proc, &bus_a_handle, &bus_b_handle,
                               &bus_c_handle})
            t->join();
        FAIL() << "hub did not discover all sinks";
    }

    // 8) Generators
    //   - nodes generate traffic (packet + packed, queue + immediate)
    //   - hub ALSO generates traffic (forces hub TX paths to execute)
    std::thread gen_a([r = node_a_router] {
        float buf[8] = {};
        for (uint64_t i = 0; i < 8; ++i) {
            make_series(std::span<float>(buf, 3), 10.0f);
            must(r->tx(make_packet(DataType::named("GPS_DATA"), std::span<const float>(buf, 3), i)));
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });

    std::thread gen_b([r = node_b_router] {
        float buf[8] = {};
        for (uint64_t i = 0; i < 8; ++i) {
            make_series(std::span<float>(buf, 2), 3.7f);
            Packet pkt = make_packet(DataType::named("BATTERY_STATUS"), std::span<const float>(buf, 2), 100 + i);
            must(r->tx_queue(pkt));
            must(r->tx_packed(pack_packet(pkt)));
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });

    std::thread gen_c([r = node_c_router] {
        for (uint64_t i = 0; i < 8; ++i) {
            const std::string msg = "hello-" + std::to_string(i);
            Packet pkt = make_str_packet(DataType::TELEMETRY_ERROR, msg, 200 + i);
            must(r->tx_packed_queue(pack_packet(pkt)));
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });

    std::thread gen_hub([hub = hub_router] {
        float buf[8] = {};
        for (uint64_t i = 0; i < 6; ++i) {
            make_series(std::span<float>(buf, 3), 42.0f + static_cast<float>(i));

            Packet pkt_a = make_packet(DataType::named("GPS_DATA"), std::span<const float>(buf, 3), 1000 + i);
            must(hub->tx(pkt_a));
            must(hub->tx_queue(pkt_a));

            Packet pkt_b = make_packet(DataType::named("BATTERY_STATUS"), std::span<const float>(buf, 2), 2000 + i);
            auto wire_b = pack_packet(pkt_b);
            must(hub->tx_packed(wire_b));
            must(hub->tx_packed_queue(wire_b));

            Packet pkt_c = make_str_packet(DataType::TELEMETRY_ERROR, "hub-msg", 3000 + i);
            must(hub->tx_packed_queue(pack_packet(pkt_c)));

            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    gen_a.join();
    gen_b.join();
    gen_c.join();
    gen_hub.join();

    // 9) Wait for BOTH endpoints to be hit on ALL nodes
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    const size_t min_per_node_per_endpoint = 8;
    for (;;) {
        const size_t a_r = a_radio_hits->load(), a_s = a_sd_hits->load();
        const size_t b_r = b_radio_hits->load(), b_s = b_sd_hits->load();
        const size_t c_r = c_radio_hits->load(), c_s = c_sd_hits->load();
        if (a_r >= min_per_node_per_endpoint && a_s >= min_per_node_per_endpoint && b_r >= min_per_node_per_endpoint &&
            b_s >= min_per_node_per_endpoint && c_r >= min_per_node_per_endpoint && c_s >= min_per_node_per_endpoint)
            break;
        if (std::chrono::steady_clock::now() > deadline) {
            std::fprintf(stderr, "timeout hits: A(R=%zu,S=%zu) B(R=%zu,S=%zu) C(R=%zu,S=%zu)\n", a_r, a_s, b_r, b_s,
                         c_r, c_s);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // 10) Stop + join
    stop.store(true, std::memory_order_seq_cst);
    proc_a.join();
    proc_b.join();
    proc_c.join();
    proc_hub.join();
    relay_proc.join();
    bus_a_handle.join();
    bus_b_handle.join();
    bus_c_handle.join();

    // 11) Assertions / invariants
    const size_t a_r = a_radio_hits->load(), a_s = a_sd_hits->load();
    const size_t b_r = b_radio_hits->load(), b_s = b_sd_hits->load();
    const size_t c_r = c_radio_hits->load(), c_s = c_sd_hits->load();
    EXPECT_GE(a_r, min_per_node_per_endpoint) << "node A radio too low: " << a_r;
    EXPECT_GE(a_s, min_per_node_per_endpoint) << "node A sd too low: " << a_s;
    EXPECT_GE(b_r, min_per_node_per_endpoint) << "node B radio too low: " << b_r;
    EXPECT_GE(b_s, min_per_node_per_endpoint) << "node B sd too low: " << b_s;
    EXPECT_GE(c_r, min_per_node_per_endpoint) << "node C radio too low: " << c_r;
    EXPECT_GE(c_s, min_per_node_per_endpoint) << "node C sd too low: " << c_s;

    // Link-specific handler provenance is no longer exposed (sides are internal).
}

}  // namespace
}  // namespace sedsnet::system_test

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
