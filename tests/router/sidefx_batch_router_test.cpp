// Port of upstream src/tests/batch_router.rs (router.rs:
// `#[cfg(all(test, feature = "std", feature = "batch-delta"))]`):
// router-owned delta batching end to end: two (or three) routers wired side
// to side, real discovery, a manual clock.
//
// Adaptation: upstream sets the batching delay per test thread
// (`set_test_batch_max_delay_ms`, thread-local) because cargo runs tests on
// separate threads. GoogleTest runs every test on one thread, so the fixture
// clears the setting again after each test (other suites expect frames to
// leave at once).
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_BATCH_DELTA

#include <algorithm>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "discovery.hpp"
#include "message_meta.hpp"
#include "router.hpp"
#include "side_transport_test_support.hpp"
#include "wire_bundle.hpp"
#include "wire_bundle/batch.hpp"

namespace sedsnet::router {
// Upstream `#[cfg(test)] batch_tx::cache_not_exempt_for_test`, defined in
// src/router/batch_tx.cpp behind SEDSNET_TEST_HOOKS.
void cache_not_exempt_for_test(DataType ty);
}  // namespace sedsnet::router

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using sedsnet::test::Bytes;
using sedsnet::wire_bundle::batch::is_batch;

using Clock64 = std::shared_ptr<std::atomic<uint64_t>>;

struct Wire {
    std::mutex mu;
    std::deque<Bytes> q;

    std::vector<Bytes> drain() {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<Bytes> out(q.begin(), q.end());
        q.clear();
        return out;
    }
    std::vector<Bytes> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return std::vector<Bytes>(q.begin(), q.end());
    }
    void push(std::span<const uint8_t> f) {
        std::lock_guard<std::mutex> lock(mu);
        q.emplace_back(f.begin(), f.end());
    }
    bool empty() {
        std::lock_guard<std::mutex> lock(mu);
        return q.empty();
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        q.clear();
    }
};
using WireRef = std::shared_ptr<Wire>;

DataType bd_type(std::string_view name, MessageElement element, ReliableMode reliable) {
    return test::radio_type(name, element, reliable);
}

DataType data_ty() {
    return bd_type("BR_TEST_DATA", MessageElement::Static(6, MessageDataType::Float32, MessageClass::Data),
                   ReliableMode::None);
}
DataType ordered_ty() {
    return bd_type("BR_TEST_ORDERED", MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
                   ReliableMode::Ordered);
}
DataType unordered_ty() {
    return bd_type("BR_TEST_UNORDERED", MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
                   ReliableMode::Unordered);
}
DataType registered(std::string_view name, MessageElement element, ReliableMode reliable, uint8_t priority) {
    test::ensure_common_test_schema();
    if (auto known = DataType::try_named(name)) return *known;
    DataEndpoint ep = DataEndpoint::named("RADIO");
    auto made = config::register_data_type(name, element, std::span<const DataEndpoint>(&ep, 1), reliable, priority);
    if (made.is_err()) std::abort();
    return made.value();
}
DataType bd_fault(std::string_view name, ReliableMode reliable) {
    return registered(name, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Error), reliable, 0);
}
/// ABORT-shaped without any scheduling class: unordered reliable, schema
/// priority 0, `Error` class.
DataType fault_ty() { return bd_fault("BR_TEST_FAULT", ReliableMode::Unordered); }
/// An `Error`-class type that is not even reliable.
DataType fault_plain_ty() { return bd_fault("BR_TEST_FAULT_PLAIN", ReliableMode::None); }
/// A small byte type: an addressed frame of it is a "small frozen control"
/// and gets a priority boost that a broadcast frame of it does not.
DataType small_ty() {
    return bd_type("BR_TEST_SMALL", MessageElement::Static(4, MessageDataType::UInt8, MessageClass::Data),
                   ReliableMode::None);
}
/// A command-like type: schema priority above the bypass threshold.
DataType command_ty() {
    return registered("BR_TEST_COMMAND", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                      ReliableMode::Ordered, 200);
}

struct Node {
    std::shared_ptr<Router> router;
    RouterSideId side = 0;
    WireRef out;
    std::shared_ptr<std::mutex> seen_mu;
    std::shared_ptr<std::vector<std::pair<uint32_t, uint64_t>>> seen;
};

