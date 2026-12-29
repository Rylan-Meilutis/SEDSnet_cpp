// Port of upstream tests/memory_pressure/admission_recovery.rs: ingress
// refusal under pressure while retained work keeps dispatching.
#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

TEST(MemoryPressureAdmissionRecovery, PressureRejectsNewIngressWhileRetainedWorkDispatchesAndRecovers) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep = endpoint("PRESSURE_LOCAL");
    const DataType ty = data_type("PRESSURE_VALUE", static_data(1, MessageDataType::Float32),
                                  std::span(&ep, 1), ReliableMode::None, 0);
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(ep, [delivered](const Packet&) -> Result<void> {
        delivered->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    auto router = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());
    for (int i = 1; i <= 3; ++i) {
        const float v[] = {static_cast<float>(i)};
        unwrap(router->tx_queue(unwrap(Packet::from_f32_slice(ty, v, std::span(&ep, 1), static_cast<uint64_t>(i)))));
    }
    router->add_side_packed("pressure-test", ok_side);
    const float four[] = {4.0f};
    const Packet incoming = unwrap(Packet::from_f32_slice(ty, four, std::span(&ep, 1), 4));
    const auto wire = wire_format::pack_packet(incoming);
    const size_t before = memory_admission::rejected_operations();
    Reset reset;
    ALLOW.store(false, memory_order_relaxed);
    memory_admission::set_probe(probe);
    EXPECT_TRUE(is_memory_pressure(router->rx_packed(view(wire))));
    EXPECT_EQ(memory_admission::rejected_operations(), before + 1);
    EXPECT_TRUE(is_memory_pressure(router->announce_discovery()));
    unwrap(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(delivered->load(memory_order_relaxed), 3u) << "pressure prevented retained queue dispatch";
    const float five[] = {5.0f};
    unwrap(router->tx_queue(unwrap(Packet::from_f32_slice(ty, five, std::span(&ep, 1), 5))));
    // Normal maintenance must also defer refused snapshots and release work.
    unwrap(router->process_all_queues());
    EXPECT_EQ(delivered->load(memory_order_relaxed), 4u);
    ALLOW.store(true, memory_order_relaxed);
    unwrap(router->rx_packed(view(wire)));
    EXPECT_EQ(delivered->load(memory_order_relaxed), 5u) << "rejected packet was incorrectly deduplicated";
}

TEST(MemoryPressureAdmissionRecovery, RelayDrainsBackpressuredFramesEvenWhenDiscoveryAdmissionIsRefused) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    ALLOW.store(true, memory_order_relaxed);
    const DataEndpoint ep = endpoint("RELAY_PRESSURE_SINK");
    const DataType ty = data_type("RELAY_PRESSURE_FRAME", dynamic_data(MessageDataType::Binary), std::span(&ep, 1),
                                  ReliableMode::None, 10);
    auto blocked = std::make_shared<std::atomic<bool>>(true);
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    Relay relay(zero_clock());
    const auto ingress = relay.add_side_packed("upstream", ok_side);
    relay.add_side_packed("downstream", [blocked, delivered, ty](std::span<const uint8_t> bytes) -> Result<void> {
        if (blocked->load(memory_order_relaxed)) return Err(TelemetryError::Io("link full"));
        auto env = wire_format::peek_envelope(bytes);
        if (env.is_ok() && env.value().ty == ty) delivered->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    const auto first = wire_format::pack_packet(unwrap(Packet::make(ty, std::span(&ep, 1), "PRESSURE", 1, filled(3, 512))));
    unwrap(relay.rx_packed_from_side(ingress, view(first)));
    const auto service = relay.process_all_queues_with_timeout(0);
    EXPECT_TRUE(service.is_ok() || service.error().is(TelemetryError::Kind::Io));
    EXPECT_EQ(delivered->load(memory_order_relaxed), 0u);
    ALLOW.store(false, memory_order_relaxed);
    memory_admission::set_probe(probe);
    const auto retry = wire_format::pack_packet(unwrap(Packet::make(ty, std::span(&ep, 1), "PRESSURE", 2, filled(4, 512))));
    EXPECT_TRUE(is_memory_pressure(relay.rx_packed_from_side(ingress, view(retry))));
    EXPECT_TRUE(is_memory_pressure(relay.announce_discovery()));
    blocked->store(false, memory_order_relaxed);
    unwrap(relay.process_all_queues_with_timeout(0));
    EXPECT_EQ(delivered->load(memory_order_relaxed), 1u)
        << "relay stranded retained traffic while memory-pressure maintenance failed";
    ALLOW.store(true, memory_order_relaxed);
    unwrap(relay.rx_packed_from_side(ingress, view(retry)));
    unwrap(relay.process_all_queues_with_timeout(0));
    EXPECT_EQ(delivered->load(memory_order_relaxed), 2u)
        << "refused ingress was incorrectly deduplicated or did not recover";
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(MemoryPressureAdmissionRecovery, FullArenaKeepsOwnedHeapWorkAndDispatchRecovers) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("ARENA_PRESSURE_SINK");
    const DataType ty = data_type("ARENA_PRESSURE_FRAME", dynamic_data(MessageDataType::Binary), std::span(&ep, 1),
                                  ReliableMode::None, 10);
    auto store = unwrap(packet_store::PacketStore::make(8192, 32, 512));
    packet_store::set_default_store(store);
    auto output = std::make_shared<std::atomic<size_t>>(0);
    {
        auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
        router->add_side_packed("wire", [output, ty](std::span<const uint8_t> bytes) -> Result<void> {
            auto env = wire_format::peek_envelope(bytes);
            if (env.is_ok() && env.value().ty == ty) output->fetch_add(1, memory_order_relaxed);
            return Ok();
        });
        for (uint64_t timestamp = 1; timestamp <= 3; ++timestamp) {
            const Packet packet = unwrap(Packet::make(ty, std::span(&ep, 1), "PRESSURE", timestamp, filled(9, 600)));
            unwrap(router->tx_packed_queue(wire_format::pack_packet(packet)));
        }
        std::optional<packet_store::StoredBytes> blocker =
            unwrap(store->store(std::vector<uint8_t>(store->stats().largest_gap, 0)));
        EXPECT_EQ(store->stats().largest_gap, 0u);
        const auto retry =
            wire_format::pack_packet(unwrap(Packet::make(ty, std::span(&ep, 1), "PRESSURE", 4, filled(8, 600))));
        // Explicit arena insertion remains strict. Optional queue parking must
        // retain the already-owned heap bytes instead of rejecting valid work.
        const uint8_t one[] = {1};
        EXPECT_TRUE(is_memory_pressure(store->store(one)));
        unwrap(router->tx_packed_queue(retry));
        unwrap(router->announce_discovery());
        unwrap(router->process_all_queues_with_timeout(0));
        EXPECT_EQ(output->load(memory_order_relaxed), 4u)
            << "full arena stopped dispatch of retained or heap-backed frames";
        blocker.reset();
        const Packet next = unwrap(Packet::make(ty, std::span(&ep, 1), "PRESSURE", 5, filled(6, 600)));
        unwrap(router->tx_packed_queue(wire_format::pack_packet(next)));
        unwrap(router->process_all_queues_with_timeout(0));
        EXPECT_EQ(output->load(memory_order_relaxed), 5u);
    }  // drop(router)
    EXPECT_EQ(store->stats().live_bytes, 0u);
}
#endif

TEST(MemoryPressureAdmissionRecovery, LiveReturnRouteSurvivesRefusedIngressButInvalidOrWrongSideDoesNot) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("LIVE_RETURN");
    const DataType ty = data_type("LIVE_RETURN_VALUE", static_data(1, MessageDataType::Float32), std::span(&ep, 1),
                                  ReliableMode::None, 0);
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig{}, atomic_clock(clock));
    Relay relay(atomic_clock(clock));
    const auto side = router->add_side_packed("uart", ok_side);
    const auto other = router->add_side_packed("other", ok_side);
    const auto relay_side = relay.add_side_packed("uart", ok_side);
    const auto relay_other = relay.add_side_packed("other", ok_side);
    const Packet discovery =
        unwrap(discovery::build_discovery_topology("LIVE_GS", 0, std::vector{board_node("LIVE_GS", {ep})}));
    unwrap(router->rx_from_side(discovery, side));
    unwrap(relay.rx_from_side(relay_side, discovery));
    unwrap(relay.process_all_queues());
    EXPECT_FALSE(router->export_topology().routes.empty());
    EXPECT_FALSE(relay.export_topology().routes.empty());
    const auto wire = wire_format::pack_packet(unwrap(Packet::make(ty, std::span(&ep, 1), "LIVE_GS", 1, f32_bytes(1.0f))));
    const auto foreign =
        wire_format::pack_packet(unwrap(Packet::make(ty, std::span(&ep, 1), "UNKNOWN_GS", 1, f32_bytes(1.0f))));
    std::vector<uint8_t> corrupt(view(wire).begin(), view(wire).end());
    corrupt.back() ^= 1;
    ALLOW.store(false, memory_order_relaxed);
    memory_admission::set_probe(probe);
    for (uint64_t now : {10'000, 20'000, 30'000, 40'000, 50'000, 60'000}) {
        clock->store(now, memory_order_relaxed);
        ALLOCATION_COUNT = 0;
        const auto router_result = router->rx_packed_queue_from_side(view(wire), side);
        const auto relay_result = relay.rx_packed_from_side(relay_side, view(wire));
        const size_t allocations = take(ALLOCATION_COUNT);
        EXPECT_TRUE(router_result.is_err());
        EXPECT_TRUE(relay_result.is_err());
        EXPECT_EQ(allocations, 0u) << "pressure liveness refresh allocated";
        (void)router->poll_discovery();
        (void)relay.poll_discovery();
        EXPECT_FALSE(router->export_topology().routes.empty()) << "live router return route expired";
        EXPECT_FALSE(relay.export_topology().routes.empty()) << "live relay return route expired";
    }
    // Neither a bad CRC, a different ingress nor an unknown source keeps this peer alive.
    clock->store(60'000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1, memory_order_relaxed);
    for (std::span<const uint8_t> bytes : {std::span<const uint8_t>(corrupt), view(foreign)}) {
        (void)router->rx_packed_queue_from_side(bytes, side);
        (void)relay.rx_packed_from_side(relay_side, bytes);
    }
    (void)router->rx_packed_queue_from_side(view(wire), other);
    (void)relay.rx_packed_from_side(relay_other, view(wire));
    (void)router->poll_discovery();
    (void)relay.poll_discovery();
    EXPECT_TRUE(router->export_topology().routes.empty());
    EXPECT_TRUE(relay.export_topology().routes.empty());
}

#if !SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(MemoryPressureAdmissionRecovery, FragmentedQueueGrowthReturnsNullWithoutCrashingOrStoppingDispatch) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("FRAGMENTED_QUEUE_LOCAL");
    const DataType ty = data_type("FRAGMENTED_QUEUE_VALUE", static_data(1, MessageDataType::Float32),
                                  std::span(&ep, 1), ReliableMode::None, 0);
    auto latest = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(ep, [latest](const Packet& packet) -> Result<void> {
        latest->store(static_cast<size_t>(packet.timestamp()), memory_order_relaxed);
        return Ok();
    });
    const auto memory = unwrap(config::RuntimeMemoryConfig::make(65536, 16, 1024, 1.25));
    auto router = Router::new_with_clock(unwrap(RouterConfig::make({handler}).with_memory_config(memory)), zero_clock());
    struct AllocationReset {
        ~AllocationReset() { REFUSE_CONTIGUOUS = std::nullopt; }
    } allocation_reset;
    CONTIGUOUS_REFUSALS = 0;
    REFUSE_CONTIGUOUS = 2048;
    const float one[] = {1.0f};
    for (uint64_t timestamp = 1; timestamp <= 64; ++timestamp) {
        unwrap(router->tx_queue(unwrap(Packet::from_f32_slice(ty, one, std::span(&ep, 1), timestamp))));
    }
    REFUSE_CONTIGUOUS = std::nullopt;
    EXPECT_GT(CONTIGUOUS_REFUSALS, 0u) << "test did not exercise the fragmented queue-ring allocation";
    unwrap(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(latest->load(memory_order_relaxed), 64u);
    for (uint64_t timestamp = 65; timestamp <= 128; ++timestamp) {
        unwrap(router->tx_queue(unwrap(Packet::from_f32_slice(ty, one, std::span(&ep, 1), timestamp))));
    }
    unwrap(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(latest->load(memory_order_relaxed), 128u);
}
#endif

}  // namespace
}  // namespace memory_pressure
#endif
