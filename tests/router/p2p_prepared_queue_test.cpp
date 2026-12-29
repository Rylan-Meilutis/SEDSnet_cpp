// Port of upstream src/router/prepared_queue/tests.rs: caller-owned queued
// Packet preparation with atomic pending-type admission.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <vector>

#include "packet_store.hpp"
#include "router.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using std::chrono::milliseconds;

struct Schema {
    DataEndpoint ep;
    DataType signal;
    DataType candidate;
};

Schema schema() {
    const DataEndpoint ep = config::register_endpoint("ATOMIC_FENCE_EP", false).value();
    const DataEndpoint eps[] = {ep};
    const DataType signal =
        config::register_data_type("ATOMIC_FENCE_SIGNAL",
                                   MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
                                   ReliableMode::Unordered, 240)
            .value();
    const DataType candidate =
        config::register_data_type("ATOMIC_FENCE_CANDIDATE",
                                   MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
                                   ReliableMode::Ordered, 23)
            .value();
    return Schema{ep, signal, candidate};
}

sedsnet::SharedSlice<uint8_t> bytes_of(std::vector<uint8_t> v) { return sedsnet::SharedSlice<uint8_t>::from_vector(std::move(v)); }

Packet packet(DataType ty, DataEndpoint ep) {
    const DataEndpoint eps[] = {ep};
    return Packet::new_with_nonce(ty, eps, "ATOMIC_SOURCE", 9001, 57, bytes_of({1, 2, 3})).value();
}

std::unique_ptr<Clock> fixed_clock() {
    return make_fn_clock([]() -> uint64_t { return 10000; });
}

std::shared_ptr<Router> node() {
    config::RuntimeMemoryConfig memory = config::RuntimeMemoryConfig::default_const();
    memory.starting_queue_size = 16384;
    memory.max_queue_budget = std::max<size_t>(memory.max_queue_budget, 2 * 1024 * 1024);
    auto r = Router::new_with_clock(
        RouterConfig::make({}).with_sender("ATOMIC_SOURCE").with_memory_config(memory).value(), fixed_clock());
    r->clear_queues();
    return r;
}

using Counts = std::tuple<size_t, size_t, size_t, size_t>;

Counts counts(const Router& r) {
    auto st = r.state.lock();
    return Counts{st->transmit_queue.len(), st->transmit_queue.bytes_used(), st->end_to_end_reliable_tx.size(),
                  st->reliable_tx.size()};
}

PreparedQueuedPacket plan(const Router& r, Packet p) {
    auto out = r.prepare_tx_queue(std::move(p));
    if (out.is_err()) {
        ADD_FAILURE() << "prepare " << out.error().error.to_string();
        std::abort();
    }
    return std::move(out).value();
}

bool same_packet(const std::optional<Packet>& got, const Packet& expected) {
    return got.has_value() && *got == expected;
}

template <class E>
bool is_err(const Expected<void, E>& r, E e) {
    return r.is_err() && r.error() == e;
}

void assert_pending(const Router& r, DataType ty, bool expected) {
    EXPECT_EQ(r.has_pending_reliable_tx_type(ty), expected);
    auto t = r.try_has_pending_reliable_tx_type(ty);
    ASSERT_TRUE(t.is_ok());
    EXPECT_EQ(t.value(), expected);
}

TxQueued queued_item(RouterTxItem item, uint32_t accepted_type) {
    TxQueued q;
    q.disposable = 0;
    q.item = std::move(item);
    q.ignore_local = false;
    q.priority = 0;
    q.delivery_state = QueuedDelivery::Untracked;
    q.accepted_type = accepted_type;
    q.deferred_since_ms = 0;
    q.retry_after_ms = 0;
    return q;
}

router::SharedBytes router_bytes(std::string_view text) {
    return shared_bytes::convert<router::SharedBytes>(
        sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(text.begin(), text.end())));
}