/// A router named `name` whose one side writes to `out`. `refuse`: 0 takes
/// every frame, 1 refuses as busy (transient), 2 fails for good.
Node node(const std::string& name, const Clock64& clock, size_t max_frame,
          std::shared_ptr<std::atomic<uint8_t>> refuse) {
    (void)data_ty(), (void)ordered_ty(), (void)unordered_ty(), (void)command_ty();
    (void)fault_ty(), (void)fault_plain_ty(), (void)small_ty();
    auto seen_mu = std::make_shared<std::mutex>();
    auto seen = std::make_shared<std::vector<std::pair<uint32_t, uint64_t>>>();
    // Senders (names ending in A) have no endpoint of their own, like a
    // board whose telemetry is for the station.
    std::vector<EndpointHandler> handlers;
    if (name.back() != 'A') {
        handlers.push_back(EndpointHandler::new_packet_handler(
            DataEndpoint::named("RADIO"), [seen_mu, seen](const Packet& pkt) -> Result<void> {
                std::lock_guard<std::mutex> lock(*seen_mu);
                seen->emplace_back(pkt.data_type().as_u32(), pkt.timestamp());
                return Ok();
            }));
    }
    RouterConfig cfg = RouterConfig::make(std::move(handlers)).with_sender(name);
    Clock64 c = clock;
    auto router = Router::new_with_clock(cfg, make_fn_clock([c] { return c->load(std::memory_order_relaxed); }));
    auto out = std::make_shared<Wire>();
    RouterSideOptions opts = RouterSideOptions{}.with_point_to_point();
    opts.max_frame_bytes = max_frame;
    const RouterSideId side = router->add_side_packed_with_options(
        "link",
        [refuse, out](std::span<const uint8_t> frame) -> Result<void> {
            switch (refuse->load(std::memory_order_relaxed)) {
                case 1: return Err(TelemetryError::Io("side tx busy"));
                case 2: return Err(TelemetryError::HandlerError("link broken"));
                default: break;
            }
            out->push(frame);
            return Ok();
        },
        opts);
    return Node{router, side, out, seen_mu, seen};
}

std::shared_ptr<std::atomic<uint8_t>> refuse_flag(uint8_t v = 0) {
    return std::make_shared<std::atomic<uint8_t>>(v);
}

/// Deliver everything on the wires until both sides are quiet.
void pump(const Node& a, const Node& b, std::vector<Bytes>& log) {
    for (int round = 0; round < 64; ++round) {
        bool moved = false;
        const std::pair<const Node*, const Node*> dirs[] = {{&a, &b}, {&b, &a}};
        for (auto [from, to] : dirs) {
            for (auto& f : from->out->drain()) {
                moved = true;
                if (from == &a) {
                    log.push_back(f);
                }
                (void)to->router->rx_packed_from_side(f, to->side);
            }
        }
        ASSERT_TRUE(a.router->process_all_queues().is_ok());
        ASSERT_TRUE(b.router->process_all_queues().is_ok());
        if (!moved && a.out->empty() && b.out->empty()) {
            return;
        }
    }
}

std::pair<Node, Node> pair(const Clock64& clock, size_t max_frame) {
    Node a = node("BR_A", clock, max_frame, refuse_flag());
    Node b = node("BR_B", clock, max_frame, refuse_flag());
    std::vector<Bytes> log;
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(a.router->announce_discovery().is_ok());
        EXPECT_TRUE(b.router->announce_discovery().is_ok());
        pump(a, b, log);
        clock->fetch_add(100, std::memory_order_relaxed);
        a.router->flush_side_batches();
        b.router->flush_side_batches();
        pump(a, b, log);
    }
    return {std::move(a), std::move(b)};
}

void send(const Node& n, DataType ty, uint64_t ts, float v) {
    size_t len;
    const uint32_t x = ty.as_u32();
    if (x == command_ty().as_u32() || x == fault_ty().as_u32() || x == fault_plain_ty().as_u32()) {
        len = 0;
    } else if (x == small_ty().as_u32()) {
        const std::vector<uint8_t> bytes(4, static_cast<uint8_t>(v));
        ASSERT_TRUE(n.router->log_queue_ts<uint8_t>(ty, ts, std::span<const uint8_t>(bytes)).is_ok());
        return;
    } else if (x == ordered_ty().as_u32() || x == unordered_ty().as_u32()) {
        len = 3;
    } else {
        len = 6;
    }
    if (len == 0) {
        const uint8_t one = static_cast<uint8_t>(v);
        ASSERT_TRUE(n.router->log_queue_ts<uint8_t>(ty, ts, std::span<const uint8_t>(&one, 1)).is_ok());
    } else {
        const std::vector<float> vals(len, v);
        ASSERT_TRUE(n.router->log_queue_ts<float>(ty, ts, std::span<const float>(vals)).is_ok());
    }
}

