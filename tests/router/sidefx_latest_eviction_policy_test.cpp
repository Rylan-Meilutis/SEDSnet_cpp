// Port of src/router/latest/tests/eviction_policy.rs: which latest-value
// owners may be replaced, and budget failures that must not evict.
#include "sidefx_latest_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD

namespace sedsnet::router::latest_test {
namespace {

TEST(SidefxLatestEvictionPolicy, disabled_is_lossless_enabled_keeps_newest_in_same_fifo_slot) {
    auto [ty, ep] = schema("LATEST_FIFO", ReliableMode::None, 0);
    auto [router, side] = setup();
    {
        auto st = router->state.lock();
        for (uint64_t tick = 1; tick <= 3; ++tick) {
            must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", tick, 1))));
        }
        EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{1, 2, 3}));
    }
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 10, 1))));
    must(st->push_transmit(queued(side, packet(ty, {ep}, "VALVE", 11, 1))));
    for (uint64_t tick = 12; tick <= 100; ++tick) {
        must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", tick, 1))));
    }
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{100, 11})) << "replacement retains FIFO turn beside another flow";
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 99, 1))));
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{100, 11})) << "stale arrivals do not replace newer timestamp";
    const size_t before = st->transmit_queue.bytes_used();
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 100, 2))));
    EXPECT_GE(st->transmit_queue.bytes_used(), before);
    EXPECT_EQ(st->transmit_queue.len(), 2u);
}

TEST(SidefxLatestEvictionPolicy, flow_is_source_type_and_endpoint_multiset_and_selected_side_only) {
    auto [ty, ep] = schema("LATEST_FLOW", ReliableMode::None, 0);
    auto [other, ep2] = schema("LATEST_FLOW_OTHER", ReliableMode::None, 0);
    auto [router, side] = setup();
    const RouterSideId sd = router->add_side_packed("sd", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    struct Row {
        RouterSideId dst;
        DataType ty;
        std::vector<DataEndpoint> eps;
        const char* sender;
        uint64_t tick;
    };
    const std::vector<Row> rows = {
        {side, ty, {ep, ep2}, "GS", 1}, {side, ty, {ep2, ep}, "GS", 2}, {side, ty, {ep}, "GS", 3},
        {side, other, {ep2}, "GS", 4},  {side, ty, {ep}, "VALVE", 5},  {sd, ty, {ep}, "GS", 6},
        {sd, ty, {ep}, "GS", 7},
    };
    for (const auto& row : rows) {
        must(st->push_transmit(queued(row.dst, packet(row.ty, row.eps, row.sender, row.tick, 1))));
    }
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{2, 3, 4, 5, 6, 7}));
}

TEST(SidefxLatestEvictionPolicy, attempted_retry_partial_and_priority_owners_are_never_replaced) {
    auto [ty, ep] = schema("LATEST_ATTEMPT", ReliableMode::None, 0);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 1, 1))));
    auto work = pop_transmit_queue_locked(*st, 0, false);
    ASSERT_TRUE(work.has_value());
    EXPECT_EQ(work->queued.disposable & TX_LATEST_PENDING, 0);
    must(st->push_transmit(work->queued));  // even immediate callback refusal protects history
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 2, 1))));
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 3, 1))));
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{1, 3}));
    st->side_transport.at(side)->tx_chunk_progress = Box<side_transport::SideTxProgress>(side_transport::SideTxProgress{});
    {
        auto& progress = *st->side_transport.at(side)->tx_chunk_progress;
        must(progress.begin(123, 0, true));
        progress.finish(123, 1, 0, Result<void>(busy_error()));
    }
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 4, 1))));
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{1, 4}));
    st->side_transport.at(side)->tx_chunk_progress->finish(123, 2, 0, Ok());
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 5, 1))));
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{1, 5}))
        << "partial cursor owner stays protected while never-attempted pending values coalesce";
    TxQueued high = queued(side, packet(ty, {ep}, "GS", 6, 1));
    high.priority = 200;
    must(st->push_transmit(high));
    must(st->push_transmit(high));
    EXPECT_EQ(st->transmit_queue.len(), 4u);
}

TEST(SidefxLatestEvictionPolicy, queue_budget_failure_never_evicts_the_previously_accepted_sample) {
    auto [ty, ep] = schema("LATEST_QUEUE_FIT", ReliableMode::None, 0);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    st->transmit_queue = BoundedDeque<TxQueued>::make(256, 256, 1.0);
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 1, 1))));
    const size_t before = st->transmit_queue.bytes_used();
    EXPECT_TRUE(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 2, 512))).is_err());
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{1}));
    EXPECT_EQ(st->transmit_queue.bytes_used(), before);
}

