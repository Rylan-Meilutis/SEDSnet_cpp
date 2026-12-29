// Port of upstream tests/try_tx_queue.rs.
#include <gtest/gtest.h>

#include "config.hpp"

#if SEDSNET_FEATURE_STD

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "packet.hpp"
#include "router.hpp"

namespace try_tx_queue {

using namespace sedsnet;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;

static std::pair<DataType, DataEndpoint> schema(const char* name) {
    auto endpoint = config::register_endpoint(name, false);
    if (endpoint.is_err()) std::abort();
    const DataEndpoint eps[] = {endpoint.value()};
    auto ty = config::register_data_type(name, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                         eps, ReliableMode::Unordered, 128);
    if (ty.is_err()) std::abort();
    return {ty.value(), endpoint.value()};
}

static Packet packet(DataType ty, DataEndpoint endpoint, uint8_t value) {
    const DataEndpoint eps[] = {endpoint};
    const uint8_t payload[] = {value};
    auto made = Packet::make(ty, eps, "producer", 10, SharedSlice<uint8_t>::copy_from(payload));
    if (made.is_err()) std::abort();
    return made.value();
}

static std::unique_ptr<router::Clock> fixed_clock() {
    return router::make_fn_clock([] { return uint64_t{10}; });
}

TEST(TryTxQueue, QueueBudgetRefusalAndDeliveryOrderMatchBlockingQueue) {
    auto endpoint = config::register_endpoint("TRY_TX_QUEUE_PARITY", false);
    ASSERT_TRUE(endpoint.is_ok());
    const DataEndpoint eps[] = {endpoint.value()};
    auto ty = config::register_data_type("TRY_TX_QUEUE_PARITY",
                                         MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Error), eps,
                                         ReliableMode::Unordered, 128);
    ASSERT_TRUE(ty.is_ok());
    struct Rows {
        std::mutex lock;
        std::vector<uint8_t> values;
    };
    auto captured = [&](std::shared_ptr<Rows> rows) {
        auto memory = config::RuntimeMemoryConfig::make(8192, 32, 512, 1.0);
        if (memory.is_err()) std::abort();
        auto cfg = RouterConfig::make({EndpointHandler::new_packet_handler(endpoint.value(),
                                                                           [rows](const Packet& p) -> Result<void> {
                                                                               std::lock_guard<std::mutex> g(rows->lock);
                                                                               rows->values.push_back(p.payload()[0]);
                                                                               return Ok();
                                                                           })})
                       .with_sender("sink")
                       .with_memory_config(memory.value());
        if (cfg.is_err()) std::abort();
        return Router::new_with_clock(cfg.value(), fixed_clock());
    };
    auto old_rows = std::make_shared<Rows>();
    auto new_rows = std::make_shared<Rows>();
    auto old_router = captured(old_rows);
    auto new_router = captured(new_rows);
    size_t count = 0;
    for (size_t index = 0; index < 512; ++index) {
        auto candidate = packet(ty.value(), endpoint.value(), static_cast<uint8_t>(index));
        auto old_result = old_router->tx_queue(candidate);
        auto new_result = new_router->try_tx_queue(candidate);
        ASSERT_EQ(old_result.is_ok(), new_result.is_ok());
        if (old_result.is_err()) {
            // Rust compares the two results' Debug renderings.
            EXPECT_EQ(old_result.error(), new_result.error());
            EXPECT_EQ(old_result.error().to_string(), new_result.error().to_string());
            break;
        }
        count += 1;
    }
    EXPECT_TRUE(count > 0 && count < 512) << "must actually exercise finite queue refusal: " << count;
    EXPECT_TRUE(old_rows->values.empty());
    EXPECT_TRUE(new_rows->values.empty());
    EXPECT_EQ(old_router->export_runtime_stats().queues.tx_len, new_router->export_runtime_stats().queues.tx_len);
    ASSERT_TRUE(old_router->drain_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(new_router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(old_rows->values, new_rows->values);
    EXPECT_EQ(old_rows->values.size(), count);
}

TEST(TryTxQueue, ManagedTypePriorityAndDeferredCallbackMatchBlockingQueue) {
    auto [ordinary, ordinary_endpoint] = schema("TRY_TX_QUEUE_ORDINARY_ORDER");
    auto [managed, managed_endpoint] = schema("TRY_TX_QUEUE_MANAGED_ORDER");
    using Row = std::pair<DataType, uint8_t>;
    auto run = [&, ordinary = ordinary, ordinary_endpoint = ordinary_endpoint, managed = managed,
                managed_endpoint = managed_endpoint](bool nonwaiting) {
        auto lock = std::make_shared<std::mutex>();
        auto output = std::make_shared<std::vector<Row>>();
        auto capture = [lock, output](const Packet& p) -> Result<void> {
            std::lock_guard<std::mutex> g(*lock);
            output->emplace_back(p.data_type(), p.payload()[0]);
            return Ok();
        };
        auto router = Router::new_with_clock(RouterConfig::make({
                                                                    EndpointHandler::new_packet_handler(ordinary_endpoint, capture),
                                                                    EndpointHandler::new_packet_handler(managed_endpoint, capture),
                                                                })
                                                 .with_sender("sink"),
                                             fixed_clock());
        EXPECT_TRUE(router->enable_managed_variable(managed).is_ok());
        for (auto& p : {packet(ordinary, ordinary_endpoint, 1), packet(managed, managed_endpoint, 2)}) {
            if (nonwaiting) {
                EXPECT_TRUE(router->try_tx_queue(p).is_ok());
            } else {
                EXPECT_TRUE(router->tx_queue(p).is_ok());
            }
        }
        {
            std::lock_guard<std::mutex> g(*lock);
            EXPECT_TRUE(output->empty());
        }
        EXPECT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        std::lock_guard<std::mutex> g(*lock);
        return *output;
    };
    auto old_rows = run(false);
    auto new_rows = run(true);
    EXPECT_EQ(old_rows, new_rows);
    ASSERT_EQ(new_rows.size(), 2u);
    EXPECT_EQ(new_rows[0].first, managed) << "managed scheduling priority is preserved";
}

// Rust names the holder thread "try-tx-core-holder" and the clock checks
// `thread::current().name()`; a thread-local tag is the C++ equivalent.
static thread_local bool is_core_holder_thread = false;

TEST(TryTxQueue, HeldPublicCoreRefusesWithoutWaitingOrAdmittingThenRetriesExactPacket) {
    auto [seed_ty, seed_endpoint] = schema("TRY_TX_QUEUE_HELD_SEED");
    auto [ty, endpoint] = schema("TRY_TX_QUEUE_HELD_CONTROL");
    auto armed = std::make_shared<std::atomic<bool>>(false);
    struct Paused {
        std::mutex lock;
        bool finished = false;
        std::condition_variable cv;
    };
    auto paused = std::make_shared<Paused>();
    struct Release {
        std::shared_ptr<Paused> paused;
        bool done = false;
        void release() {
            if (done) return;
            done = true;
            {
                std::lock_guard<std::mutex> g(paused->lock);
                paused->finished = true;
            }
            paused->cv.notify_all();
        }
        ~Release() { release(); }
    };
    Release release{paused};
    auto entered = std::make_shared<std::promise<void>>();
    auto reached = entered->get_future();
    auto entered_once = std::make_shared<std::once_flag>();
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    using Received = std::tuple<uint64_t, uint64_t, std::vector<uint8_t>>;
    auto received_lock = std::make_shared<std::mutex>();
    auto received = std::make_shared<std::vector<Received>>();
    auto router = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(
                               endpoint,
                               [calls, received_lock, received](const Packet& p) -> Result<void> {
                                   calls->fetch_add(1);
                                   std::lock_guard<std::mutex> g(*received_lock);
                                   received->emplace_back(p.packet_id(), p.timestamp(),
                                                          std::vector<uint8_t>(p.payload().begin(), p.payload().end()));
                                   return Ok();
                               })})
            .with_sender("sink"),
        router::make_fn_clock([armed, paused, entered, entered_once] {
            if (armed->load() && is_core_holder_thread) {
                std::call_once(*entered_once, [&] { entered->set_value(); });
                std::unique_lock<std::mutex> finished(paused->lock);
                paused->cv.wait(finished, [&] { return paused->finished; });
            }
            return uint64_t{10};
        }));
    ASSERT_TRUE(router->enable_managed_variable(seed_ty).is_ok());
    auto held_router = router;
    armed->store(true);
    std::promise<Result<void>> holder_result;
    auto holder_done = holder_result.get_future();
    std::thread holder([held_router, &holder_result, seed_ty = seed_ty, seed_endpoint = seed_endpoint] {
        is_core_holder_thread = true;
        holder_result.set_value(held_router->seed_managed_variable(packet(seed_ty, seed_endpoint, 1)));
    });
    if (reached.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
        release.release();
        holder.join();
        FAIL() << "actual public managed-cache clock reached under router core";
    }
    auto candidate = packet(ty, endpoint, 7);
    const uint64_t identity = candidate.packet_id();
    const auto started = std::chrono::steady_clock::now();
    auto refusal = router->try_tx_queue(candidate);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    release.release();
    holder.join();
    ASSERT_TRUE(holder_done.get().is_ok());
    ASSERT_TRUE(refusal.is_err());
    EXPECT_EQ(refusal.error(), TelemetryError::Io("router core busy"));
    EXPECT_LT(elapsed, std::chrono::milliseconds(100))
        << "core contention must not wait: "
        << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() << "us";
    EXPECT_FALSE(router->has_queued_work());
    EXPECT_EQ(calls->load(), 0u);
    ASSERT_TRUE(router->try_tx_queue(candidate).is_ok());
    EXPECT_TRUE(router->has_queued_work());
    EXPECT_EQ(calls->load(), 0u) << "admission must not call endpoint handlers";
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    std::lock_guard<std::mutex> g(*received_lock);
    const std::vector<Received> expected = {Received{identity, 10, std::vector<uint8_t>{7}}};
    EXPECT_EQ(*received, expected);
}