std::vector<uint64_t> received(const Node& n, DataType ty) {
    std::lock_guard<std::mutex> lock(*n.seen_mu);
    std::vector<uint64_t> out;
    for (const auto& [t, ts] : *n.seen) {
        if (t == ty.as_u32()) out.push_back(ts);
    }
    return out;
}

std::vector<uint64_t> range_ts(uint64_t base, uint64_t n, uint64_t step) {
    std::vector<uint64_t> out;
    for (uint64_t i = 0; i < n; ++i) out.push_back(base + i * step);
    return out;
}

size_t count_batches(const std::vector<Bytes>& log) {
    size_t n = 0;
    for (const auto& f : log) n += is_batch(f) ? 1 : 0;
    return n;
}

constexpr uint64_t T0 = 1'767'225'607'000ULL;

/// Batching is off by default: turn it on with the radio budget for this
/// test only (see the file comment).
class SidefxBatchRouter : public ::testing::Test {
protected:
    void SetUp() override { config::set_test_batch_max_delay_ms(50); }
    void TearDown() override { config::set_test_batch_max_delay_ms(std::nullopt); }
};

Clock64 new_clock() { return std::make_shared<std::atomic<uint64_t>>(1'000); }

TEST_F(SidefxBatchRouter, data_waits_for_the_delay_then_arrives_in_one_batch) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    for (uint64_t i = 0; i < 4; ++i) {
        send(a, data_ty(), T0 + i * 10, static_cast<float>(i));
    }
    pump(a, b, log);
    EXPECT_EQ(count_batches(log), 0u) << "nothing goes out before the delay";
    EXPECT_EQ(a.router->side_batch_pending(a.side), 4u);
    EXPECT_TRUE(received(b, data_ty()).empty());
    clock->fetch_add(static_cast<uint64_t>(config::runtime_batch_max_delay_ms()), std::memory_order_relaxed);
    pump(a, b, log);
    std::vector<Bytes> batches;
    for (const auto& f : log)
        if (is_batch(f)) batches.push_back(f);
    ASSERT_EQ(batches.size(), 1u) << "one batch frame";
    EXPECT_LE(batches[0].size(), 160u);
    EXPECT_EQ(a.router->side_batch_pending(a.side), 0u);
    EXPECT_EQ(received(b, data_ty()), range_ts(T0, 4, 10));
}

TEST_F(SidefxBatchRouter, commands_never_wait_behind_a_batch) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    send(a, data_ty(), T0, 1.0f);
    send(a, data_ty(), T0 + 10, 2.0f);
    pump(a, b, log);
    EXPECT_EQ(a.router->side_batch_pending(a.side), 2u);
    send(a, command_ty(), T0 + 20, 7.0f);
    pump(a, b, log);
    // The command arrived at once, alone; the data still waits.
    EXPECT_EQ(received(b, command_ty()), std::vector<uint64_t>{T0 + 20});
    EXPECT_TRUE(received(b, data_ty()).empty());
    EXPECT_EQ(a.router->side_batch_pending(a.side), 2u);
    clock->fetch_add(60, std::memory_order_relaxed);
    pump(a, b, log);
    EXPECT_EQ(received(b, data_ty()), (std::vector<uint64_t>{T0, T0 + 10}));
}

TEST_F(SidefxBatchRouter, full_batches_go_out_at_once_within_the_frame_budget) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    for (uint64_t i = 0; i < 40; ++i) {
        send(a, data_ty(), T0 + i * 10, static_cast<float>(i % 7));
    }
    pump(a, b, log);
    std::vector<Bytes> batches;
    for (const auto& f : log)
        if (is_batch(f)) batches.push_back(f);
    EXPECT_GE(batches.size(), 2u) << "full batches leave without waiting";
    const size_t cap = std::min<size_t>(config::runtime_batch_max_bytes(), 192);
    for (const auto& f : batches) EXPECT_LE(f.size(), cap);
    clock->fetch_add(60, std::memory_order_relaxed);
    pump(a, b, log);
    EXPECT_EQ(received(b, data_ty()), range_ts(T0, 40, 10));
}

