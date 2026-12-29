// Port of upstream src/tests/router_cold_cycle_trace/publishers_and_budgets.rs.
//
// Receipt binding, publisher obligations and route budgets.
#include <gtest/gtest.h>

#include "tx_cold_cycle_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::cold_cycle;

TEST(TxColdCyclePublishersAndBudgets, CycleEdgeReceiptRequiresExactTargetSourceAndCrcBinding) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}});
    Link held = f.remove_link(3, 1);
    f.publish(1, 1);
    const uint64_t id = owner_id(f);
    f.pump(100, 1);
    std::vector<uint8_t> body;
    {
        auto taken = held.wire->take();
        auto it = std::find_if(taken.begin(), taken.end(), [&](const auto& b) { return envelope_is(b, f.ty); });
        ASSERT_NE(it, taken.end());
        body = *it;
    }
    Packet unpacked = unwrap(wire_format::unpack_packet(body));
    // Reconstruct an unfrozen source identity: the production attach helper
    // intentionally preserves an already frozen cohort instead of retargeting.
    Packet packet = unwrap(Packet::make(unpacked.data_type(), unpacked.endpoints(), unpacked.sender(),
                                        unpacked.timestamp(),
                                        sedsnet::SharedSlice<uint8_t>::copy_from(unpacked.payload())))
                        .with_nonce(unpacked.nonce());
    const uint64_t wrong_target = Router::sender_hash(f.routers[2]->sender().view());
    RouterItem retargeted = unwrap(f.routers[0]->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)),
                                                                              std::span(&wrong_target, 1)));
    const std::vector<uint8_t> wire = item_wire(retargeted);
    EXPECT_EQ(unwrap(wire_format::packet_id_from_wire(wire)), id);
    unwrap(f.routers[1]->rx_packed_from_side(wire, held.side));
    EXPECT_EQ(ack_count(f, 1, id), 0u);
    Packet wrong = make_packet(f.ty, f.ep, "other-writer", 99, one_byte(1), 1);
    const uint64_t local = Router::sender_hash(f.routers[1]->sender().view());
    RouterItem data =
        unwrap(f.routers[0]->attach_wire_contract_to_item(RouterItem::from_packet(std::move(wrong)), std::span(&local, 1)));
    RouterRxItem fault{held.side, std::move(data), 254};
    // Internal-key fault injection: ordinary RX computes its key from the wire.
    // Even with a deliberately wrong key, a different retained publisher source
    // cannot authorize a receipt for this original owner.
    unwrap(f.routers[1]->queue_duplicate_proxy_edge_receipt(fault, id));
    EXPECT_EQ(ack_count(f, 1, id), 0u);
    std::vector<uint8_t> damaged = body;
    damaged.back() ^= 1;
    // A damaged CRC is refused where the frame enters; internal receipt
    // bookkeeping only ever sees admitted frames.
    {
        Result<void> r = f.routers[1]->rx_packed_from_side(damaged, held.side);
        EXPECT_TRUE(r.is_err() && r.error().is(TelemetryError::Kind::Unpack, "crc32 mismatch"))
            << (r.is_ok() ? "Ok" : r.error().to_string());
    }
    EXPECT_EQ(ack_count(f, 1, id), 0u);
    {
        auto state = f.routers[1]->state.lock();
        // Only the segment receipt sent on acceptance completed it.
        EXPECT_TRUE(state->reliable_return_routes.at(id).delivery_completed);
        // Router 2 acknowledged as a segment proxy; router 3's receipt is
        // behind the held back edge.
        std::vector<uint64_t> keys;
        for (const auto& [k, v] : state->end_to_end_reliable_tx.at(id)->pending_destinations) keys.push_back(k);
        EXPECT_EQ(keys, std::vector<uint64_t>{Router::sender_hash(f.routers[3]->sender().view())});
    }
}