TEST(SidefxLatestEvictionPolicy, discovery_ack_and_ordered_schema_never_enter_latest_policy) {
    auto [ordered, ep] = schema("LATEST_ORDERED", ReliableMode::Ordered, 0);
    auto [ty, unused] = schema("LATEST_ACK", ReliableMode::None, 0);
    (void)unused;
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    EXPECT_FALSE(st->latest_data_eligible(packet(ordered, {ep}, "GS", 1, 1), 0));
    const Packet discovery = must(discovery::build_discovery_schema_request("GS", 0));
    EXPECT_FALSE(st->latest_data_eligible(RouterItem::from_packet(discovery), 0));
    const auto ack = wire_format::pack_reliable_ack("GS", ty, 0, 1);
    EXPECT_FALSE(st->latest_data_eligible(packed(ack), 0));
}

TEST(SidefxLatestEvictionPolicy, shared_budget_failure_retains_old_sample_and_exact_accounting) {
    auto [ty, ep] = schema("LATEST_FIT", ReliableMode::None, 0);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 1, 1))));
    const size_t old_bytes = st->transmit_queue.bytes_used();
    const size_t old_shared = st->shared_queue_bytes_used();
    st->memory.max_queue_budget = old_shared;
    EXPECT_TRUE(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 2, 512))).is_err());
    EXPECT_EQ(ticks(*st), (std::vector<uint64_t>{1}));
    EXPECT_EQ(st->transmit_queue.bytes_used(), old_bytes);
    EXPECT_EQ(st->shared_queue_bytes_used(), old_shared);
}

TEST(SidefxLatestEvictionPolicy, reliable_managed_frozen_and_internal_owners_are_excluded) {
    auto [ty, ep] = schema("LATEST_GUARD", ReliableMode::None, 0);
    auto [reliable, rep] = schema("LATEST_RELIABLE", ReliableMode::Unordered, 0);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    const RouterItem data = packet(ty, {ep}, "GS", 1, 1);
    {
        auto st = router->state.lock();
        EXPECT_TRUE(st->latest_data_eligible(data, 0));
        EXPECT_FALSE(st->latest_data_eligible(packet(reliable, {rep}, "GS", 1, 1), 0));
        const Packet& p = *data.as_packet();
        const auto frozen = must(wire_format::pack_packet_with_wire_contract(
            p, std::nullopt, MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), {}));
        EXPECT_FALSE(st->latest_data_eligible(packed(frozen), 0));
        Bytes broken = to_vec(std::span<const uint8_t>(wire_format::pack_packet(p)));
        broken[0] |= 0x10;
        EXPECT_FALSE(st->latest_data_eligible(packed(sedsnet::SharedSlice<uint8_t>::from_vector(broken)), 0));
    }
    must(router->enable_managed_variable(ty));
    EXPECT_FALSE(router->state.lock()->latest_data_eligible(data, 0));
    EXPECT_FALSE(router->state.lock()->latest_data_eligible(data, 255));
}

TEST(SidefxLatestEvictionPolicy, actual_transport_refusal_keeps_attempted_owner_beside_newest_pending) {
    auto [ty, ep] = schema("LATEST_REFUSAL", ReliableMode::None, 0);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = router_with_clock(config_with_sender("GS"), now);
    auto denied = std::make_shared<std::atomic<bool>>(true);
    auto received = std::make_shared<std::pair<std::mutex, std::vector<uint64_t>>>();
    const DataType want = ty;
    const RouterSideId side =
        router->add_side_packed("radio", [denied, received, want](std::span<const uint8_t> raw) -> Result<void> {
            if (denied->load()) return busy_error();
            auto p = wire_format::unpack_packet(raw);
            if (p.is_ok() && p.value().data_type() == want) {
                std::lock_guard<std::mutex> g(received->first);
                received->second.push_back(p.value().timestamp());
            }
            return Ok();
        });
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    must(router->queue_latest_egress(side, std::nullopt, packet(ty, {ep}, "GS", 1, 1)));
    // One callback attempt creates an ordinary protected retry owner.
    std::optional<TxWork> work;
    {
        auto st = router->state.lock();
        work = pop_transmit_queue_locked(*st, 0, false);
    }
    ASSERT_TRUE(work.has_value());
    must(router->dispatch_queued_item(std::move(*work)));
    for (uint64_t tick = 2; tick <= 10; ++tick) {
        must(router->queue_latest_egress(side, std::nullopt, packet(ty, {ep}, "GS", tick, 1)));
    }
    EXPECT_EQ(ticks(*router->state.lock()), (std::vector<uint64_t>{1, 10}));
    denied->store(false);
    now->store(2);
    must(router->dispatch_tx_queue_with_timeout(0));
    std::lock_guard<std::mutex> g(received->first);
    EXPECT_EQ(received->second, (std::vector<uint64_t>{1, 10})) << "refused encoded history remains deliverable";
}