TEST_F(SidefxBatchRouter, reliable_types_never_wait) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    send(a, data_ty(), T0, 1.0f);
    for (uint64_t i = 0; i < 3; ++i) {
        send(a, unordered_ty(), T0 + 1 + i, static_cast<float>(i));
    }
    pump(a, b, log);
    auto got = received(b, unordered_ty());
    std::sort(got.begin(), got.end());
    EXPECT_EQ(got, (std::vector<uint64_t>{T0 + 1, T0 + 2, T0 + 3})) << "sent at once";
    EXPECT_EQ(a.router->side_batch_pending(a.side), 1u) << "only the data waits";
}

TEST_F(SidefxBatchRouter, ordered_streams_never_wait) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    send(a, data_ty(), T0, 1.0f);
    for (uint64_t i = 0; i < 4; ++i) {
        send(a, ordered_ty(), T0 + 1 + i, static_cast<float>(i));
    }
    pump(a, b, log);
    EXPECT_EQ(received(b, ordered_ty()), range_ts(T0 + 1, 4, 1)) << "ordered frames go out at once, in order";
    EXPECT_EQ(a.router->side_batch_pending(a.side), 1u) << "the data frame waits";
    EXPECT_TRUE(received(b, data_ty()).empty());
}

TEST_F(SidefxBatchRouter, duplicate_batches_are_suppressed_per_item) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    for (uint64_t i = 0; i < 3; ++i) {
        send(a, data_ty(), T0 + i, static_cast<float>(i));
    }
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    a.router->flush_side_batches();
    const auto frames = a.out->drain();
    auto it = std::find_if(frames.begin(), frames.end(), [](const Bytes& f) { return is_batch(f); });
    ASSERT_NE(it, frames.end());
    const Bytes batch = *it;
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(b.router->rx_packed_from_side(batch, b.side).is_ok());
        pump(a, b, log);
    }
    EXPECT_EQ(received(b, data_ty()), (std::vector<uint64_t>{T0, T0 + 1, T0 + 2}));
}

TEST_F(SidefxBatchRouter, a_refused_batch_stays_pending_until_the_side_takes_it) {
    auto clock = new_clock();
    auto refuse = refuse_flag();
    Node a = node("BR_RA", clock, 192, refuse);
    Node b = node("BR_RB", clock, 192, refuse_flag());
    std::vector<Bytes> log;
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(a.router->announce_discovery().is_ok());
        ASSERT_TRUE(b.router->announce_discovery().is_ok());
        pump(a, b, log);
        clock->fetch_add(100, std::memory_order_relaxed);
        a.router->flush_side_batches();
        pump(a, b, log);
    }
    send(a, data_ty(), T0, 1.0f);
    send(a, data_ty(), T0 + 1, 2.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    refuse->store(1, std::memory_order_relaxed);
    clock->fetch_add(60, std::memory_order_relaxed);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->side_batch_pending(a.side), 2u) << "kept after refusal";
    refuse->store(0, std::memory_order_relaxed);
    pump(a, b, log);
    EXPECT_EQ(received(b, data_ty()), (std::vector<uint64_t>{T0, T0 + 1}));
}

/// A -> R (two sides) -> B; every hop negotiates batching.
struct Chain {
    Node a;
    Node b;
    std::shared_ptr<Router> relay;
    RouterSideId ra = 0;
    RouterSideId rb = 0;
    WireRef to_a;
    WireRef to_b;
    /// Every frame the relay sent B.
    std::vector<Bytes> b_in;

    explicit Chain(const Clock64& clock)
        : a(node("BR_XA", clock, 192, refuse_flag())), b(node("BR_XB", clock, 192, refuse_flag())) {
        Clock64 c = clock;
        relay = Router::new_with_clock(RouterConfig::make({}).with_sender("BR_XR"),
                                       make_fn_clock([c] { return c->load(std::memory_order_relaxed); }));
        to_a = std::make_shared<Wire>();
        to_b = std::make_shared<Wire>();
        RouterSideOptions opts = RouterSideOptions{}.with_point_to_point();
        opts.max_frame_bytes = 192;
        WireRef ta = to_a;
        WireRef tb = to_b;
        ra = relay->add_side_packed_with_options(
            "a",
            [ta](std::span<const uint8_t> f) -> Result<void> {
                ta->push(f);
                return Ok();
            },
            opts);
        rb = relay->add_side_packed_with_options(
            "b",
            [tb](std::span<const uint8_t> f) -> Result<void> {
                tb->push(f);
                return Ok();
            },
            opts);
        for (int i = 0; i < 4; ++i) {
            EXPECT_TRUE(a.router->announce_discovery().is_ok());
            EXPECT_TRUE(b.router->announce_discovery().is_ok());
            EXPECT_TRUE(relay->announce_discovery().is_ok());
            run(clock, 100);
        }
        b_in.clear();
    }

