// Port of upstream src/router/prepared_p2p/tests/lifecycle.rs: prepared P2P
// lifecycle, busy/held paths, budgets and preparation races.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <barrier>
#include <chrono>
#include <future>
#include <numeric>
#include <thread>

#include "p2p_prepared_p2p_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test_p2p;

std::shared_ptr<std::atomic<bool>> flag() { return std::make_shared<std::atomic<bool>>(false); }

TEST(PreparedP2pLifecycle, PreparationIsProtocolInertAndDropDoesNotOpen) {
    auto inside = flag();
    auto r = local(inside);
    const auto before = snapshot(*r);
    {
        auto plan = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 0));
        EXPECT_EQ(snapshot(*r), before);
        EXPECT_EQ(plan.count, 1u);
        auto packet = unwrap(wire_format::unpack_packet(bytes(plan)[0]));
        EXPECT_EQ(packet.timestamp(), 0u);
    }
    EXPECT_EQ(snapshot(*r), before);
}

TEST(PreparedP2pLifecycle, HeldCoreReturnsBusyWithoutLateRetention) {
    auto inside = flag();
    auto r = local(inside);
    auto plan = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9000));
    const auto before = snapshot(*r);
    const auto frozen = bytes(plan);
    {
        std::optional<lock::RouterMutex<RouterInner>::Guard> held(r->state.lock());
        using Outcome = std::pair<Expected<P2pAdmission, TryP2pError>, std::chrono::steady_clock::duration>;
        std::promise<Outcome> promise;
        auto future = promise.get_future();
        std::thread worker([&] {
            const auto start = std::chrono::steady_clock::now();
            auto result = r->try_queue_prepared_p2p(plan);
            promise.set_value(Outcome(std::move(result), std::chrono::steady_clock::now() - start));
        });
        const bool ready = future.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready;
        held.reset();
        worker.join();
        ASSERT_TRUE(ready) << "try API waited for held core";
        auto [outcome, elapsed] = future.get();
        EXPECT_TRUE(is_err(outcome, TryP2pError::Busy));
        EXPECT_LT(elapsed, std::chrono::milliseconds(250));
    }
    EXPECT_EQ(snapshot(*r), before);
    EXPECT_EQ(bytes(plan), frozen);
    inside->store(true);
    auto receipt = unwrap_ok(r->try_queue_prepared_p2p(plan));
    inside->store(false);
    EXPECT_EQ(receipt.frames_queued, 1);
    EXPECT_TRUE(is_err(r->try_queue_prepared_p2p(plan), TryP2pError::AlreadyAdmitted));
}

TEST(PreparedP2pLifecycle, HeldSchemaReturnsBusyWithoutSessionOrSequence) {
    auto inside = flag();
    auto r = local(inside);
    auto plan = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9000));
    const auto before = snapshot(*r);
    {
        auto held = config::try_prepared_schema_guard();
        ASSERT_TRUE(held.has_value());
        // Upstream try-locks from the holding thread (Rust's Mutex reports
        // WouldBlock); a std::mutex try_lock by its owner is undefined, so
        // the admission attempt runs on another thread.
        std::optional<Expected<P2pAdmission, TryP2pError>> result;
        std::thread([&] { result.emplace(r->try_queue_prepared_p2p(plan)); }).join();
        EXPECT_TRUE(is_err(*result, TryP2pError::Busy));
    }
    EXPECT_EQ(snapshot(*r), before);
}