TEST(PreparedQueue, AtomicQueueOldSeparateQueryCausalRetainsBothAfterInterleaving) {
    const auto s = schema();
    auto r = node();
    EXPECT_FALSE(r->has_pending_reliable_tx_type(s.signal));
    ASSERT_TRUE(r->tx_queue(packet(s.signal, s.ep)).is_ok());  // another producer wins after query
    ASSERT_TRUE(r->try_tx_queue(packet(s.candidate, s.ep)).is_ok());
    auto st = r->state.lock();
    bool has_signal = false;
    bool has_candidate = false;
    for (const TxQueued& q : st->transmit_queue.iter()) {
        has_signal |= q.accepted_type == s.signal.as_u32();
        has_candidate |= q.accepted_type == s.candidate.as_u32();
    }
    EXPECT_TRUE(has_signal);
    EXPECT_TRUE(has_candidate) << "published separate query fails to fence retention";
}

TEST(PreparedQueue, AtomicQueueSameInterleavingBlocksAndPreservesOriginal) {
    const auto s = schema();
    auto r = node();
    const Packet p = packet(s.candidate, s.ep);
    auto prep = plan(*r, p);
    auto pending = r->try_has_pending_reliable_tx_type(s.signal);
    ASSERT_TRUE(pending.is_ok());
    EXPECT_FALSE(pending.value());
    ASSERT_TRUE(r->tx_queue(packet(s.signal, s.ep)).is_ok());
    const Counts before = counts(*r);
    EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal),
                       TryQueuedPacketError::BlockedPendingReliableType));
    EXPECT_EQ(counts(*r), before);
    EXPECT_TRUE(same_packet(std::move(prep).into_packet(), p));
}

TEST(PreparedQueue, AtomicQueueCoreAndSchemaBusyPreservePacketWithoutWaiting) {
    const auto s = schema();
    auto r = node();
    const Packet p = packet(s.candidate, s.ep);
    auto prep = plan(*r, p);
    const Counts before = counts(*r);
    {
        std::optional<lock::RouterMutex<RouterInner>::Guard> held(r->state.lock());
        using Out = std::tuple<Expected<void, TryQueuedPacketError>, Expected<bool, TryPendingTypeError>,
                               std::chrono::steady_clock::duration>;
        std::promise<Out> promise;
        auto future = promise.get_future();
        std::thread worker([&] {
            const auto start = std::chrono::steady_clock::now();
            auto a = r->try_tx_queue_unless_pending_reliable_type(prep, s.signal);
            auto b = r->try_has_pending_reliable_tx_type(s.signal);
            promise.set_value(Out{std::move(a), std::move(b), std::chrono::steady_clock::now() - start});
        });
        const bool ready = future.wait_for(milliseconds(500)) == std::future_status::ready;
        held.reset();
        worker.join();
        ASSERT_TRUE(ready) << "core try API waited";
        auto [a, b, elapsed] = future.get();
        EXPECT_TRUE(is_err(a, TryQueuedPacketError::CoreBusy));
        ASSERT_TRUE(b.is_err());
        EXPECT_EQ(b.error(), TryPendingTypeError::CoreBusy);
        EXPECT_LT(elapsed, milliseconds(250));
    }
    {
        auto held = config::try_prepared_schema_guard();
        ASSERT_TRUE(held.has_value());
        EXPECT_TRUE(
            is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal), TryQueuedPacketError::SchemaBusy));
    }
    EXPECT_EQ(counts(*r), before);
    EXPECT_TRUE(same_packet(prep.packet, p));
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal).is_ok());
    EXPECT_TRUE(
        is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal), TryQueuedPacketError::AlreadyAdmitted));
    EXPECT_EQ(std::get<0>(counts(*r)), std::get<0>(before) + 1);
    EXPECT_FALSE(std::move(prep).into_packet().has_value());
}