    /// Move frames until quiet, then advance the clock by `step`.
    void run(const Clock64& clock, uint64_t step) {
        for (int i = 0; i < 32; ++i) {
            for (auto& f : a.out->drain()) (void)relay->rx_packed_from_side(f, ra);
            for (auto& f : b.out->drain()) (void)relay->rx_packed_from_side(f, rb);
            EXPECT_TRUE(relay->process_all_queues().is_ok());
            for (auto& f : to_a->drain()) (void)a.router->rx_packed_from_side(f, a.side);
            for (auto& f : to_b->drain()) {
                b_in.push_back(f);
                (void)b.router->rx_packed_from_side(f, b.side);
            }
            EXPECT_TRUE(a.router->process_all_queues().is_ok());
            EXPECT_TRUE(b.router->process_all_queues().is_ok());
        }
        clock->fetch_add(step, std::memory_order_relaxed);
    }
};

TEST_F(SidefxBatchRouter, a_relay_unpacks_and_batches_again_per_side) {
    auto clock = new_clock();
    Chain chain(clock);
    for (uint64_t i = 0; i < 5; ++i) {
        send(chain.a, data_ty(), T0 + i * 10, static_cast<float>(i));
    }
    for (int i = 0; i < 4; ++i) {
        chain.run(clock, 60);
    }
    EXPECT_EQ(received(chain.b, data_ty()), range_ts(T0, 5, 10));
    EXPECT_GT(count_batches(chain.b_in), 0u) << "the relay batched its egress too";
}

/// ABORT-shaped traffic never waits, on the sender or on a relay, though no
/// application called `set_type_scheduling_class` for it.
TEST_F(SidefxBatchRouter, fault_types_never_wait_even_without_a_scheduling_class) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    send(a, data_ty(), T0, 1.0f);
    send(a, fault_ty(), T0 + 1, 1.0f);
    send(a, fault_plain_ty(), T0 + 2, 1.0f);
    pump(a, b, log);
    EXPECT_EQ(received(b, fault_ty()), std::vector<uint64_t>{T0 + 1});
    EXPECT_EQ(received(b, fault_plain_ty()), std::vector<uint64_t>{T0 + 2});
    EXPECT_EQ(a.router->side_batch_pending(a.side), 1u) << "only the data waits";

    Chain chain(clock);
    // The relay holds a data batch for B when the faults pass through it. A
    // batches it first; once A's delay passes the relay holds it.
    send(chain.a, data_ty(), T0 + 10, 1.0f);
    chain.run(clock, 60);
    chain.run(clock, 0);
    EXPECT_EQ(chain.relay->side_batch_pending(chain.rb), 1u);
    send(chain.a, fault_ty(), T0 + 11, 1.0f);
    send(chain.a, fault_plain_ty(), T0 + 12, 1.0f);
    chain.run(clock, 0);
    EXPECT_EQ(received(chain.b, fault_ty()), std::vector<uint64_t>{T0 + 11});
    EXPECT_EQ(received(chain.b, fault_plain_ty()), std::vector<uint64_t>{T0 + 12});
    EXPECT_TRUE(received(chain.b, data_ty()).empty()) << "the data still waits";
}

TEST_F(SidefxBatchRouter, a_due_batch_leaves_after_the_queued_commands) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    send(a, data_ty(), T0, 1.0f);
    send(a, data_ty(), T0 + 1, 2.0f);
    pump(a, b, log);
    EXPECT_EQ(a.router->side_batch_pending(a.side), 2u);
    clock->fetch_add(60, std::memory_order_relaxed);
    // The batch is due and a command waits in the queue: the command first.
    send(a, command_ty(), T0 + 2, 7.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    const auto frames = a.out->drain();
    ASSERT_GE(frames.size(), 2u) << frames.size() << " frames";
    EXPECT_FALSE(is_batch(frames[0])) << "the command leaves first";
    EXPECT_TRUE(is_batch(frames.back())) << "then the batch";
}

