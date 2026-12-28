// Port of upstream src/tests/p2p_stream_busy_order.rs.
//
// Frames of one P2P stream leave in the order the application sent them,
// even when a side refuses one of them ("side tx busy": another thread is
// inside that side's TX callback) and the next one is sent from a different
// thread once the side is free again. The refused frame waits in the retry
// queue; the later frame must queue behind it, not go out first.
//
// Synchronisation is by semaphores only (upstream: rendezvous channels): one
// thread is held inside the side's TX callback while the first stream frame
// is sent, so that frame is refused deterministically. Time is a manual
// clock.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <atomic>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "router.hpp"
#include "test_support.hpp"

using namespace sedsnet;
using namespace sedsnet::router;

namespace {

constexpr uint16_t CLIENT_PORT = 49'300;
constexpr uint16_t SERVER_PORT = 7'300;
constexpr uint16_t OTHER_PORT = 7'301;

std::span<const uint8_t> bytes_of(std::string_view s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

std::vector<uint8_t> vec_of(std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); }

struct Shared {
    /// Frames the client's side took, in the order it took them.
    std::mutex to_server_mu;
    std::vector<Packet> to_server;
    /// Arms a one-shot hold inside the client's side TX callback.
    std::atomic<bool> hold{false};
    /// Arms a one-shot "side tx busy" refusal from the client's side.
    std::atomic<bool> refuse{false};
    std::binary_semaphore held{0};
    std::binary_semaphore release{0};
    /// Stream payloads the server received, in order.
    std::mutex server_data_mu;
    std::vector<std::vector<uint8_t>> server_data;
};

struct Pair {
    std::shared_ptr<Router> client;
    std::shared_ptr<Router> server;
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::shared_ptr<Shared> shared;

    void pump() const {
        for (int i = 0; i < 64; ++i) {
            now->fetch_add(1, std::memory_order_seq_cst);
            ASSERT_TRUE(client->process_all_queues().is_ok());
            std::vector<Packet> frames;
            {
                std::lock_guard<std::mutex> g(shared->to_server_mu);
                frames = std::exchange(shared->to_server, {});
            }
            for (const Packet& pkt : frames) ASSERT_TRUE(server->rx_from_side(pkt, 0).is_ok());
            ASSERT_TRUE(server->process_all_queues().is_ok());
        }
    }