TEST(PreparedP2pLifecycle, LoopbackCallbacksRunOnlyOnWorkerFullLifecycle) {
    auto inside = flag();
    auto r = local(inside);
    auto events = std::make_shared<Shared<std::vector<std::pair<P2pStreamEventKind, std::vector<uint8_t>>>>>();
    auto guard = inside;
    unwrap(r->bind_p2p_stream_port(90, [events, guard](P2pStreamEvent event) -> Result<void> {
        EXPECT_FALSE(guard->load()) << "handler under admission guard";
        std::lock_guard<std::mutex> lk(events->mu);
        events->value.emplace_back(event.kind, std::vector<uint8_t>(event.payload.begin(), event.payload.end()));
        return Ok();
    }));
    auto any = [&](auto pred) {
        auto values = events->clone();
        return std::any_of(values.begin(), values.end(), pred);
    };
    auto open = unwrap(r->prepare_p2p_stream_open(P2pTarget::Address(11), 90, 91, 9000));
    inside->store(true);
    const auto id = unwrap_ok(r->try_queue_prepared_p2p(open)).stream_id;
    inside->store(false);
    EXPECT_TRUE(events->clone().empty());
    unwrap(r->process_all_queues());
    EXPECT_TRUE(any([](const auto& e) { return e.first == P2pStreamEventKind::Accepted; }));
    auto data = unwrap(r->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("retained")), 9001));
    const size_t before = events->clone().size();
    inside->store(true);
    auto receipt = unwrap_ok(r->try_queue_prepared_p2p(data));
    inside->store(false);
    EXPECT_EQ(receipt.sequence, 1u);
    EXPECT_EQ(receipt.frames_queued, 1);
    EXPECT_EQ(events->clone().size(), before);
    unwrap(r->process_all_queues());
    EXPECT_TRUE(any([](const auto& e) { return e.first == P2pStreamEventKind::Data && e.second == v("retained"); }));
    auto close = unwrap(r->prepare_p2p_stream_control(id, P2pStreamOperation::Close(), 9002));
    unwrap_ok(r->try_queue_prepared_p2p(close));
    unwrap(r->process_all_queues());
    EXPECT_TRUE(any([](const auto& e) { return e.first == P2pStreamEventKind::Closed; }));
    auto again = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9003));
    const auto id2 = unwrap_ok(r->try_queue_prepared_p2p(again)).stream_id;
    unwrap(r->process_all_queues());
    auto reset = unwrap(r->prepare_p2p_stream_control(id2, P2pStreamOperation::Reset(), 9004));
    unwrap_ok(r->try_queue_prepared_p2p(reset));
    unwrap(r->process_all_queues());
    EXPECT_TRUE(any([](const auto& e) { return e.first == P2pStreamEventKind::Reset; }));
}

TEST(PreparedP2pLifecycle, RouterRevisionAndCounterExhaustionDoNotAba) {
    auto inside = flag();
    auto r = local(inside);
    auto other = local(inside);
    auto plan = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9000));
    const auto before = snapshot(*r);
    EXPECT_TRUE(is_err(other->try_queue_prepared_p2p(plan), TryP2pError::Stale));
    EXPECT_EQ(snapshot(*r), before);
    r->set_sender("OTHER");
    r->set_sender("LOCAL");
    EXPECT_TRUE(is_err(r->try_queue_prepared_p2p(plan), TryP2pError::Stale));
    r->state.lock()->p2p_revision = UINT64_MAX - 1;
    auto last = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9001));
    unwrap_ok(r->try_queue_prepared_p2p(last));
    EXPECT_EQ(r->state.lock()->p2p_revision, UINT64_MAX);
    EXPECT_FALSE(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9002).is_ok());
    // Legacy mutation can continue but never wraps/re-enables prepared authority.
    (void)r->open_p2p_stream_to_hostname("LOCAL", 90, 91);
    EXPECT_EQ(r->state.lock()->p2p_revision, UINT64_MAX);
}

TEST(PreparedP2pLifecycle, RelayRoleRefusesBeforeCoreWait) {
    auto r = Router::make(RouterConfig::relay());
    auto held = r->state.lock();
    auto result = r->prepare_p2p_stream_open(P2pTarget::Hostname("X"), 90, 91, 0);
    ASSERT_FALSE(result.is_ok());
    EXPECT_TRUE(result.error().is(TelemetryError::Kind::PermissionDenied));
}

