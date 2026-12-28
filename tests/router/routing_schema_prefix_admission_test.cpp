// Port of upstream src/tests/schema_prefix_admission.rs: full schema intent
// must outlive descriptor pressure behind its route prefix.
#include <barrier>
#include <thread>

#include "memory_admission.hpp"
#include "routing_schema_support.hpp"

// `#[cfg(all(test, feature = "std"))]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::routing_test {
namespace {

using std::memory_order_relaxed;

std::pair<RouterPtr, std::shared_ptr<std::atomic<uint64_t>>> make_router(size_t slots) {
    ensure_common_test_schema();
    auto clock = shared_time(0);
    auto memory = config::RuntimeMemoryConfig::make(1024 * 1024, 16, slots * router::rust_size::TX_QUEUED, 1.0);
    if (memory.is_err()) std::abort();
    auto cfg = RouterConfig{}.with_sender("PB").with_memory_config(memory.value());
    if (cfg.is_err()) std::abort();
    return {Router::new_with_clock(cfg.value(), atomic_clock(clock)), clock};
}

ArcFn<Result<void>(const Packet&)> ok_packet_side() {
    return [](const Packet&) -> Result<void> { return Ok(); };
}

bool any_owner(const RouterInner& st, std::optional<std::pair<RouterSideId, uint64_t>> wanted) {
    for (const TxQueued& q : st.transmit_queue.iter()) {
        auto owner = RouterInner::schema_response_owner(q.item);
        if (wanted ? owner == wanted : owner.has_value()) return true;
    }
    return false;
}

TEST(RoutingSchemaPrefixAdmission, TwoSlotFullAnnounceAndSchemaRequestRecoverWithoutRepeatingPrefix) {
    for (bool request : {false, true}) {
        auto [router, clock] = make_router(2);
        TypeLog sent;
        const RouterSideId side = router->add_side_packet("CAN", sent.handler());
        EXPECT_EQ(router->state.lock()->transmit_queue.capacity(), 2u);
        if (request) {
            auto p = discovery::build_discovery_schema_request("FC", 0);
            ASSERT_TRUE(p.is_ok());
            ASSERT_TRUE(router->learn_discovery_packet(p.value(), side, true).is_ok());
        } else {
            ASSERT_TRUE(router->announce_discovery().is_ok());
        }
        {
            auto st = router->state.lock();
            EXPECT_EQ(st->transmit_queue.len(), 2u);
            EXPECT_EQ(st->discovery_side_throttle.at(side).schema_response_phase, SchemaResponsePhase::CatalogWaiting);
        }
        for (uint64_t ms = 0; ms <= 1000; ms += 10) {
            clock->store(ms, memory_order_relaxed);
            ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
            ASSERT_TRUE(router->poll_schema_response_on_side(side).is_ok());
        }
        const auto types = sent.snapshot();
        EXPECT_EQ(count_types(types, DataType::DISCOVERY_ADDRESS), 1u);
        EXPECT_EQ(count_types(types, DataType::DISCOVERY_TOPOLOGY), 1u);
        EXPECT_EQ(count_types(types, DataType::DISCOVERY_SCHEMA), 1u);
        EXPECT_FALSE(router->state.lock()->discovery_side_throttle.at(side).schema_response_active());
    }
}

TEST(RoutingSchemaPrefixAdmission, MultipleSidesWithRefusedSchemaKeepIndependentGenerationIntents) {
    auto [router, clock] = make_router(2);
    auto ready = std::make_shared<std::atomic<bool>>(false);
    auto first = std::make_shared<std::atomic<int>>(0);
    const RouterSideId side0 = router->add_side_packet("busy", [ready, first](const Packet& p) -> Result<void> {
        if (p.data_type() == DataType::DISCOVERY_SCHEMA) {
            if (!ready->load(memory_order_relaxed)) return Err(TelemetryError::Io("side tx busy"));
            first->fetch_add(1);
        }
        return Ok();
    });
    auto second = std::make_shared<std::atomic<int>>(0);
    const RouterSideId side1 = router->add_side_packet("healthy", [second](const Packet& p) -> Result<void> {
        if (p.data_type() == DataType::DISCOVERY_SCHEMA) second->fetch_add(1);
        return Ok();
    });
    (void)router->announce_discovery();
    for (uint64_t ms = 0; ms <= 5000; ms += 10) {
        clock->store(ms, memory_order_relaxed);
        for (RouterSideId side : {side0, side1}) (void)router->poll_schema_response_on_side(side);
        (void)router->drain_queues_with_timeout(0);
        if (ms == 1000) ready->store(true, memory_order_relaxed);
        EXPECT_LE(router->state.lock()->transmit_queue.len(), 2u);
    }
    EXPECT_GE(first->load(), 1) << "busy side never recovered";
    EXPECT_GE(second->load(), 1) << "healthy side lost schema intent";
}

TEST(RoutingSchemaPrefixAdmission, ClearAndRestartDuringCatalogBuildRejectsTheStaleGeneration) {
    auto [router, clock] = make_router(2);
    (void)clock;
    const RouterSideId side = router->add_side_packet("CAN", ok_packet_side());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    auto old = discovery::build_discovery_schema("PB", 10);
    ASSERT_TRUE(old.is_ok());
    const uint64_t old_id = old.value().packet_id();
    auto fresh = discovery::build_discovery_schema("PB", 11);
    ASSERT_TRUE(fresh.is_ok());
    const uint64_t fresh_id = fresh.value().packet_id();
    auto admitted = router->admit_schema_response_catalog_with(side, [&]() -> Result<Packet> {
        router->clear_tx_queue();
        EXPECT_TRUE(router->announce_discovery().is_ok());
        EXPECT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        auto inner = router->admit_schema_response_catalog_with(side, [&]() -> Result<Packet> { return fresh.value(); });
        EXPECT_TRUE(inner.is_ok() && inner.value());
        return old.value();
    });
    ASSERT_TRUE(admitted.is_ok());
    EXPECT_FALSE(admitted.value()) << "old builder must not claim the new generation's identical phase";
    auto st = router->state.lock();
    EXPECT_EQ(st->discovery_side_throttle.at(side).schema_response_packet_id, fresh_id);
    EXPECT_TRUE(any_owner(*st, std::make_pair(side, fresh_id)));
    EXPECT_FALSE(any_owner(*st, std::make_pair(side, old_id)));
}

TEST(RoutingSchemaPrefixAdmission, ClearRacingAtomicCatalogAdmissionCannotLeaveAnOrphan) {
    for (int i = 0; i < 32; ++i) {
        auto [router, clock] = make_router(2);
        (void)clock;
        const RouterSideId side = router->add_side_packet("CAN", ok_packet_side());
        ASSERT_TRUE(router->announce_discovery().is_ok());
        ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        std::barrier barrier(2);
        Result<bool> result = false;
        std::thread thread([&] {
            result = router->admit_schema_response_catalog_with(side, [&]() -> Result<Packet> {
                auto packet = discovery::build_discovery_schema("PB", 1);
                if (packet.is_err()) return packet;
                barrier.arrive_and_wait();
                return packet;
            });
        });
        barrier.arrive_and_wait();
        router->clear_tx_queue();
        thread.join();
        ASSERT_TRUE(result.is_ok());
        auto st = router->state.lock();
        EXPECT_FALSE(st->discovery_side_throttle.at(side).schema_response_active());
        EXPECT_FALSE(any_owner(*st, std::nullopt));
    }
}

TEST(RoutingSchemaPrefixAdmission, WaitingCatalogRespectsPolicyWithoutAllocatingAndRecoversAfterAllow) {
    auto [router, clock] = make_router(2);
    (void)clock;
    const RouterSideId side = router->add_side_packet("CAN", ok_packet_side());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(router->set_typed_route(std::nullopt, DataType::DISCOVERY_SCHEMA, side, false).is_ok());
    for (int i = 0; i < 10; ++i) {
        auto admitted = router->admit_schema_response_catalog_with(side, []() -> Result<Packet> {
            ADD_FAILURE() << "blocked schema policy must not allocate a catalog";
            std::abort();
        });
        ASSERT_TRUE(admitted.is_ok());
        EXPECT_FALSE(admitted.value());
    }
    ASSERT_TRUE(router->set_typed_route(std::nullopt, DataType::DISCOVERY_SCHEMA, side, true).is_ok());
    auto admitted = router->admit_schema_response_catalog(side);
    ASSERT_TRUE(admitted.is_ok());
    EXPECT_TRUE(admitted.value());
}

TEST(RoutingSchemaPrefixAdmission, GenerationCounterExhaustionNeverWrapsOrReusesAnOldClaim) {
    auto [router, clock] = make_router(2);
    (void)clock;
    const RouterSideId side = router->add_side_packet("CAN", ok_packet_side());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    router->state.lock()->schema_response_sequence = UINT64_MAX;
    EXPECT_TRUE(is_io_err_msg(router->admit_schema_response_catalog(side), "schema generation exhausted"));
    auto st = router->state.lock();
    EXPECT_EQ(st->schema_response_sequence, UINT64_MAX);
    EXPECT_EQ(st->discovery_side_throttle.at(side).schema_response_phase, SchemaResponsePhase::CatalogWaiting);
    EXPECT_EQ(st->transmit_queue.len(), 0u);
}

TEST(RoutingSchemaPrefixAdmission, CoalescedExplicitAnnounceCannotRearmAnAlreadyAdmittedPrefix) {
    auto [router, clock] = make_router(2);
    (void)clock;
    TypeLog sent;
    const RouterSideId side = router->add_side_packet("CAN", sent.handler());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    EXPECT_TRUE(router->state.lock()->discovery_side_throttle.at(side).has_sent_full());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    EXPECT_TRUE(router->state.lock()->discovery_side_throttle.at(side).has_sent_full());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(router->poll_schema_response_on_side(side).is_ok());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    EXPECT_EQ(count_types(sent.snapshot(), DataType::DISCOVERY_ADDRESS), 1u);
    EXPECT_TRUE(router->state.lock()->discovery_side_throttle.at(side).has_sent_full());
}

TEST(RoutingSchemaPrefixAdmission, OldPrefixPayloadCannotEnqueueAfterClearAndNewGeneration) {
    auto [router, clock] = make_router(2);
    (void)clock;
    const RouterSideId side = router->add_side_packet("CAN", ok_packet_side());
    // Pause a real generation at its unlocked prefix-construction boundary.
    uint64_t claim = 0;
    {
        auto st = router->state.lock();
        st->schema_response_sequence += 1;
        claim = st->schema_response_sequence;
        auto& phase = st->discovery_side_throttle[side];
        phase.set_schema_response_active(true);
        phase.schema_response_phase = SchemaResponsePhase::PrefixBuilding;
        phase.schema_response_packet_id = claim;
    }
    auto old = discovery::build_discovery_topology("PB", 0, {});
    ASSERT_TRUE(old.is_ok());
    router->clear_tx_queue();
    ASSERT_TRUE(router->announce_discovery().is_ok());
    const size_t before = router->state.lock()->transmit_queue.len();
    EXPECT_TRUE(is_io_err_msg(
        router->emit_discovery_prefix_item(to_side_packet(side, old.value()), true, true, std::make_pair(side, claim)),
        "schema prefix cancelled"));
    EXPECT_EQ(router->state.lock()->transmit_queue.len(), before)
        << "old Address/Topology cannot slip behind the new generation's prefix";
}

TEST(RoutingSchemaPrefixAdmission, ContinuouslyRefilledBulkCannotBlockCatalogPriorityAdmission) {
    auto [router, clock] = make_router(2);
    auto seen = std::make_shared<std::pair<std::atomic<size_t>, std::atomic<size_t>>>();
    const RouterSideId side = router->add_side_packet("CAN", [seen](const Packet& p) -> Result<void> {
        if (p.data_type() == DataType::DISCOVERY_SCHEMA) {
            seen->first.fetch_add(1);
        } else {
            seen->second.fetch_add(1);
        }
        return Ok();
    });
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    auto ty = config::register_data_type_with_description(
        "SCHEMA_PREFIX_BULK", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 1);
    ASSERT_TRUE(ty.is_ok());
    for (uint64_t tick = 0; tick < 40; ++tick) {
        clock->store(tick, memory_order_relaxed);
        for (uint64_t offset = 0; offset < 2; ++offset) {
            auto packet = Packet::make(ty.value(), std::span<const DataEndpoint>(&ep, 1), "PB", tick * 2 + offset,
                                       arc_bytes({1}));
            ASSERT_TRUE(packet.is_ok());
            (void)router->state.lock()->push_transmit(to_side_queued(side, RouterItem::from_packet(packet.value()), 1));
        }
        ASSERT_TRUE(router->poll_schema_response_on_side(side).is_ok());
        ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        EXPECT_LE(router->state.lock()->transmit_queue.len(), 2u);
    }
    EXPECT_EQ(seen->first.load(), 1u);
    EXPECT_GE(seen->second.load(), 40u);
}

TEST(RoutingSchemaPrefixAdmission, TopologyAndCatalogRecoverUnderProtectedRefillWithExistingEvictionPolicy) {
    auto [router, clock] = make_router(2);
    TypeLog seen;
    const RouterSideId side = router->add_side_packet("CAN", seen.handler());
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    auto protected_type = config::register_data_type_with_description(
        "PREFIX_PROTECTED_ORDERED", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 200);
    ASSERT_TRUE(protected_type.is_ok());
    auto fill = [&](uint64_t tick) {
        auto packet =
            Packet::make(protected_type.value(), std::span<const DataEndpoint>(&ep, 1), "RF", tick, arc_bytes({0}));
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(
            router->state.lock()->push_transmit(to_side_queued(side, RouterItem::from_packet(packet.value()), 255)).is_ok());
    };
    fill(0);
    {
        auto st = router->state.lock();
        const TxQueued* head = st->transmit_queue.get(0);
        ASSERT_NE(head, nullptr);
        // Upstream: `!(disposable) & TX_DISPOSABLE != 0`.
        EXPECT_TRUE((static_cast<uint8_t>(~head->disposable) & router::TX_DISPOSABLE) != 0);
    }
    (void)router->announce_discovery();
    for (uint64_t tick = 250; tick <= 5000; tick += 250) {
        ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        fill(tick);
        clock->store(tick, memory_order_relaxed);
        (void)router->poll_schema_response_on_side(side);
        EXPECT_LE(router->state.lock()->transmit_queue.len(), 2u);
    }
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    EXPECT_GT(count_types(seen.snapshot(), DataType::DISCOVERY_TOPOLOGY), 0u)
        << "Topology must recover under recurring protected refill";
    EXPECT_GT(count_types(seen.snapshot(), DataType::DISCOVERY_SCHEMA), 0u)
        << "protected refill must still leave bounded catalog recovery";
}

bool deny(size_t, size_t) { return false; }

TEST(RoutingSchemaPrefixAdmission, GenuinePrefixBuildRefusalPreservesIntentUntilMemoryRecovers) {
    auto [router, clock] = make_router(2);
    auto sent = std::make_shared<std::atomic<int>>(0);
    const RouterSideId side = router->add_side_packet("CAN", [sent](const Packet& p) -> Result<void> {
        if (p.data_type() == DataType::DISCOVERY_SCHEMA) sent->fetch_add(1);
        return Ok();
    });
    struct Reset {
        ~Reset() { memory_admission::set_probe(nullptr); }
    };
    {
        Reset reset;
        memory_admission::set_probe(&deny);
        EXPECT_TRUE(router->announce_discovery().is_err());
    }
    {
        auto st = router->state.lock();
        const auto& phase = st->discovery_side_throttle.at(side);
        EXPECT_FALSE(phase.schema_response_active());
        EXPECT_TRUE(phase.schema_response_pending());
        EXPECT_EQ(phase.schema_response_phase, SchemaResponsePhase::Idle);
    }
    for (uint64_t tick = 250; tick <= 1000; tick += 10) {
        clock->store(tick, memory_order_relaxed);
        ASSERT_TRUE(router->poll_schema_response_on_side(side).is_ok());
        ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    }
    EXPECT_EQ(sent->load(), 1);
}

}  // namespace
}  // namespace sedsnet::routing_test
#endif  // SEDSNET_FEATURE_STD