TEST(TxColdCyclePublishersAndBudgets, CycleOriginalPublisherIsNotADownstreamObligation) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 0}, {2, 3}});
    f.publish(1, 1);
    const uint64_t id = owner_id(f);
    const uint64_t publisher = Router::sender_hash(f.routers[0]->sender().view());
    f.pump(100, 1);
    bool publisher_owed = false;
    for (size_t i = 0; i < f.routers.size(); ++i) {
        auto state = f.routers[i]->state.lock();
        auto it = state->end_to_end_reliable_tx.find(id);
        if (it != state->end_to_end_reliable_tx.end()) {
            std::cerr << "PUBLISHER_CYCLE at100 node=" << i << " pending=" << it->second->pending_destinations.size()
                      << "\n";
            publisher_owed |= it->second->pending_destinations.count(publisher) != 0;
        }
    }
    f.pump(101, 499);
    std::vector<bool> pending;
    for (size_t i = 0; i < f.routers.size(); ++i) pending.push_back(f.owes(i, id));
    std::cerr << "PUBLISHER_CYCLE publisher_owed=" << publisher_owed
              << " target_callbacks=" << f.callbacks->load(std::memory_order_relaxed) << " errors=" << f.errors << "\n";
    EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(std::none_of(pending.begin(), pending.end(), [](bool p) { return p; }))
        << "the original source echo cannot own an unfulfillable child receipt";
    EXPECT_FALSE(publisher_owed) << "the origin must not become a child of its own forwarded observation";
}

TEST(TxColdCyclePublishersAndBudgets, CycleAssignedCompactKnownPublisherClosesWithoutSelfReplay) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 0}, {2, 3}});
    const NodeAddress assigned = 0x1357'2468;
    unwrap(f.routers[0]->set_address_assignment(AddressAssignmentMode::Static(assigned)));
    f.pump(100, 200);
    EXPECT_EQ(f.routers[0]->current_address(), assigned);
    for (size_t node : {size_t{1}, size_t{2}}) {
        auto entry = f.routers[node]->resolve_address(assigned);
        ASSERT_TRUE(entry.has_value());
        EXPECT_EQ(entry->hostname.view(), "writer");
    }
    const uint64_t now = f.clock->load(std::memory_order_relaxed);
    Packet packet = make_packet(f.ty, f.ep, "@addr:" + std::to_string(assigned), now, one_byte(1), 47);
    const uint64_t id = packet.packet_id();
    const Packet original = packet;
    unwrap(f.routers[0]->on_network_variable_update(f.ty, [original](const Packet& received) -> Result<void> {
        std::cerr << "ASSIGNED_OBSERVATION id_same=" << (original.packet_id() == received.packet_id())
                  << " sender_original=" << original.sender() << " sender_received=" << received.sender()
                  << " time_same=" << (original.timestamp() == received.timestamp())
                  << " nonce_same=" << (original.nonce() == received.nonce()) << "\n";
        return Ok();
    }));
    unwrap(f.routers[0]->set_network_variable(std::move(packet)));
    std::cerr << "ASSIGNED_SOURCE callback_after_set=" << f.observer_callbacks[0]->load(std::memory_order_relaxed)
              << "\n";
    unwrap(f.routers[0]->process_all_queues_with_timeout(0));
    std::cerr << "ASSIGNED_SOURCE callback_after_local_dispatch="
              << f.observer_callbacks[0]->load(std::memory_order_relaxed) << "\n";
    f.pump(now + 1, 500);
    std::cerr << "ASSIGNED_SOURCE callback_after_air=" << f.observer_callbacks[0]->load(std::memory_order_relaxed)
              << "\n";
    EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u);
    EXPECT_EQ(f.observer_callbacks[0]->load(std::memory_order_relaxed), 0u) << "self source echo remains suppressed";
    for (size_t i = 0; i < f.routers.size(); ++i) EXPECT_FALSE(f.owes(i, id)) << "node " << i;
    EXPECT_EQ(f.errors, 0u);
}