TEST(PreparedP2pLifecycle, RefreshSynDataCapacityIsAtomicAndFrozen) {
    Pair pair;
    const auto& r = pair.a;
    auto open = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("B"), 90, 91, 9000));
    const auto id = unwrap_ok(r->try_queue_prepared_p2p(open)).stream_id;
    // No worker has run SYN yet: production session genuinely has peer_id0.
    r->clear_tx_queue();
    auto plan = unwrap(r->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("twoframe")), 9001));
    EXPECT_EQ(plan.count, 2u);
    const auto frozen = bytes(plan);
    for (const auto& frame : frozen) EXPECT_EQ(unwrap(wire_format::unpack_packet(frame)).timestamp(), 9001u);
    size_t budget = 0;
    std::optional<BoundedDeque<TxQueued>> queue;
    {
        auto st = r->state.lock();
        budget = st->memory.max_queue_budget;
        queue.emplace(std::exchange(st->transmit_queue,
                                    BoundedDeque<TxQueued>::make(4096, rust_size::TX_QUEUED, 1.0)));
    }
    auto before = snapshot(*r);
    EXPECT_TRUE(is_err(r->try_queue_prepared_p2p(plan), TryP2pError::Capacity));
    EXPECT_EQ(snapshot(*r), before);
    EXPECT_EQ(bytes(plan), frozen);
    {
        auto st = r->state.lock();
        st->transmit_queue = std::move(*queue);
        st->memory.max_queue_budget =
            st->shared_queue_bytes_used() + std::accumulate(plan.costs.begin(), plan.costs.end(), size_t{0}) - 1;
    }
    before = snapshot(*r);
    EXPECT_TRUE(is_err(r->try_queue_prepared_p2p(plan), TryP2pError::Capacity));
    EXPECT_EQ(snapshot(*r), before);
    EXPECT_EQ(bytes(plan), frozen);
    r->state.lock()->memory.max_queue_budget = budget;
    auto result = unwrap_ok(r->try_queue_prepared_p2p(plan));
    EXPECT_EQ(result.frames_queued, 2);
    EXPECT_EQ(result.sequence, 1u);
    EXPECT_EQ(r->state.lock()->local_services->p2p_stream_sessions.at(id).next_sequence, 2u);
}

TEST(PreparedP2pLifecycle, ActualPackedTwoRouterAndLegacyRaces) {
    Pair pair;
    auto events = std::make_shared<Shared<std::vector<std::pair<P2pStreamEventKind, std::vector<uint8_t>>>>>();
    unwrap(pair.b->bind_p2p_stream_port(90, [events](P2pStreamEvent event) -> Result<void> {
        std::lock_guard<std::mutex> lk(events->mu);
        events->value.emplace_back(event.kind, std::vector<uint8_t>(event.payload.begin(), event.payload.end()));
        return Ok();
    }));
    auto any = [&](auto pred) {
        auto values = events->clone();
        return std::any_of(values.begin(), values.end(), pred);
    };
    auto open = unwrap(pair.a->prepare_p2p_stream_open(P2pTarget::Hostname("B"), 90, 91, 9000));
    const auto id = unwrap_ok(pair.a->try_queue_prepared_p2p(open)).stream_id;
    EXPECT_TRUE(events->clone().empty());
    pair.pump();
    EXPECT_TRUE(any([](const auto& e) { return e.first == P2pStreamEventKind::Accepted; }));
    auto stale = unwrap(pair.a->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("stale")), 9001));
    unwrap(pair.a->send_p2p_stream(id, b("legacy")));
    EXPECT_TRUE(is_err(pair.a->try_queue_prepared_p2p(stale), TryP2pError::Stale));
    pair.pump();
    auto data = unwrap(pair.a->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("prepared")), 9002));
    EXPECT_EQ(unwrap_ok(pair.a->try_queue_prepared_p2p(data)).frames_queued, 1);
    pair.pump();
    EXPECT_TRUE(any([](const auto& e) { return e.second == v("legacy"); }));
    EXPECT_TRUE(any([](const auto& e) { return e.second == v("prepared"); }));
    EXPECT_FALSE(any([](const auto& e) { return e.second == v("stale"); }));
    auto stale2 = unwrap(pair.a->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("closed")), 9003));
    unwrap(pair.a->reset_p2p_stream(id));
    EXPECT_TRUE(is_err(pair.a->try_queue_prepared_p2p(stale2), TryP2pError::Stale));
    pair.pump();
    EXPECT_TRUE(any([](const auto& e) { return e.first == P2pStreamEventKind::Reset; }));
}

