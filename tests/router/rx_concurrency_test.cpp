// Port of upstream src/tests/concurrency_tests.rs: concurrency-focused tests
// that exercise Router's thread-safety guarantees for logging, receiving, and
// processing.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <type_traits>
#include <vector>

#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using sedsnet::test::reliable::packed_frame_type;

/// Simple clock that always returns 0.
std::unique_ptr<Clock> zero_clock() { return sedsnet::test::reliable::zero_clock(); }

Packet gps(std::array<float, 3> vals, std::span<const DataEndpoint> eps, uint64_t ts) {
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), std::span<const float>(vals), eps, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

EndpointHandler counting_handler(const char* endpoint, std::shared_ptr<std::atomic<size_t>> hits) {
    return EndpointHandler::new_packet_handler(DataEndpoint::named(endpoint), [hits](const Packet&) -> Result<void> {
        hits->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });
}

// ------------------------------------------------------------------------
// Trait sanity: Router must be Send + Sync
// ------------------------------------------------------------------------

/// Upstream's compile-time check that `Router` is `Send + Sync`. C++ has no
/// auto traits; the equivalent contract is that a `Router` lives in place
/// (never copied or moved: its mutexes and atomics are its identity) and is
/// shared between threads through `std::shared_ptr`, every public method
/// being `const` and internally synchronized.
TEST(RxConcurrency, RouterIsSendAndSync) {
    static_assert(!std::is_copy_constructible_v<Router>);
    static_assert(!std::is_move_constructible_v<Router>);
    static_assert(std::is_same_v<decltype(Router::new_with_clock(RouterConfig{}, zero_clock())), std::shared_ptr<Router>>);
    static_assert(std::is_invocable_r_v<Result<void>, decltype(&Router::process_all_queues), const Router&>);
}

// ------------------------------------------------------------------------
// Concurrent RX queue producers
// ------------------------------------------------------------------------

/// Multiple producer threads call `rx_queue` on the same Router; a single
/// drain must deliver all packets to the handler exactly once.
TEST(RxConcurrency, ConcurrentRxQueueIsThreadSafe) {
    sedsnet::test::ensure_common_test_schema();
    constexpr size_t THREADS = 4;
    constexpr size_t ITERS_PER_THREAD = 50;
    const size_t total = THREADS * ITERS_PER_THREAD;

    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto r = Router::new_with_clock(RouterConfig::make({counting_handler("SD_CARD", hits)}), zero_clock());

    std::vector<std::thread> threads_vec;
    for (size_t tid = 0; tid < THREADS; ++tid) {
        threads_vec.emplace_back([r, tid] {
            const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
            for (size_t i = 0; i < ITERS_PER_THREAD; ++i) {
                // Unique timestamp/payload per (thread, iteration) to avoid dedup.
                const uint64_t idx = tid * ITERS_PER_THREAD + i;
                const float base = 1.0f + static_cast<float>(idx) * 0.001f;
                if (r->rx_queue(gps({base, 2.0f, 3.0f}, eps, idx)).is_err()) std::abort();
            }
        });
    }
    for (auto& t : threads_vec) t.join();

    ASSERT_TRUE(r->process_rx_queue().is_ok());
    EXPECT_EQ(hits->load(), total) << "expected " << total << " handler invocations from RX queue";
}

/// RTOS-like pattern: multiple ingress threads queue packed packets while
/// another thread continuously drains router queues. This should not deadlock
/// and all queued packets should eventually be processed once.
TEST(RxConcurrency, RtosLikeIngressAndProcessingNoDeadlock) {
    sedsnet::test::ensure_common_test_schema();
    constexpr size_t THREADS = 4;
    constexpr size_t ITERS_PER_THREAD = 80;
    const size_t total = THREADS * ITERS_PER_THREAD;

    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(RouterConfig::make({counting_handler("SD_CARD", hits)}), zero_clock());

    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread processor([router, done] {
        while (!done->load()) {
            if (router->process_all_queues_with_timeout(1).is_err()) std::abort();
        }
        if (router->process_all_queues().is_err()) std::abort();
    });

    std::vector<std::thread> producers;
    for (size_t tid = 0; tid < THREADS; ++tid) {
        producers.emplace_back([router, tid] {
            const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
            for (size_t i = 0; i < ITERS_PER_THREAD; ++i) {
                const uint64_t idx = tid * ITERS_PER_THREAD + i;
                const float base = 1.0f + static_cast<float>(idx) * 0.001f;
                const auto wire = wire_format::pack_packet(gps({base, 2.0f, 3.0f}, eps, idx));
                if (router->rx_packed_queue(wire.span()).is_err()) std::abort();
            }
        });
    }
    for (auto& t : producers) t.join();

    done->store(true);
    processor.join();

    EXPECT_EQ(hits->load(), total) << "expected " << total << " handler invocations from RTOS-like queued ingress";
}