TEST(TxColdCyclePublishersAndBudgets, CyclePublisherFilterPreservesFrozenUnknownAndCollisionOwners) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 0}, {2, 3}});
    const auto& node = f.routers[2];
    const RouterSideId parent = f.link(1, 2).side;
    const uint64_t writer = Router::sender_hash("writer");
    const uint64_t leaf = Router::sender_hash(f.routers[3]->sender().view());
    auto make = [&](const std::string& sender) { return make_packet(f.ty, f.ep, sender, 99, one_byte(1), 48); };
    Packet named = make("writer");
    {
        auto state = node->state.lock();
        auto selected = unwrap(node->expected_end_to_end_destinations_locked(*state, RouterItem::from_packet(named),
                                                                              parent, true, true));
        EXPECT_EQ(selected.count(writer), 0u);
        EXPECT_EQ(selected.count(leaf), 1u);
    }
    const uint64_t frozen_targets[2] = {writer, leaf};
    RouterItem frozen = unwrap(
        f.routers[0]->attach_wire_contract_to_item(RouterItem::from_packet(named), std::span(frozen_targets)));
    {
        auto state = node->state.lock();
        auto selected = unwrap(node->expected_end_to_end_destinations_locked(*state, frozen, parent, true, false));
        EXPECT_EQ(selected.count(writer), 1u);
        EXPECT_EQ(selected.count(leaf), 1u);
    }
    const NodeAddress unknown = 0xdead'beefu;
    {
        auto state = node->state.lock();
        EXPECT_FALSE(Router::hostname_for_address_borrowed_locked(*state, unknown).has_value());
    }
    auto item_of = [](const Packet& pkt, bool packed) {
        return packed ? RouterItem::from_packed(shared_bytes::convert<SharedBytes>(wire_format::pack_packet(pkt)))
                      : RouterItem::from_packet(pkt);
    };
    for (bool packed : {false, true}) {
        RouterItem data = item_of(make("@addr:" + std::to_string(unknown)), packed);
        auto state = node->state.lock();
        auto selected = unwrap(node->expected_end_to_end_destinations_locked(*state, data, parent, true, true));
        EXPECT_EQ(selected.count(writer), 1u) << "packed=" << packed;
        EXPECT_EQ(selected.count(leaf), 1u) << "packed=" << packed;
    }
    const char* a = "cycle-collision-90789";
    const char* b = "cycle-collision-91958";
    const uint32_t address = packet::sender_address_u32(a);
    ASSERT_EQ(address, packet::sender_address_u32(b));
    ASSERT_NE(Router::sender_hash(a), Router::sender_hash(b));
    {
        auto state = node->state.lock();
        state->address_by_value.erase(address);
        const RouterSideId other = f.link(0, 2).side;
        DiscoverySideState& route = state->discovery_routes.get_mut().at(other);
        for (const char* name : {a, b}) {
            auto sender = std::make_unique<DiscoverySenderState>();
            sender->reachable_network_variables = {f.ty};
            sender->last_seen_ms = 99;
            route.announcers.insert_or_assign(std::string(name), std::move(sender));
        }
        EXPECT_FALSE(Router::hostname_for_address_borrowed_locked(*state, address).has_value());
    }
    for (bool packed : {false, true}) {
        RouterItem data = item_of(make("@addr:" + std::to_string(address)), packed);
        auto state = node->state.lock();
        auto selected = unwrap(node->expected_end_to_end_destinations_locked(*state, data, parent, true, true));
        EXPECT_EQ(selected.count(Router::sender_hash(a)), 1u) << "packed=" << packed;
        EXPECT_EQ(selected.count(Router::sender_hash(b)), 1u) << "packed=" << packed;
        EXPECT_EQ(selected.count(leaf), 1u) << "packed=" << packed;
    }
}