TEST(PreparedP2pLifecycle, GuardedBudgetMatchesExistingCompleteAccounting) {
    auto inside = flag();
    auto router = local(inside);
    for (int pass = 0; pass < 2; ++pass) {
        {
            auto state = router->state.lock();
            const size_t expected = state->shared_queue_bytes_used();
            auto schema = config::try_prepared_schema_guard();
            ASSERT_TRUE(schema.has_value());
            EXPECT_EQ(state->prepared_shared_queue_bytes_used(*schema), expected);
        }
        if (pass == 1) break;
        auto plan = unwrap(router->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9000));
        unwrap_ok(router->try_queue_prepared_p2p(plan));
    }
}

TEST(PreparedP2pLifecycle, SchemaChangeIsStaleWithoutProtocolEffect) {
    auto inside = flag();
    auto router = local(inside);
    auto plan = unwrap(router->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9000));
    const auto before = snapshot(*router);
    const auto policy = plan.meta.e2e_encryption;
    unwrap(config::set_data_type_e2e_encryption_policy(DataType::P2P_MESSAGE, E2eEncryptionPolicy::PreferOn));
    auto result = router->try_queue_prepared_p2p(plan);
    unwrap(config::set_data_type_e2e_encryption_policy(DataType::P2P_MESSAGE, policy));
    EXPECT_TRUE(is_err(result, TryP2pError::Stale));
    EXPECT_EQ(snapshot(*router), before);
}

TEST(PreparedP2pLifecycle, ConcurrentPreparationsHaveOneAtomicWinner) {
    auto inside = flag();
    auto router = local(inside);
    auto open = unwrap(router->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9000));
    const auto id = unwrap_ok(router->try_queue_prepared_p2p(open)).stream_id;
    unwrap(router->process_all_queues());
    auto first = unwrap(router->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("one")), 9001));
    auto second = unwrap(router->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("two")), 9001));
    const auto before = snapshot(*router);
    std::barrier barrier(2);
    std::optional<Expected<P2pAdmission, TryP2pError>> a;
    std::optional<Expected<P2pAdmission, TryP2pError>> b2;
    std::thread ta([&] {
        barrier.arrive_and_wait();
        a.emplace(router->try_queue_prepared_p2p(first));
    });
    std::thread tb([&] {
        barrier.arrive_and_wait();
        b2.emplace(router->try_queue_prepared_p2p(second));
    });
    ta.join();
    tb.join();
    EXPECT_EQ(size_t(a->is_ok()) + size_t(b2->is_ok()), 1u);
    auto busy_or_stale = [](const Expected<P2pAdmission, TryP2pError>& r) {
        return r.is_ok() || r.error() == TryP2pError::Busy || r.error() == TryP2pError::Stale;
    };
    EXPECT_TRUE(busy_or_stale(*a));
    EXPECT_TRUE(busy_or_stale(*b2));
    const auto after = snapshot(*router);
    EXPECT_EQ(std::get<0>(after), std::get<0>(before) + 1);
    EXPECT_EQ(std::get<4>(after), std::get<4>(before) + 1);
    EXPECT_EQ(router->state.lock()->local_services->p2p_stream_sessions.at(id).next_sequence, 2u);
}

TEST(PreparedP2pLifecycle, ActualIncomingHandshakeRejectsOldPairThenFreshSendWorks) {
    Pair pair;
    auto open = unwrap(pair.a->prepare_p2p_stream_open(P2pTarget::Hostname("B"), 90, 91, 9000));
    const auto id = unwrap_ok(pair.a->try_queue_prepared_p2p(open)).stream_id;
    auto old = unwrap(pair.a->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("old-pair")), 9001));
    EXPECT_EQ(old.count, 2u);
    const auto frozen = bytes(old);
    pair.pump();
    const auto before = snapshot(*pair.a);
    EXPECT_TRUE(is_err(pair.a->try_queue_prepared_p2p(old), TryP2pError::Stale));
    EXPECT_EQ(snapshot(*pair.a), before);
    EXPECT_EQ(bytes(old), frozen);
    auto fresh = unwrap(pair.a->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("fresh")), 9001));
    EXPECT_EQ(fresh.count, 1u);
    EXPECT_TRUE(pair.a->try_queue_prepared_p2p(fresh).is_ok());
    pair.pump();
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