/// RTOS-like relay scenario: packets arrive from two sides while a worker
/// thread drains queues. Ensures side-tagged queue ingress remains stable.
TEST(RxConcurrency, RtosLikeSideIngressAndProcessingNoDeadlock) {
    sedsnet::test::ensure_common_test_schema();
    constexpr size_t THREADS = 4;
    constexpr size_t ITERS_PER_THREAD = 60;
    const size_t total = THREADS * ITERS_PER_THREAD;

    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto tx_count = std::make_shared<std::atomic<size_t>>(0);

    auto router = Router::new_with_clock(RouterConfig::make({counting_handler("SD_CARD", hits)}), zero_clock());

    const RouterSideId side0 = router->add_side_packed("S0", [tx_count](std::span<const uint8_t>) -> Result<void> {
        tx_count->fetch_add(1);
        return Ok();
    });
    const RouterSideId side1 = router->add_side_packed("S1", [tx_count](std::span<const uint8_t>) -> Result<void> {
        tx_count->fetch_add(1);
        return Ok();
    });
    ASSERT_EQ(side0, 0u);
    ASSERT_EQ(side1, 1u);

    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread processor([router, done] {
        while (!done->load()) {
            if (router->process_all_queues_with_timeout(1).is_err()) std::abort();
        }
        if (router->process_all_queues().is_err()) std::abort();
    });

    std::vector<std::thread> producers;
    for (size_t tid = 0; tid < THREADS; ++tid) {
        producers.emplace_back([router, tid] {
            const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")};
            for (size_t i = 0; i < ITERS_PER_THREAD; ++i) {
                const uint64_t idx = tid * ITERS_PER_THREAD + i;
                const RouterSideId side = (idx & 1) == 0 ? 0 : 1;
                const float base = 10.0f + static_cast<float>(idx) * 0.01f;
                const auto wire = wire_format::pack_packet(gps({base, 2.0f, 3.0f}, eps, idx));
                if (router->rx_packed_queue_from_side(wire.span(), side).is_err()) std::abort();
            }
        });
    }
    for (auto& t : producers) t.join();

    done->store(true);
    processor.join();

    EXPECT_EQ(hits->load(), total) << "expected local handler to see all side-tagged packets";
    EXPECT_GT(tx_count->load(), 0u) << "relay mode should have forwarded packets to remote sides";
}

/// A local handler can safely call back into the same Router (enqueueing
/// new work) without deadlocking queue processing.
TEST(RxConcurrency, HandlerCanReenterRouterWithoutDeadlock) {
    sedsnet::test::ensure_common_test_schema();

    // `Arc<OnceLock<Arc<Router>>>` (a weak reference here, so the handler
    // does not keep its own router alive).
    auto router_ref = std::make_shared<std::weak_ptr<Router>>();
    auto triggered = std::make_shared<std::atomic<bool>>(false);

    auto h1_hits = std::make_shared<std::atomic<size_t>>(0);
    auto h2_hits = std::make_shared<std::atomic<size_t>>(0);

    auto h1 = EndpointHandler::new_packet_handler(
        DataEndpoint::named("SD_CARD"), [h1_hits, triggered, router_ref](const Packet&) -> Result<void> {
            h1_hits->fetch_add(1);
            if (!triggered->exchange(true)) {
                const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
                const float vals[] = {9.0f, 8.0f, 7.0f};
                SEDS_TRY_ASSIGN(Packet chained, Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 999));
                auto r = router_ref->lock();
                if (!r) std::abort();  // expect("router OnceLock should be initialized")
                SEDS_TRY(r->rx_queue(std::move(chained)));
            }
            return Ok();
        });
    auto h2 = counting_handler("RADIO", h2_hits);

    auto router = Router::new_with_clock(RouterConfig::make({h1, h2}), zero_clock());
    *router_ref = router;

    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    ASSERT_TRUE(router->rx_queue(gps({1.0f, 2.0f, 3.0f}, eps, 100)).is_ok());

    auto tx_done = std::make_shared<std::promise<Result<void>>>();
    std::future<Result<void>> rx_done = tx_done->get_future();
    std::thread([router, tx_done] {
        auto out = [&]() -> Result<void> {
            SEDS_TRY(router->process_rx_queue());
            SEDS_TRY(router->process_rx_queue());
            return Ok();
        }();
        tx_done->set_value(std::move(out));
    }).detach();

    ASSERT_EQ(rx_done.wait_for(std::chrono::seconds(2)), std::future_status::ready)
        << "processing timed out (possible deadlock)";
    const Result<void> done = rx_done.get();
    ASSERT_TRUE(done.is_ok()) << "processing returned error";

    EXPECT_EQ(h1_hits->load(), 1u);
    EXPECT_EQ(h2_hits->load(), 1u) << "chained callback enqueue should be processed exactly once";
}

// ------------------------------------------------------------------------
// Concurrent calls to receive_packed
// ------------------------------------------------------------------------