    std::vector<std::vector<uint8_t>> seen() const {
        std::lock_guard<std::mutex> g(shared->server_data_mu);
        return shared->server_data;
    }
};

Pair pair() {
    test::ensure_common_test_schema();
    auto now = std::make_shared<std::atomic<uint64_t>>(10'000);
    auto client = Router::new_with_clock(RouterConfig().with_hostname("order-client").with_dynamic_address(),
                                         make_fn_clock([now]() { return now->load(std::memory_order_seq_cst); }));
    auto server = Router::new_with_clock(RouterConfig().with_hostname("order-server").with_static_address(0x7300),
                                         make_fn_clock([now]() { return now->load(std::memory_order_seq_cst); }));

    auto shared = std::make_shared<Shared>();
    client->add_side_packet("client-to-server", [shared](const Packet& pkt) -> Result<void> {
        if (shared->refuse.exchange(false, std::memory_order_seq_cst)) {
            return Err(TelemetryError::Io("side tx busy"));
        }
        if (shared->hold.exchange(false, std::memory_order_seq_cst)) {
            shared->held.release();
            shared->release.acquire();
        }
        std::lock_guard<std::mutex> g(shared->to_server_mu);
        shared->to_server.push_back(pkt);
        return Ok();
    });
    auto client_rx = client;
    server->add_side_packet("server-to-client",
                            [client_rx](const Packet& pkt) { return client_rx->rx_from_side(pkt, 0); });

    EXPECT_TRUE(server
                    ->bind_p2p_stream_port(SERVER_PORT,
                                           [shared](P2pStreamEvent event) -> Result<void> {
                                               if (event.kind == P2pStreamEventKind::Data) {
                                                   std::lock_guard<std::mutex> g(shared->server_data_mu);
                                                   shared->server_data.emplace_back(event.payload.begin(),
                                                                                    event.payload.end());
                                               }
                                               return Ok();
                                           })
                    .is_ok());
    EXPECT_TRUE(server->bind_p2p_port(OTHER_PORT, [](P2pMessage) -> Result<void> { return Ok(); }).is_ok());
    EXPECT_TRUE(client->bind_p2p_stream_port(CLIENT_PORT, [](P2pStreamEvent) -> Result<void> { return Ok(); }).is_ok());

    Pair p{std::move(client), std::move(server), std::move(now), std::move(shared)};
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(p.client->announce_discovery().is_ok());
        EXPECT_TRUE(p.server->announce_discovery().is_ok());
        p.pump();
    }
    return p;
}

/// `refuse_retry`: the side also refuses the first frame's first retry,
/// after the second frame has queued behind it.
void run_scenario(bool refuse_retry) {
    const Pair p = pair();
    auto opened = p.client->open_p2p_stream_to_hostname("order-server", SERVER_PORT, CLIENT_PORT);
    ASSERT_TRUE(opened.is_ok());
    const P2pStreamId stream = opened.value();
    p.pump();

    // Thread H holds the side's TX callback with an unrelated frame.
    p.shared->hold.store(true, std::memory_order_seq_cst);
    auto holder_router = p.client;
    std::thread holder([holder_router]() {
        EXPECT_TRUE(holder_router->send_p2p_to_hostname("order-server", OTHER_PORT, CLIENT_PORT, bytes_of("other"))
                        .is_ok());
    });
    p.shared->held.acquire();

    // Thread A: the first stream frame is refused (side busy) and queued.
    auto first = p.client;
    std::thread([first, stream]() { EXPECT_TRUE(first->send_p2p_stream(stream, bytes_of("first")).is_ok()); })
        .join();
    {
        std::lock_guard<std::mutex> g(p.shared->to_server_mu);
        EXPECT_TRUE(p.shared->to_server.empty()) << "the side took no frame while its callback was held";
    }

    // The side is free again.
    p.shared->release.release();
    holder.join();

    // Thread B: the second stream frame, sent while the first still waits
    // for its retry.
    auto second = p.client;
    std::thread([second, stream]() { EXPECT_TRUE(second->send_p2p_stream(stream, bytes_of("second")).is_ok()); })
        .join();

    if (refuse_retry) p.shared->refuse.store(true, std::memory_order_seq_cst);
    p.pump();
    EXPECT_FALSE(p.shared->refuse.load(std::memory_order_seq_cst)) << "the side was offered a retry";
    EXPECT_EQ(p.seen(), (std::vector<std::vector<uint8_t>>{vec_of("first"), vec_of("second")}))
        << "P2P stream frames reordered behind a side-busy retry";
}

void run_once() { run_scenario(false); }

}  // namespace

TEST(P2pStreamBusyOrder, P2pStreamKeepsSendOrderAcrossThreadsWhenSideBusy) { run_once(); }

/// The same scenario repeated, for stability under parallel test load.
TEST(P2pStreamBusyOrder, P2pStreamKeepsSendOrderAcrossThreadsWhenSideBusyRepeated) {
    for (int i = 0; i < 50; ++i) run_once();
}

/// The first frame's retry is refused again; it keeps its place ahead of the
/// second frame, which queued behind it.
TEST(P2pStreamBusyOrder, P2pStreamKeepsSendOrderWhenSideRefusesTheRetry) {
    for (int i = 0; i < 50; ++i) run_scenario(true);
}

/// A stream frame admitted to the queue (prepared send) and the next frame
/// of the same stream sent directly: the direct send queues behind it.
TEST(P2pStreamBusyOrder, P2pStreamDirectSendFollowsQueuedPreparedFrame) {
    const Pair p = pair();
    auto opened = p.client->open_p2p_stream_to_hostname("order-server", SERVER_PORT, CLIENT_PORT);
    ASSERT_TRUE(opened.is_ok());
    const P2pStreamId stream = opened.value();
    p.pump();

    {
        auto prepared = p.client->prepare_p2p_stream_control(stream, P2pStreamOperation::Data(bytes_of("first")),
                                                             std::nullopt);
        ASSERT_TRUE(prepared.is_ok());
        ASSERT_TRUE(p.client->try_queue_prepared_p2p(prepared.value()).is_ok());
    }  // drop(prepared)
    ASSERT_TRUE(p.client->send_p2p_stream(stream, bytes_of("second")).is_ok());

    p.pump();
    EXPECT_EQ(p.seen(), (std::vector<std::vector<uint8_t>>{vec_of("first"), vec_of("second")}));
}

#endif  // SEDSNET_FEATURE_STD