TEST(PreparedQueue, AtomicQueueCapacityOverflowAndStalePreserveExistingOwners) {
    const auto s = schema();
    auto r = node();
    const Packet p = packet(s.candidate, s.ep);
    auto prep = plan(*r, p);
    const Counts before = counts(*r);
    const size_t budget = r->state.lock()->memory.max_queue_budget;
    r->state.lock()->memory.max_queue_budget = 0;
    EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal), TryQueuedPacketError::Capacity));
    r->state.lock()->memory.max_queue_budget = budget;
    const size_t cost = prep.cost;
    prep.cost = SIZE_MAX;
    EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal), TryQueuedPacketError::Capacity));
    prep.cost = cost;
    prep.meta.priority ^= 1;
    EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal),
                       TryQueuedPacketError::StalePreparation));
    EXPECT_EQ(counts(*r), before);
    EXPECT_TRUE(same_packet(std::move(prep).into_packet(), p));
}

TEST(PreparedQueue, AtomicQueueSaturatedNestedBudgetMatchesOrdinaryThenRefusesOverflow) {
    const auto s = schema();
    auto r = node();
    auto prep = plan(*r, packet(s.candidate, s.ep));
    {
        auto st = r->state.lock();
        const size_t old = st->shared_queue_bytes_used();
        auto guard = config::try_prepared_schema_guard();
        ASSERT_TRUE(guard.has_value());
        EXPECT_EQ(st->queued_packet_budget_used(*guard), old);
    }
    // Exercise an actual nested component (not merely candidate+used overflow).
    const RouterSideId side =
        r->add_side_packed("budget-side", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    r->state.lock()->side_transport.at(side)->rx_chunk_bytes = SIZE_MAX;
    const Counts before = counts(*r);
    EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal), TryQueuedPacketError::Capacity));
    EXPECT_EQ(counts(*r), before);
    r->state.lock()->side_transport.at(side)->rx_chunk_bytes = 0;
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal).is_ok());
    {
        auto st = r->state.lock();
        const size_t old = st->shared_queue_bytes_used();
        auto guard = config::try_prepared_schema_guard();
        ASSERT_TRUE(guard.has_value());
        EXPECT_EQ(st->queued_packet_budget_used(*guard), old);
    }
}

TEST(PreparedQueue, AtomicQueuePendingActiveUnknownPackedReplayAndOwnerMatrix) {
    const auto s = schema();
    auto r = node();
    struct Case {
        size_t total;
        std::vector<std::pair<uint32_t, uint32_t>> slots;
        bool expected;
    };
    const std::vector<Case> cases = {
        {1, {{s.signal.as_u32(), 1}}, true},  {1, {{s.candidate.as_u32(), 1}}, false},
        {1, {{0, 1}}, true},                  {2, {{s.candidate.as_u32(), 1}}, true},
        {0, {{s.candidate.as_u32(), 1}}, true},
    };
    for (const auto& c : cases) {
        {
            auto st = r->state.lock();
            st->active_queued_types.fill({0, 0});
            for (size_t i = 0; i < c.slots.size(); ++i) st->active_queued_types[i] = c.slots[i];
            r->active_queued_tx.store(c.total, std::memory_order_release);
        }
        assert_pending(*r, s.signal, c.expected);
        auto prep = plan(*r, packet(s.candidate, s.ep));
        const Counts before = counts(*r);
        if (c.expected) {
            EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal),
                               TryQueuedPacketError::BlockedPendingReliableType));
            EXPECT_EQ(counts(*r), before);
        }
    }
    {
        auto st = r->state.lock();
        st->active_queued_types.fill({0, 0});
        r->active_queued_tx.store(0, std::memory_order_release);
    }
    std::vector<TxQueued> variants;
    variants.push_back(
        queued_item(RouterTxItem(RouterTxItem::Broadcast{RouterItem::from_packed(router_bytes("unknown"))}), 0));
    variants.push_back(
        queued_item(RouterTxItem(RouterTxItem::ReliableReplay{0, s.signal, 1, router_bytes("retry")}), 0));
    for (auto& item : variants) {
        ASSERT_TRUE(r->state.lock()->transmit_queue.push_back(std::move(item)).is_ok());
        assert_pending(*r, s.signal, true);
        r->clear_queues();
    }
    for (uint32_t pending_type : {0u, s.signal.as_u32(), s.candidate.as_u32()}) {
        EndToEndReliableSent owner;
        owner.completion_epoch = 0;
        owner.pending_type = pending_type;
        owner.ordered_type = std::nullopt;
        owner.waiting_for_predecessor = false;
        owner.data = RouterItem::from_packet(packet(s.candidate, s.ep));
        owner.tracked_destinations = false;
        owner.last_send_ms = 0;
        owner.retries = 0;
        owner.queued = false;
        r->state.lock()->end_to_end_reliable_tx.insert_or_assign(
            123, std::make_unique<EndToEndReliableSent>(std::move(owner)));
        assert_pending(*r, s.signal, pending_type != s.candidate.as_u32());
        r->state.lock()->end_to_end_reliable_tx.clear();
    }
    ReliableSent sent_one;
    sent_one.bytes = router_bytes("retry");
    sent_one.offer_stamp = 0;
    sent_one.first_offer = FirstHopOffer::Complete;
    sent_one.retries = 0;
    sent_one.queued = false;
    sent_one.partial_acked = false;
    ReliableTxState tx;
    tx.next_seq = 2;
    tx.sent_order.push_back(1);
    tx.sent.emplace(1, std::move(sent_one));
    tx.resync = std::nullopt;
    r->state.lock()->reliable_tx.insert_or_assign(std::make_pair(RouterSideId{0}, s.signal.as_u32()), std::move(tx));
    assert_pending(*r, s.signal, true);
}