TEST(SidefxLatestEvictionPolicy, partial_sdt_owner_resumes_exactly_while_pending_coalesces_and_control_passes) {
    auto [ty, ep] = schema("LATEST_PARTIAL_SDT", ReliableMode::None, 0);
    auto [command, command_ep] = schema("LATEST_PARTIAL_CONTROL", ReliableMode::None, 255);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = router_with_clock(config_with_sender("GS"), now);
    auto allowance = std::make_shared<std::atomic<size_t>>(1);
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    auto accepted = std::make_shared<Captured>();
    const RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(64);
    const RouterSideId side = router->add_side_packed_with_priority_and_options(
        "radio",
        [allowance, attempts, accepted](std::span<const uint8_t> raw, uint8_t priority) -> Result<void> {
            if (priority < 200) {
                attempts->fetch_add(1);
                if (!take_credit(*allowance, 1)) return busy_error();
            }
            accepted->push(raw);
            return Ok();
        },
        options);
    const DataType large_ty = ty;
    const DataEndpoint large_ep = ep;
    auto large = [large_ty, large_ep](uint64_t tick) {
        uint32_t seed = 0x12345678u;
        std::vector<uint8_t> payload;
        for (int i = 0; i < 512; ++i) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            payload.push_back(static_cast<uint8_t>(seed));
        }
        return RouterItem::from_packet(must(Packet::make(large_ty, std::span<const DataEndpoint>(&large_ep, 1), "GS",
                                                         tick, sedsnet::SharedSlice<uint8_t>::from_vector(payload))));
    };
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    must(router->queue_latest_egress(side, std::nullopt, large(0)));
    must(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(accepted->len(), 1u);
    EXPECT_EQ(attempts->load(), 2u);
    EXPECT_EQ(accepted->snapshot()[0][0], side_transport::SIDE_TRANSPORT_KIND_CHUNK);
    EXPECT_FALSE(progress_idle(*router->state.lock(), side));
    for (uint64_t tick = 1; tick <= 20; ++tick) {
        must(router->queue_latest_egress(side, std::nullopt, large(tick)));
        must(router->dispatch_tx_queue_with_timeout(0));
        EXPECT_EQ(router->state.lock()->transmit_queue.len(), 2u);
    }
    EXPECT_EQ(attempts->load(), 2u) << "no fresh history encoded behind a partial owner";
    must(router->tx_item_impl(RouterTxItem::ToSide{std::nullopt, side, packet(command, {command_ep}, "GS", 30, 1)},
                              true, false));
    EXPECT_GT(accepted->len(), 1u) << "protected control passes a blocked data prefix";
    allowance->store(1000);
    now->store(2);
    must(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(router->state.lock()->transmit_queue.len(), 0u);
    auto received = std::make_shared<std::pair<std::mutex, std::vector<std::pair<uint64_t, Bytes>>>>();
    auto handler = EndpointHandler::new_packet_handler(ep, [received](const Packet& p) -> Result<void> {
        std::lock_guard<std::mutex> g(received->first);
        received->second.emplace_back(p.timestamp(), to_vec(p.payload()));
        return Ok();
    });
    auto receiver = router_at(config_with_sender("RECEIVER", {handler}), 2);
    const RouterSideId incoming = receiver->add_side_packed_with_options(
        "radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, options);
    for (const auto& frame : accepted->snapshot()) {
        must(receiver->rx_packed_from_side(frame, incoming));
    }
    std::lock_guard<std::mutex> g(received->first);
    std::vector<uint64_t> got_ticks;
    for (const auto& [tick, payload] : received->second) got_ticks.push_back(tick);
    EXPECT_EQ(got_ticks, (std::vector<uint64_t>{0, 20}));
    const RouterItem expected = large(0);
    const Bytes expected_payload = to_vec(expected.as_packet()->payload());
    for (const auto& [tick, payload] : received->second) {
        EXPECT_EQ(payload, expected_payload);
    }
}

}  // namespace
}  // namespace sedsnet::router::latest_test

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD
