// Port of upstream tests/topology_p2p.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "discovery.hpp"
#include "router.hpp"

// `#![cfg(feature = "std")]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::topology_p2p_test {
namespace {

using discovery::DISCOVERY_ROUTE_TTL_MS;
using discovery::TopologyBoardNode;
using router::P2pStreamEvent;
using router::P2pStreamEventKind;
using router::P2pStreamOperation;
using router::P2pTarget;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;

template <class T>
T must(Result<T> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
    return std::move(r).value();
}

void must_ok(Result<void> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
}

std::span<const uint8_t> bytes_of(std::string_view s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}
std::vector<uint8_t> vec_of(std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); }

bool has_hostname(const Router& r, std::string_view host) {
    for (const auto& e : r.address_book()) {
        if (e.hostname.view() == host) return true;
    }
    return false;
}

void run_topology_stream_roundtrip(bool prepared) {
    auto zero = [] { return router::make_fn_clock([] { return uint64_t{0}; }); };
    auto gs = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), zero());
    auto gb = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), zero());
    auto ab = Router::new_with_clock(RouterConfig::make({}).with_sender("AB"), zero());
    struct Queue {
        std::mutex mu;
        std::deque<std::vector<uint8_t>> frames;
    };
    std::vector<std::shared_ptr<Queue>> frames;
    for (int i = 0; i < 4; ++i) frames.push_back(std::make_shared<Queue>());
    auto add = [&](Router& router, std::string_view name, size_t i) {
        auto queue = frames[i];
        return router.add_side_packed(name, [queue](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> g(queue->mu);
            queue->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        });
    };
    const RouterSideId gs_side = add(*gs, "gb", 0);
    const RouterSideId gb_gs = add(*gb, "gs", 1);
    const RouterSideId gb_ab = add(*gb, "ab", 2);
    const RouterSideId ab_side = add(*ab, "gb", 3);
    auto node = [](std::string sender, std::vector<std::string> connections) {
        return TopologyBoardNode{std::move(sender), {}, {}, std::move(connections)};
    };
    const std::tuple<Router*, RouterSideId, std::string, std::vector<TopologyBoardNode>> learn[] = {
        {gs.get(), gs_side, "GB", {node("GB", {"AB"})}},
        {gb.get(), gb_gs, "GS", {node("GS", {})}},
        {gb.get(), gb_ab, "AB", {node("AB", {})}},
        {ab.get(), ab_side, "GB", {node("GB", {"GS"})}},
    };
    for (const auto& [router, side, sender, boards] : learn) {
        must_ok(router->rx_from_side(must(discovery::build_discovery_topology(sender, 0, boards)), side));
    }
    auto pump = [&] {
        for (int round = 0; round < 100; ++round) {
            for (Router* r : {gs.get(), gb.get(), ab.get()}) must_ok(r->process_all_queues());
            bool delivered = false;
            const std::tuple<size_t, Router*, RouterSideId> links[] = {
                {0, gb.get(), gb_gs},
                {1, gs.get(), gs_side},
                {2, ab.get(), ab_side},
                {3, gb.get(), gb_ab},
            };
            for (const auto& [i, router, side] : links) {
                for (int n = 0; n < 1000; ++n) {
                    std::vector<uint8_t> frame;
                    {
                        std::lock_guard<std::mutex> g(frames[i]->mu);
                        if (frames[i]->frames.empty()) break;
                        frame = std::move(frames[i]->frames.front());
                        frames[i]->frames.pop_front();
                    }
                    must_ok(router->rx_packed_from_side(frame, side));
                    delivered = true;
                }
            }
            if (!delivered) return;
        }
        ADD_FAILURE() << "P2P routing did not quiesce";
        std::abort();
    };
    pump();
    EXPECT_FALSE(has_hostname(*gs, "AB"));
    struct Replies {
        std::mutex mu;
        std::vector<std::pair<P2pStreamEventKind, std::vector<uint8_t>>> items;
    };
    auto replies = std::make_shared<Replies>();
    auto events = replies;
    must_ok(gs->bind_p2p_stream_port(49152, [events](P2pStreamEvent event) -> Result<void> {
        std::lock_guard<std::mutex> g(events->mu);
        events->items.emplace_back(event.kind, std::vector<uint8_t>(event.payload.begin(), event.payload.end()));
        return Ok();
    }));
    struct Received {
        std::mutex mu;
        std::vector<std::vector<uint8_t>> items;
    };
    auto received = std::make_shared<Received>();
    auto commands = received;
    std::weak_ptr<Router> weak = ab;
    must_ok(ab->bind_p2p_stream_port(4510, [commands, weak](P2pStreamEvent event) -> Result<void> {
        if (event.kind == P2pStreamEventKind::Data) {
            {
                std::lock_guard<std::mutex> g(commands->mu);
                commands->items.emplace_back(event.payload.begin(), event.payload.end());
            }
            auto strong = weak.lock();
            if (!strong) std::abort();
            SEDS_TRY(strong->send_p2p_stream(event.stream_id, bytes_of("state-response")));
        }
        return Ok();
    }));
    router::P2pStreamId stream = 0;
    if (prepared) {
        auto plan = must(gs->prepare_p2p_stream_open(P2pTarget::Hostname("AB"), 4510, 49152, uint64_t{0}));
        auto admitted = gs->try_queue_prepared_p2p(plan);
        ASSERT_TRUE(admitted.is_ok());
        stream = admitted.value().stream_id;
    } else {
        stream = must(gs->open_p2p_stream_to_hostname("AB", 4510, 49152));
    }
    pump();
    {
        std::lock_guard<std::mutex> g(replies->mu);
        bool connected = false;
        for (const auto& [kind, payload] : replies->items) connected |= kind == P2pStreamEventKind::Connected;
        EXPECT_TRUE(connected);
    }
    if (prepared) {
        auto plan = must(gs->prepare_p2p_stream_control(stream, P2pStreamOperation::Data(bytes_of("ota-chunk")),
                                                        uint64_t{0}));
        ASSERT_TRUE(gs->try_queue_prepared_p2p(plan).is_ok());
    } else {
        must_ok(gs->send_p2p_stream(stream, bytes_of("ota-chunk")));
    }
    pump();
    {
        std::lock_guard<std::mutex> g(received->mu);
        EXPECT_EQ(received->items, std::vector<std::vector<uint8_t>>{vec_of("ota-chunk")});
    }
    {
        std::lock_guard<std::mutex> g(replies->mu);
        bool responded = false;
        for (const auto& [kind, payload] : replies->items) {
            responded |= kind == P2pStreamEventKind::Data && payload == vec_of("state-response");
        }
        EXPECT_TRUE(responded);
    }
}