TEST(PreparedQueue, AtomicQueueSchemaClassificationMatchesLegacyManagedAndOrderedTail) {
    const auto s = schema();
    auto r = node();
    for (const Packet& p : {packet(s.candidate, s.ep), packet(s.signal, s.ep)}) {
        auto prep = plan(*r, p);
        const uint8_t legacy_priority = Router::item_type_priority(RouterItem::from_packet(p)).value().second;
        EXPECT_EQ(prep.priority, legacy_priority);
        const bool old_disposable = RouterInner::classify_transmit_disposable(
            queued_item(RouterTxItem(RouterTxItem::Broadcast{RouterItem::from_packet(p)}), 0));
        EXPECT_EQ(prep.untracked_disposable, old_disposable);
        ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(prep, DataType::RELIABLE_ACK).is_ok());
    }
    r->clear_queues();
    r->state.lock()->local_services->managed_variable_types.insert(s.candidate.as_u32());
    auto first = plan(*r, packet(s.candidate, s.ep));
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(first, s.signal).is_ok());
    {
        auto st = r->state.lock();
        auto moved = st->transmit_queue.remove_pos(0);
        ASSERT_TRUE(moved.has_value());
        EXPECT_EQ(moved->priority, 254);
        moved->priority = 19;
        ASSERT_TRUE(st->transmit_queue.push_back(std::move(*moved)).is_ok());
    }
    auto second = plan(*r, packet(s.candidate, s.ep));
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(second, s.signal).is_ok());
    auto st = r->state.lock();
    const TxQueued* tail = st->transmit_queue.get(1);
    ASSERT_NE(tail, nullptr);
    EXPECT_EQ(tail->priority, 19);
    EXPECT_EQ(tail->delivery_state, QueuedDelivery::OrderedTail);
    EXPECT_EQ(tail->disposable, 0);
    EXPECT_FALSE(tail->ignore_local);
}