TEST(TxColdCyclePublishersAndBudgets, CycleIncrementalRouteBudgetRefusalLeaksNoAdmissionOrReceipt) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}});
    const auto& node = f.routers[1];
    const RouterSideId side = f.link(0, 1).side;
    Packet packet = make_packet(f.ty, f.ep, "writer", 99, one_byte(1), 50);
    const uint64_t id = packet.packet_id();
    const uint64_t target = Router::sender_hash(node->sender().view());
    RouterItem data = unwrap(
        f.routers[0]->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)), std::span(&target, 1)));
    const std::vector<uint8_t> wire = item_wire(data);
    size_t used, count, queue, budget;
    uint64_t sequence;
    {
        auto state = node->state.lock();
        used = state->shared_queue_bytes_used();
        count = state->reliable_return_routes.size();
        sequence = state->local_admission_sequence;
        queue = state->transmit_queue.len();
        budget = state->memory.max_queue_budget;
        state->memory.max_queue_budget = used + RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES - 1;
    }
    EXPECT_TRUE(node->rx_packed_from_side(wire, side).is_err());
    {
        auto state = node->state.lock();
        EXPECT_EQ(state->shared_queue_bytes_used(), used);
        EXPECT_EQ(state->reliable_return_routes.size(), count);
        EXPECT_EQ(state->reliable_return_routes.count(id), 0u);
        EXPECT_EQ(state->local_admission_sequence, sequence);
        EXPECT_EQ(state->transmit_queue.len(), queue);
    }
    EXPECT_EQ(f.observer_callbacks[1]->load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(ack_count(f, 1, id), 0u);
    EXPECT_FALSE(node->cached_managed_variable(f.ty).has_value());
    // Exact headroom admits the logical record; renewing it requires no second
    // charge even when the budget is precisely the already-used amount.
    node->state.lock()->memory.max_queue_budget = used + RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES;
    {
        auto guard = unwrap(node->begin_reliable_local_admission(side, id));
        ASSERT_TRUE(guard.has_value());
    }
    const size_t exact = node->state.lock()->shared_queue_bytes_used();
    EXPECT_EQ(exact, used + RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES);
    node->state.lock()->memory.max_queue_budget = exact;
    {
        auto guard = unwrap(node->begin_reliable_local_admission(side, id));
        ASSERT_TRUE(guard.has_value());
    }
    EXPECT_EQ(node->state.lock()->shared_queue_bytes_used(), exact);
    node->state.lock()->memory.max_queue_budget = budget;
}

TEST(TxColdCyclePublishersAndBudgets, CycleFullReturnRouteWindowReusesChargeWithoutGrowth) {
    Fixture f = cycle_fixture({{0, 1}});
    const auto& node = f.routers[1];
    const RouterSideId side = f.link(0, 1).side;
    const size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
    for (size_t id = 1; id <= cap; ++id) {
        auto guard = unwrap(node->begin_reliable_local_admission(side, static_cast<uint64_t>(id)));
        ASSERT_TRUE(guard.has_value());
    }
    size_t used, budget;
    {
        auto state = node->state.lock();
        EXPECT_EQ(state->reliable_return_routes.size(), cap);
        used = state->shared_queue_bytes_used();
        budget = state->memory.max_queue_budget;
        state->memory.max_queue_budget = used;
    }
    {
        auto guard = unwrap(node->begin_reliable_local_admission(side, UINT64_MAX - 1));
        ASSERT_TRUE(guard.has_value());
    }
    {
        auto state = node->state.lock();
        EXPECT_EQ(state->shared_queue_bytes_used(), used);
        EXPECT_EQ(state->reliable_return_routes.size(), cap);
        for (const auto& [rid, route] : state->reliable_return_routes) {
            EXPECT_EQ(route.local_admission_token, 0u) << "route " << rid;
        }
        state->memory.max_queue_budget = budget;
    }
}

}  // namespace