/// An addressed frame of a small byte type is boosted past the bypass line;
/// broadcast frames of that type wait in the batch. The boosted frame sends
/// the batch first, so the type's frames keep their order.
TEST_F(SidefxBatchRouter, a_frame_skipping_the_batch_sends_its_type_first) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    send(a, small_ty(), T0, 1.0f);
    send(a, small_ty(), T0 + 1, 2.0f);
    pump(a, b, log);
    EXPECT_EQ(a.router->side_batch_pending(a.side), 2u);
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto made = Packet::make(small_ty(), std::span<const DataEndpoint>(&ep, 1), "BR_A", T0 + 2,
                             test::shared(Bytes(4, 3)));
    ASSERT_TRUE(made.is_ok());
    const std::string_view names[] = {"BR_B"};
    auto prepared = a.router->prepare_targeted_packet(std::move(made).value(), names);
    ASSERT_TRUE(prepared.is_ok());
    Packet pkt = std::move(prepared.value()).into_packet();
    ASSERT_TRUE(a.router->tx_queue(std::move(pkt)).is_ok());
    pump(a, b, log);
    EXPECT_EQ(received(b, small_ty()), (std::vector<uint64_t>{T0, T0 + 1, T0 + 2}));
    EXPECT_EQ(a.router->side_batch_pending(a.side), 0u);
}

TEST_F(SidefxBatchRouter, a_batch_the_side_fails_for_good_is_dropped_and_counted) {
    auto clock = new_clock();
    auto refuse = refuse_flag();
    Node a = node("BR_FA", clock, 192, refuse);
    Node b = node("BR_FB", clock, 192, refuse_flag());
    std::vector<Bytes> log;
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(a.router->announce_discovery().is_ok());
        ASSERT_TRUE(b.router->announce_discovery().is_ok());
        pump(a, b, log);
        clock->fetch_add(100, std::memory_order_relaxed);
        pump(a, b, log);
    }
    send(a, data_ty(), T0, 1.0f);
    send(a, data_ty(), T0 + 1, 2.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->side_batch_pending(a.side), 2u);
    const uint64_t failures = a.router->state.lock()->total_handler_failures;
    refuse->store(2, std::memory_order_relaxed);
    clock->fetch_add(60, std::memory_order_relaxed);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->side_batch_pending(a.side), 0u) << "not kept forever";
    EXPECT_GE(a.router->state.lock()->total_handler_failures, failures + 2);
    // The side works again: new data goes through.
    refuse->store(0, std::memory_order_relaxed);
    send(a, data_ty(), T0 + 2, 3.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    clock->fetch_add(60, std::memory_order_relaxed);
    pump(a, b, log);
    EXPECT_EQ(received(b, data_ty()), std::vector<uint64_t>{T0 + 2});
}

/// The node table is not negotiated: a batch using it is undecodable for a
/// peer whose table differs, so the router's batches never use it.
TEST_F(SidefxBatchRouter, router_batches_never_use_the_node_table) {
    auto clock = new_clock();
    auto [a, b] = pair(clock, 192);
    std::vector<Bytes> log;
    // The table every SEDS build shares (as the compact-bundle tests set it,
    // so tests sharing a process see the same one); never cleared.
    static const std::string_view NODES[] = {"GS", "RRLS", "RF", "FC", "PB", "AB", "VB", "GB", "DAQ"};
    wire_bundle::set_node_table(NODES);
    for (uint64_t i = 0; i < 3; ++i) {
        send(a, data_ty(), T0 + i, static_cast<float>(i));
    }
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    a.router->flush_side_batches();
    const auto frames = a.out->snapshot();
    auto it = std::find_if(frames.begin(), frames.end(), [](const Bytes& f) { return is_batch(f); });
    ASSERT_NE(it, frames.end());
    EXPECT_EQ((*it)[1] & wire_bundle::batch::BATCH_TABLE, 0) << "no node table";
    pump(a, b, log);
    EXPECT_EQ(received(b, data_ty()), (std::vector<uint64_t>{T0, T0 + 1, T0 + 2}));
}