// Upstream: a panic inside the clock while the holder thread has the router
// core poisons the core's mutex, and the later try_tx_queue must panic with
// "RouterMutex poisoned" rather than return the retryable "router core
// busy". C++ mutexes are never poisoned and a failure inside a callback
// cannot unwind through the router (library code never throws): the
// equivalent fatal outcome is that the process terminates at the failure,
// so no later call can ever observe a retryable busy result. This death
// test keeps the scenario and checks that it is fatal; the "RouterMutex
// poisoned" message itself has no C++ counterpart.
static void poisoned_core_scenario() {
    auto [ty, endpoint] = schema("TRY_TX_QUEUE_POISON_CORE");
    auto armed = std::make_shared<std::atomic<bool>>(false);
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("poison-probe"),
                                         router::make_fn_clock([armed] {
                                             if (armed->load()) {
                                                 std::fputs("deliberate core poison\n", stderr);
                                                 std::abort();
                                             }
                                             return uint64_t{10};
                                         }));
    if (router->enable_managed_variable(ty).is_err()) std::exit(2);
    armed->store(true);
    auto holder = router;
    std::thread([holder, ty = ty, endpoint = endpoint] {
        (void)holder->seed_managed_variable(packet(ty, endpoint, 1));
    }).join();
    // Unreachable: the holder's failure is fatal.
    auto busy = router->try_tx_queue(packet(ty, endpoint, 2));
    std::fprintf(stderr, "retryable result: %d\n", busy.is_ok() ? 1 : 0);
    std::exit(0);
}

TEST(TryTxQueue, PoisonedPublicCorePanicsInsteadOfReportingRetryableBusy) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(poisoned_core_scenario(), "deliberate core poison");
}

}  // namespace try_tx_queue

#endif  // SEDSNET_FEATURE_STD