TEST(TopologyP2p, StreamDataAndResponseCrossGatewayWithoutLeafAddressAdvertisement) {
    run_topology_stream_roundtrip(false);
}

TEST(TopologyP2p, PreparedStreamDataAndResponseCrossGatewayWithoutLeafAddressAdvertisement) {
    run_topology_stream_roundtrip(true);
}

TEST(TopologyP2p, TopologyOnlyHostnameIsAValidStreamTargetAndExpires) {
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto c = clock;
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"),
                                         router::make_fn_clock([c] { return c->load(std::memory_order_relaxed); }));
    const auto side = router->add_side_packet("gateway", [](const Packet&) -> Result<void> { return Ok(); });
    const TopologyBoardNode boards[] = {TopologyBoardNode{"GB", {}, {}, {"AB", "VB", "DAQ"}}};
    must_ok(router->rx_from_side(must(discovery::build_discovery_topology("GB", 0, boards)), side));
    must_ok(router->process_all_queues());
    EXPECT_FALSE(has_hostname(*router, "AB")) << "test requires no link-local AB address advertisement";
    for (std::string_view hostname : {"AB", "VB", "DAQ"}) {
        auto entry = router->resolve_hostname(hostname);
        ASSERT_TRUE(entry.has_value()) << "retained downstream topology must resolve by hostname";
        EXPECT_EQ(entry->hostname.view(), hostname);
        auto by_address = router->resolve_address(entry->address);
        ASSERT_TRUE(by_address.has_value());
        EXPECT_EQ(by_address->hostname.view(), hostname);
        auto stream = router->open_p2p_stream_to_hostname(hostname, 4510, 49152);
        ASSERT_TRUE(stream.is_ok()) << "topology-only OTA target must allow stream establishment: "
                                    << stream.error().to_string();
        must_ok(router->close_p2p_stream(stream.value()));
    }
    EXPECT_FALSE(router->resolve_hostname("UNSEEN").has_value());
    clock->store(DISCOVERY_ROUTE_TTL_MS + 1, std::memory_order_relaxed);
    EXPECT_FALSE(router->resolve_hostname("AB").has_value()) << "expired topology must not keep a board online";
}

}  // namespace
}  // namespace sedsnet::topology_p2p_test
#endif