TEST_F(SidefxBatchRouter, the_next_batch_deadline_tells_a_loop_how_long_it_may_sleep) {
    auto clock = new_clock();
    auto [a, b_unused] = pair(clock, 192);
    (void)b_unused;
    EXPECT_EQ(a.router->next_batch_deadline_ms(), std::nullopt);
    send(a, data_ty(), T0, 1.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->next_batch_deadline_ms(), std::optional<uint64_t>(50));
    clock->fetch_add(20, std::memory_order_relaxed);
    EXPECT_EQ(a.router->next_batch_deadline_ms(), std::optional<uint64_t>(30));
    clock->fetch_add(40, std::memory_order_relaxed);
    EXPECT_EQ(a.router->next_batch_deadline_ms(), std::optional<uint64_t>(0));
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->next_batch_deadline_ms(), std::nullopt);
}

TEST_F(SidefxBatchRouter, removing_a_side_forgets_its_batch) {
    auto clock = new_clock();
    auto [a, b_unused] = pair(clock, 192);
    (void)b_unused;
    send(a, data_ty(), T0, 1.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->side_batch_pending(a.side), 1u);
    ASSERT_TRUE(a.router->remove_side(a.side).is_ok());
    EXPECT_FALSE(a.router->batch_pending.load(std::memory_order_relaxed));
    EXPECT_EQ(a.router->next_batch_deadline_ms(), std::nullopt);
}

TEST_F(SidefxBatchRouter, peers_without_the_capability_get_single_frames) {
    // A peer that does not advertise BATCH_DELTA: frames go out alone.
    auto clock = new_clock();
    Node a = node("BR_NA", clock, 192, refuse_flag());
    discovery::LinkCapabilities caps = RouterSideOptions{}.link_capabilities();
    caps.flags &= ~(discovery::LINK_CAPABILITY_BATCH_DELTA | discovery::LINK_CAPABILITY_BATCH_LZ |
                    discovery::LINK_CAPABILITY_BATCH_ZSTD);
    discovery::AddressAdvertisement adv;
    adv.hostname = "BR_OLD";
    adv.address = packet::sender_address_u32("BR_OLD");
    adv.requested_address = 0;
    adv.mode = discovery::ADDRESS_MODE_STATIC;
    adv.state = discovery::ADDRESS_STATE_APPROVED;
    adv.birth_ms = 1;
    adv.owner_hash = 7;
    adv.reachable_endpoints = {DataEndpoint::named("RADIO")};
    adv.link_capabilities = caps;
    auto ad = discovery::build_discovery_address("BR_OLD", 1'000, adv);
    ASSERT_TRUE(ad.is_ok());
    ASSERT_TRUE(a.router->rx_from_side(ad.value(), a.side).is_ok());
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    a.out->clear();
    for (uint64_t i = 0; i < 3; ++i) {
        send(a, data_ty(), T0 + i, 1.0f);
    }
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->side_batch_pending(a.side), 0u);
    const auto frames = a.out->drain();
    EXPECT_GE(frames.size(), 3u);
    EXPECT_EQ(count_batches(frames), 0u);
}

/// Peers can change while a batch waits: with no live peer that takes
/// batches at departure, the waiting frames go out one by one.
TEST_F(SidefxBatchRouter, a_batch_whose_peers_went_away_leaves_as_single_frames) {
    auto clock = new_clock();
    auto [a, b_unused] = pair(clock, 192);
    (void)b_unused;
    send(a, data_ty(), T0, 1.0f);
    send(a, data_ty(), T0 + 1, 2.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    EXPECT_EQ(a.router->side_batch_pending(a.side), 2u);
    a.out->clear();
    // B falls silent for an hour.
    clock->fetch_add(3'600'000, std::memory_order_relaxed);
    a.router->flush_side_batches();
    const auto frames = a.out->drain();
    EXPECT_EQ(frames.size(), 2u);
    EXPECT_EQ(count_batches(frames), 0u);
    EXPECT_EQ(a.router->side_batch_pending(a.side), 0u);
}

/// Exemption by type, not only by priority: SEDSnet's control types never
/// wait whatever `batch_bypass_priority` says; an urgent class set later
/// takes effect at once through the per-type cache.
TEST_F(SidefxBatchRouter, control_and_urgent_types_are_exempt_by_type) {
    (void)data_ty(), (void)fault_plain_ty();
    for (DataType ty : {DataType::RELIABLE_ACK, DataType::DISCOVERY_ANNOUNCE, DataType::MANAGED_VARIABLE_VALUE,
                        fault_plain_ty(), unordered_ty()}) {
        EXPECT_TRUE(batch_exempt_type(ty)) << ty.debug_string();
    }
    const DataType ty = bd_type("BR_TEST_LATER_URGENT",
                                MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                ReliableMode::None);
    EXPECT_FALSE(batch_exempt_type(data_ty()));
    EXPECT_FALSE(batch_exempt_type(ty));
    EXPECT_FALSE(batch_exempt_type(ty)) << "cached answer";
    EXPECT_TRUE(set_type_scheduling_class(ty, -1));
    EXPECT_TRUE(batch_exempt_type(ty)) << "urgent now";
    EXPECT_TRUE(set_type_scheduling_class(ty, 1));
    EXPECT_FALSE(batch_exempt_type(ty));
}

TEST_F(SidefxBatchRouter, the_waiting_type_bits_follow_the_batches) {
    auto clock = new_clock();
    auto [a, b_unused] = pair(clock, 192);
    (void)b_unused;
    EXPECT_EQ(a.router->batch_types.load(std::memory_order_relaxed), 0u);
    send(a, data_ty(), T0, 1.0f);
    ASSERT_TRUE(a.router->process_all_queues().is_ok());
    const uint32_t bit = uint32_t{1} << (data_ty().as_u32() % 32);
    EXPECT_NE(a.router->batch_types.load(std::memory_order_relaxed) & bit, 0u);
    a.router->flush_side_batches();
    EXPECT_EQ(a.router->batch_types.load(std::memory_order_relaxed), 0u);
}

DataType plain_type(std::string_view name, ReliableMode reliable, uint8_t priority) {
    return registered(name, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), reliable,
                      priority);
}