/// Multiple threads call `rx_packed` concurrently; each call should fan out
/// once to the handler.
TEST(RxConcurrency, ConcurrentReceivePackedIsThreadSafe) {
    sedsnet::test::ensure_common_test_schema();
    constexpr size_t THREADS = 4;
    constexpr size_t ITERS_PER_THREAD = 50;
    const size_t total = THREADS * ITERS_PER_THREAD;

    // Handler that counts how many times it is invoked.
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto r = Router::new_with_clock(RouterConfig::make({counting_handler("SD_CARD", hits)}), zero_clock());

    std::vector<std::thread> threads_vec;
    for (size_t tid = 0; tid < THREADS; ++tid) {
        threads_vec.emplace_back([r, tid] {
            const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
            for (size_t i = 0; i < ITERS_PER_THREAD; ++i) {
                const uint64_t idx = tid * ITERS_PER_THREAD + i;
                const float base = 1.0f + static_cast<float>(idx) * 0.001f;
                const auto wire = wire_format::pack_packet(gps({base, 2.0f, 3.0f}, eps, idx));
                if (r->rx_packed(wire.span()).is_err()) std::abort();  // expect("receive_packed failed")
            }
        });
    }
    for (auto& t : threads_vec) t.join();

    EXPECT_EQ(hits->load(), total) << "expected " << total << " handler invocations from receive_packed";
}

// ------------------------------------------------------------------------
// Concurrent logging + processing
// ------------------------------------------------------------------------

/// A TX side that counts each GPS frame sent on the "bus".
ArcFn<Result<void>(std::span<const uint8_t>)> gps_tx_counter(std::shared_ptr<std::atomic<size_t>> tx_count) {
    return [tx_count](std::span<const uint8_t> bytes) -> Result<void> {
        if (bytes.empty()) std::abort();  // assert!(!bytes.is_empty())
        if (packed_frame_type(bytes) == std::optional<DataType>(DataType::named("GPS_DATA"))) tx_count->fetch_add(1);
        return Ok();
    };
}

/// One thread logs to TX queue while another drains queues; verify that
/// every logged packet is transmitted once and delivered once to the local
/// handler.
TEST(RxConcurrency, ConcurrentLoggingAndProcessingIsThreadSafe) {
    sedsnet::test::ensure_common_test_schema();
    constexpr size_t ITERS = 200;

    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto rx_count = std::make_shared<std::atomic<size_t>>(0);

    // Shared router: TX + one local endpoint.
    auto r = Router::new_with_clock(RouterConfig::make({counting_handler("SD_CARD", rx_count)}), zero_clock());
    r->add_side_packed("tx", gps_tx_counter(tx_count));

    // ---------------- Logger thread ----------------
    std::thread logger([r] {
        for (size_t i = 0; i < ITERS; ++i) {
            const float vals[] = {1.0f, 5.9f + static_cast<float>(i), 3.0f};
            if (r->log_queue<float>(DataType::named("GPS_DATA"), std::span<const float>(vals)).is_err()) std::abort();
        }
    });

    // ---------------- Drainer thread ----------------
    std::thread drainer([r, rx_count] {
        // Keep draining until we've seen all expected local handler invocations.
        while (rx_count->load() < ITERS) {
            if (r->process_all_queues().is_err()) std::abort();
            std::this_thread::yield();
        }
    });

    logger.join();
    drainer.join();

    // After both threads are done, all queued messages should have been
    // transmitted and delivered to the local handler exactly once each.
    EXPECT_EQ(rx_count->load(), ITERS);
    EXPECT_EQ(tx_count->load(), ITERS);
}

/// Mix concurrent logging, RX-queue insertion, and queue draining; ensure
/// that all work is eventually processed exactly once.
TEST(RxConcurrency, ConcurrentLogReceiveAndProcessMixIsThreadSafe) {
    sedsnet::test::ensure_common_test_schema();
    constexpr size_t LOG_ITERS = 100;
    constexpr size_t RX_ITERS = 100;

    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    auto rx_count = std::make_shared<std::atomic<size_t>>(0);

    auto r = Router::new_with_clock(RouterConfig::make({counting_handler("SD_CARD", rx_count)}), zero_clock());
    r->add_side_packed("tx", gps_tx_counter(tx_count));

    // ---------- Logger thread ----------
    std::thread t_logger([r] {
        for (size_t i = 0; i < LOG_ITERS; ++i) {
            const float base = 1.0f + static_cast<float>(i) * 0.01f;
            const float vals[] = {base, 2.0f, 3.0f};
            if (r->log_queue<float>(DataType::named("GPS_DATA"), std::span<const float>(vals)).is_err()) std::abort();
        }
    });

    // ---------- RX thread ----------
    std::thread t_rx([r] {
        const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
        for (size_t i = 0; i < RX_ITERS; ++i) {
            const float base = 4.0f + static_cast<float>(i) * 0.01f;
            if (r->rx_queue(gps({base, 5.0f, 6.0f}, eps, i)).is_err()) std::abort();
        }
    });

    // ---------- Processor thread ----------
    std::thread t_proc([r, rx_count] {
        while (rx_count->load() < LOG_ITERS + RX_ITERS) {
            if (r->process_all_queues().is_err()) std::abort();
            std::this_thread::yield();
        }
    });

    t_logger.join();
    t_rx.join();
    t_proc.join();

    EXPECT_EQ(tx_count->load(), LOG_ITERS);
    EXPECT_EQ(rx_count->load(), LOG_ITERS + RX_ITERS);
}

}  // namespace