TEST(PreparedQueue, AtomicQueueRoleFailureReturnsExactPacketAndWrongRouterIsStale) {
    const auto s = schema();
    const Packet p = packet(s.candidate, s.ep);
    auto relay = Router::make(RouterConfig::relay());
    auto refused = relay->prepare_tx_queue(p);
    ASSERT_TRUE(refused.is_err()) << "relay must refuse";
    EXPECT_TRUE(refused.error().packet == p);
    EXPECT_TRUE(refused.error().error.is(TelemetryError::Kind::PermissionDenied));
    auto r = node();
    auto other = node();
    auto prep = plan(*r, p);
    const Counts before = counts(*other);
    EXPECT_TRUE(is_err(other->try_tx_queue_unless_pending_reliable_type(prep, s.signal),
                       TryQueuedPacketError::StalePreparation));
    EXPECT_EQ(counts(*other), before);
    EXPECT_TRUE(same_packet(std::move(prep).into_packet(), p));
}

TEST(PreparedQueue, AtomicQueueActualWorkerPreservesPacketAndNeverRunsCallbackOrClockInCommit) {
    const auto s = schema();
    auto inside = std::make_shared<std::atomic<bool>>(false);
    auto seen = std::make_shared<std::pair<std::mutex, std::vector<Packet>>>();
    auto handler = EndpointHandler::new_packet_handler(s.ep, [inside, seen](const Packet& p) -> Result<void> {
        EXPECT_FALSE(inside->load(std::memory_order_seq_cst));
        std::lock_guard<std::mutex> lk(seen->first);
        seen->second.push_back(p);
        return Ok();
    });
    auto r = Router::new_with_clock(RouterConfig::make({handler}).with_sender("ATOMIC_SOURCE"),
                                    make_fn_clock([inside]() -> uint64_t {
                                        EXPECT_FALSE(inside->load(std::memory_order_seq_cst));
                                        return 10000;
                                    }));
    r->clear_queues();
    const Packet p = packet(s.candidate, s.ep);
    auto prep = plan(*r, p);
    inside->store(true, std::memory_order_seq_cst);
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(prep, s.signal).is_ok());
    inside->store(false, std::memory_order_seq_cst);
    {
        std::lock_guard<std::mutex> lk(seen->first);
        EXPECT_TRUE(seen->second.empty());
    }
    ASSERT_TRUE(r->process_all_queues().is_ok());
    std::lock_guard<std::mutex> lk(seen->first);
    ASSERT_EQ(seen->second.size(), 1u);
    EXPECT_TRUE(seen->second[0] == p);
}

TEST(PreparedQueue, AtomicQueueSmallFrozenAndTargetedUntrackedMatchLegacy) {
    const auto s = schema();
    auto r = node();
    const DataEndpoint eps[] = {s.ep};
    const DataType ty =
        config::register_data_type("ATOMIC_FROZEN_CONTROL",
                                   MessageElement::Static(3, MessageDataType::UInt8, MessageClass::Data), eps,
                                   ReliableMode::None, 7)
            .value();
    for (const auto& targets :
         {std::optional<SharedSlice<uint64_t>>{}, std::optional<SharedSlice<uint64_t>>(SharedSlice<uint64_t>::copy_from({123}))}) {
        const Packet p =
            Packet::new_with_owned_wire_contract(ty, SharedSlice<DataEndpoint>::copy_from({s.ep}), SharedStr("ATOMIC_SOURCE"),
                                                 9001, 57, config::StandardSmallPayload::from_arc(bytes_of({1, 2, 3})),
                                                 std::nullopt, targets)
                .value();
        const uint8_t expected_priority = Router::item_type_priority(RouterItem::from_packet(p)).value().second;
        const bool targeted = !p.wire_target_senders().empty();
        auto prepared = plan(*r, p);
        EXPECT_EQ(prepared.priority, expected_priority);
        EXPECT_EQ(prepared.priority, targeted ? 254 : 7);
        EXPECT_EQ(prepared.untracked_disposable, !targeted);
        ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(prepared, s.signal).is_ok());
        {
            auto st = r->state.lock();
            const TxQueued* q = st->transmit_queue.iter().back();
            ASSERT_NE(q, nullptr);
            EXPECT_EQ(q->disposable, targeted ? 0 : TX_DISPOSABLE);
            EXPECT_EQ(q->delivery_state, QueuedDelivery::Untracked);
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
            EXPECT_FALSE(st->canonical_catalog_owner(*q));
            EXPECT_FALSE(st->latest_entry_eligible(*q));
#endif
        }
        r->clear_queues();
    }
}