/// Commands never batch by their type, not only by the priority a frame
/// carries against `batch_bypass_priority`.
TEST_F(SidefxBatchRouter, command_types_are_exempt_by_type) {
    const DataType dac = plain_type("BR_TEST_DAC_SET", ReliableMode::None, 200);
    const DataType named = plain_type("BR_TEST_SET_COMMAND", ReliableMode::None, 10);
    const DataType line = plain_type("BR_TEST_PRIORITY_LINE", ReliableMode::None, 128);
    const DataType below = plain_type("BR_TEST_PRIORITY_BELOW", ReliableMode::None, 127);
    const DataType commanded = plain_type("BR_TEST_COMMANDED", ReliableMode::None, 10);
    for (DataType ty : {dac, named, line}) {
        EXPECT_TRUE(batch_exempt_type(ty)) << ty.debug_string();
    }
    for (DataType ty : {below, commanded, data_ty()}) {
        EXPECT_FALSE(batch_exempt_type(ty)) << ty.debug_string();
    }
}

/// A type with a small fixed id, which the exempt cache keeps (named types
/// get hashed ids above its range).
DataType small_id_type(uint32_t id, std::string_view name, ReliableMode reliable, uint8_t priority) {
    test::ensure_common_test_schema();
    if (auto known = DataType::try_named(name)) return *known;
    DataEndpoint ep = DataEndpoint::named("RADIO");
    auto made = config::register_data_type_id(DataType(id), name,
                                              MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                              std::span<const DataEndpoint>(&ep, 1), reliable, priority);
    if (made.is_err()) std::abort();
    return made.value();
}

#if defined(SEDSNET_TEST_HOOKS) && SEDSNET_TEST_HOOKS
/// A cached "not exempt" (as a stale entry would read once the 15-bit
/// generation in the cache wrapped) cannot make a reliable or command type
/// batch: the cached answer is confirmed against the type's schema.
TEST_F(SidefxBatchRouter, a_stale_cached_answer_fails_toward_exempt) {
    const DataType ordered = small_id_type(0x7A31, "BR_TEST_SMALL_ORDERED", ReliableMode::Ordered, 10);
    const DataType unordered = small_id_type(0x7A32, "BR_TEST_SMALL_UNORDERED", ReliableMode::Unordered, 10);
    const DataType dac = small_id_type(0x7A33, "BR_TEST_SMALL_DAC_SET", ReliableMode::None, 200);
    const DataType data = small_id_type(0x7A34, "BR_TEST_SMALL_DATA", ReliableMode::None, 10);
    for (DataType ty : {ordered, unordered, dac}) {
        cache_not_exempt_for_test(ty);
        EXPECT_TRUE(batch_exempt_type(ty)) << ty.debug_string();
    }
    cache_not_exempt_for_test(data);
    EXPECT_FALSE(batch_exempt_type(data));
}
#endif

}  // namespace

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_BATCH_DELTA