TEST(PreparedQueue, AtomicQueuePhysicalSlotRefusalDoesNotEvictPriorOwner) {
    const auto s = schema();
    auto r = node();
    r->state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(4096, 1, 1.0);
    auto first = plan(*r, packet(s.candidate, s.ep));
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(first, s.signal).is_ok());
    const Counts before = counts(*r);
    const Packet p = packet(s.candidate, s.ep);
    auto next = plan(*r, p);
    EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(next, s.signal), TryQueuedPacketError::Capacity));
    EXPECT_EQ(counts(*r), before);
    EXPECT_TRUE(same_packet(std::move(next).into_packet(), p));
}

TEST(PreparedQueue, AtomicQueueActualTwoRouterPackedDeliveryPreservesNonceAndOriginalUtc) {
    const auto s = schema();
    using Seen = std::tuple<uint64_t, uint16_t, uint64_t, std::vector<uint8_t>>;
    auto seen = std::make_shared<std::pair<std::mutex, std::vector<Seen>>>();
    auto a = node();
    const DataType candidate = s.candidate;
    auto handler = EndpointHandler::new_packet_handler(s.ep, [seen, candidate](const Packet& p) -> Result<void> {
        if (p.data_type() == candidate) {
            std::lock_guard<std::mutex> lk(seen->first);
            seen->second.emplace_back(p.packet_id(), p.nonce(), p.timestamp(),
                                      std::vector<uint8_t>(p.payload().begin(), p.payload().end()));
        }
        return Ok();
    });
    auto b = Router::new_with_clock(RouterConfig::make({handler}).with_sender("ATOMIC_SINK"), fixed_clock());
    using Wire = std::pair<std::mutex, std::vector<std::vector<uint8_t>>>;
    auto ab = std::make_shared<Wire>();
    auto ba = std::make_shared<Wire>();
    const RouterSideId aside = a->add_side_packed("ab", [ab](std::span<const uint8_t> wire) -> Result<void> {
        std::lock_guard<std::mutex> lk(ab->first);
        ab->second.emplace_back(wire.begin(), wire.end());
        return Ok();
    });
    const RouterSideId bside = b->add_side_packed("ba", [ba](std::span<const uint8_t> wire) -> Result<void> {
        std::lock_guard<std::mutex> lk(ba->first);
        ba->second.emplace_back(wire.begin(), wire.end());
        return Ok();
    });
    a->clear_queues();
    b->clear_queues();
    const Packet p = packet(s.candidate, s.ep);
    auto prepared = plan(*a, p);
    {
        auto held = a->state.lock();
        EXPECT_TRUE(is_err(a->try_tx_queue_unless_pending_reliable_type(prepared, s.signal),
                           TryQueuedPacketError::CoreBusy));
    }
    ASSERT_TRUE(a->try_tx_queue_unless_pending_reliable_type(prepared, s.signal).is_ok());
    auto take = [](Wire& w) {
        std::lock_guard<std::mutex> lk(w.first);
        return std::exchange(w.second, {});
    };
    for (int i = 0; i < 20; ++i) {
        ASSERT_TRUE(a->process_all_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(b->process_all_queues_with_timeout(0).is_ok());
        for (const auto& wire : take(*ab)) ASSERT_TRUE(b->rx_packed_from_side(wire, bside).is_ok());
        for (const auto& wire : take(*ba)) ASSERT_TRUE(a->rx_packed_from_side(wire, aside).is_ok());
    }
    std::lock_guard<std::mutex> lk(seen->first);
    const std::vector<Seen> expected = {Seen{p.packet_id(), 57, 9001, {1, 2, 3}}};
    EXPECT_EQ(seen->second, expected);
}

TEST(PreparedQueue, AtomicQueueActualSchemaMutationRefusesWithoutRebuildingOriginal) {
    const auto s = schema();
    auto r = node();
    const Packet p = packet(s.candidate, s.ep);
    auto prepared = plan(*r, p);
    const Counts before = counts(*r);
    const E2eEncryptionPolicy policy = prepared.meta.e2e_encryption;
    ASSERT_TRUE(config::set_data_type_e2e_encryption_policy(s.candidate, E2eEncryptionPolicy::PreferOn).is_ok());
    auto result = r->try_tx_queue_unless_pending_reliable_type(prepared, s.signal);
    ASSERT_TRUE(config::set_data_type_e2e_encryption_policy(s.candidate, policy).is_ok());
    EXPECT_TRUE(is_err(result, TryQueuedPacketError::StalePreparation));
    EXPECT_EQ(counts(*r), before);
    EXPECT_TRUE(same_packet(std::move(prepared).into_packet(), p));
}

TEST(PreparedQueue, AtomicQueueMixedPriorityQueueBytesRefuseWithoutEvictingOriginal) {
    const auto s = schema();
    auto r = node();
    auto large = [&](DataType ty) {
        const DataEndpoint eps[] = {s.ep};
        return Packet::new_with_nonce(ty, eps, "ATOMIC_SOURCE", 9001, 57, bytes_of(std::vector<uint8_t>(1024, 42)))
            .value();
    };
    auto first = plan(*r, large(s.candidate));
    const size_t limit = first.cost * 2 - 1;
    r->state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(limit, limit, 1.0);
    EXPECT_GE(r->state.lock()->transmit_queue.capacity(), 2u);
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(first, DataType::RELIABLE_ACK).is_ok());
    const Counts before = counts(*r);
    const Packet p = large(s.signal);
    auto higher = plan(*r, p);
    EXPECT_GT(higher.priority, 23);
    EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(higher, DataType::RELIABLE_ACK),
                       TryQueuedPacketError::Capacity));
    EXPECT_EQ(counts(*r), before);
    {
        auto st = r->state.lock();
        ASSERT_NE(st->transmit_queue.iter().front(), nullptr);
        EXPECT_EQ(st->transmit_queue.iter().front()->accepted_type, s.candidate.as_u32());
    }
    EXPECT_TRUE(same_packet(std::move(higher).into_packet(), p));
}

TEST(PreparedQueue, AtomicQueueMissingSchemaPrepareErrorReturnsOriginalPacket) {
    const auto s = schema();
    auto r = node();
    const Packet p = Packet::new_with_owned_wire_contract(
                         DataType(UINT32_MAX - 1), SharedSlice<DataEndpoint>::copy_from({s.ep}),
                         SharedStr("ATOMIC_SOURCE"), 9001, 57,
                         config::StandardSmallPayload::from_arc(bytes_of({1, 2, 3})),
                         MessageElement::Static(3, MessageDataType::UInt8, MessageClass::Data), std::nullopt)
                         .value();
    const Counts before = counts(*r);
    auto failure = r->prepare_tx_queue(p);
    ASSERT_TRUE(failure.is_err()) << "unknown schema must refuse";
    EXPECT_TRUE(failure.error().error.is(TelemetryError::Kind::BadArg));
    EXPECT_TRUE(failure.error().packet == p);
    EXPECT_EQ(counts(*r), before);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(PreparedQueue, AtomicQueueCompactActualParkingAndPressureFallbackRetainIdentity) {
    const auto s = schema();
    auto r = node();
    const DataEndpoint eps[] = {s.ep};
    const Packet p =
        Packet::new_with_nonce(s.candidate, eps, "ATOMIC_SOURCE", 9001, 57, bytes_of(std::vector<uint8_t>(256, 42)))
            .value();
    auto original_store = packet_store::default_store();
    auto tiny = packet_store::PacketStore::make(1, 1, SIZE_MAX).value();
    packet_store::set_default_store(tiny);
    // Actual compact queue parking intentionally treats arena pressure as a
    // successful existing-Arc fallback, not an externally observable Err.
    {
        auto prepared = plan(*r, p);
        EXPECT_GT(tiny->stats().rejected, 0u);
        EXPECT_TRUE(same_packet(std::move(prepared).into_packet(), p));
    }
    auto store = packet_store::PacketStore::make(4096, 4, SIZE_MAX).value();
    packet_store::set_default_store(store);
    auto prepared = plan(*r, p);
    EXPECT_EQ(store->stats().live_bytes, 256u);
    {
        auto held = r->state.lock();
        EXPECT_TRUE(is_err(r->try_tx_queue_unless_pending_reliable_type(prepared, s.signal),
                           TryQueuedPacketError::CoreBusy));
    }
    ASSERT_TRUE(prepared.packet.has_value());
    EXPECT_EQ(prepared.packet->packet_id(), p.packet_id());
    ASSERT_TRUE(r->try_tx_queue_unless_pending_reliable_type(prepared, s.signal).is_ok());
    EXPECT_FALSE(std::move(prepared).into_packet().has_value());
    r->clear_queues();
    packet_store::set_default_store(original_store);
}
#endif

TEST(PreparedQueue, AtomicQueueNestedSideSumOverflowIsConservativeCapacity) {
    const auto s = schema();
    auto r = node();
    auto prepared = plan(*r, packet(s.candidate, s.ep));
    auto ok = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    const RouterSideId a = r->add_side_packed("overflow-a", ok);
    const RouterSideId b = r->add_side_packed("overflow-b", ok);
    {
        auto st = r->state.lock();
        for (RouterSideId side : {a, b}) st->side_transport.at(side)->rx_chunk_bytes = SIZE_MAX / 2 + 1;
    }
    const Counts before = counts(*r);
    EXPECT_TRUE(
        is_err(r->try_tx_queue_unless_pending_reliable_type(prepared, s.signal), TryQueuedPacketError::Capacity));
    EXPECT_EQ(counts(*r), before);
    {
        auto st = r->state.lock();
        for (RouterSideId side : {a, b}) st->side_transport.at(side)->rx_chunk_bytes = 0;
    }
}

TEST(PreparedQueue, AtomicQueueConcurrentSameTypeInspectionAndRetentionHaveOneWinner) {
    const auto s = schema();
    auto r = node();
    auto a = plan(*r, packet(s.candidate, s.ep));
    auto b = plan(*r, packet(s.candidate, s.ep));
    std::barrier sync(3);
    std::optional<Expected<void, TryQueuedPacketError>> ra;
    std::optional<Expected<void, TryQueuedPacketError>> rb;
    std::thread first([&] {
        sync.arrive_and_wait();
        ra.emplace(r->try_tx_queue_unless_pending_reliable_type(a, s.candidate));
    });
    std::thread second([&] {
        sync.arrive_and_wait();
        rb.emplace(r->try_tx_queue_unless_pending_reliable_type(b, s.candidate));
    });
    sync.arrive_and_wait();
    first.join();
    second.join();
    const std::array<const Expected<void, TryQueuedPacketError>*, 2> results = {&*ra, &*rb};
    size_t oks = 0;
    bool refused = false;
    for (const auto* v : results) {
        if (v->is_ok()) {
            ++oks;
        } else if (v->error() == TryQueuedPacketError::CoreBusy ||
                   v->error() == TryQueuedPacketError::BlockedPendingReliableType) {
            refused = true;
        }
    }
    EXPECT_EQ(oks, 1u);
    EXPECT_TRUE(refused);
    EXPECT_EQ(std::get<0>(counts(*r)), 1u);
    EXPECT_EQ(static_cast<size_t>(a.packet.has_value()) + static_cast<size_t>(b.packet.has_value()), 1u);
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
