// Port of upstream src/tests/router_managed_refresh/refresh_paths.rs: managed
// refresh across direct, proxy, branch and multihop paths; grant handling.
#include "routing_managed_refresh_support.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::managed_refresh_test {
namespace {

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshDirect) {
    Fixture f = committed("direct", {{0, 1}}, false);
    invalidate_request_and_assert(f);
    EXPECT_EQ(f.errors, 0u);
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshProxy) {
    Fixture f = committed("proxy", {{0, 1}, {1, 2}}, false);
    invalidate_request_and_assert(f);
    EXPECT_EQ(f.errors, 0u);
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshBranch) {
    Fixture f = committed("branch", {{0, 1}, {1, 2}, {1, 3}}, false);
    const Packet untouched = f.routers[2]->cached_managed_variable(f.ty).value();
    invalidate_request_and_assert(f);
    EXPECT_EQ(f.routers[2]->cached_managed_variable(f.ty).value(), untouched);
    EXPECT_EQ(f.errors, 0u);
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshMultihop) {
    Fixture f = committed("multihop", {{0, 1}, {1, 2}, {2, 3}}, false);
    invalidate_request_and_assert(f);
    EXPECT_EQ(f.errors, 0u);
}

TEST(RoutingManagedRefreshPaths, GenericManagedRejectedCallbackInvalidationRetries) {
    const std::pair<const char*, std::vector<std::pair<size_t, size_t>>> cases[] = {
        {"direct_reject", {{0, 1}}},
        {"proxy_reject", {{0, 1}, {1, 2}}},
    };
    for (const auto& [name, edges] : cases) {
        SCOPED_TRACE(name);
        Fixture f = committed(name, edges, true);
        EXPECT_EQ(f.errors, 1u);
        EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 2u);
    }
}

TEST(RoutingManagedRefreshPaths, GenericManagedFreshRevisionCrossesCompletedProxy) {
    Fixture f = committed("fresh", {{0, 1}, {1, 2}}, false);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    f.publish(2, 2);
    f.pump(400, 300);
    for (const auto& r : f.routers) {
        const Packet value = r->cached_managed_variable(f.ty).value();
        EXPECT_NE(value.packet_id(), original.packet_id());
        EXPECT_EQ(value.timestamp(), 399u);
        EXPECT_EQ(payload_of(value), std::vector<uint8_t>{2});
        EXPECT_FALSE(r->has_pending_reliable_tx_type(f.ty));
    }
}

std::vector<uint8_t> initial_ack(const Fixture& f, uint64_t id) {
    for (const auto& [from, to, bytes] : f.frames) {
        if (from != 2 || to != 1) continue;
        auto packet = wire_format::unpack_packet(bytes);
        if (packet.is_err()) continue;
        if (packet.value().data_type() != DataType::RELIABLE_ACK) continue;
        uint8_t id_le[8];
        for (int i = 0; i < 8; ++i) id_le[i] = static_cast<uint8_t>(id >> (8 * i));
        if (payload_of(packet.value()) == std::vector<uint8_t>(id_le, id_le + 8)) return bytes;
    }
    ADD_FAILURE() << "initial leaf delivery must have a real old owner receipt";
    std::abort();
}

bool any_e2e_owner_of(const Fixture& f, size_t router) {
    auto state = f.routers[router]->state.lock();
    for (const auto& [id, owner] : state->end_to_end_reliable_tx) {
        auto ty = Router::item_data_type(owner->data);
        if (ty.is_ok() && ty.value() == f.ty) return true;
    }
    return false;
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshHopSurvivesOldAckAndTransportRefusal) {
    Fixture f = committed("old_ack_busy", {{0, 1}, {1, 2}}, false);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    const auto old_ack = initial_ack(f, original.packet_id());
    const RouterSideId ingress = f.link(2, 1).side;
    EXPECT_TRUE(f.routers[2]->invalidate_network_variable_cache(f.ty));
    {
        auto got = f.routers[2]->get_network_variable(f.ty, std::nullopt);
        ASSERT_TRUE(got.is_ok());
        EXPECT_FALSE(got.value().has_value());
    }
    f.pump(400, 3);
    EXPECT_EQ(hops(f, original.packet_id()), 1u)
        << "reply must have actual shared-budget queue ownership before its transport callback";
    EXPECT_EQ(pending_grants(f), 0u) << "grant consumed only after hop admission";
    EXPECT_FALSE(any_e2e_owner_of(f, 1)) << "no fabricated new frozen reader cohort";
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(old_ack, ingress).is_ok());
    EXPECT_EQ(hops(f, original.packet_id()), 1u) << "old final ACK cannot retire a new ToSide hop";
    f.link(1, 2).blocked->store(true, std::memory_order_relaxed);
    f.pump(403, 3);
    EXPECT_FALSE(f.routers[2]->cached_managed_variable(f.ty).has_value());
    EXPECT_EQ(hops(f, original.packet_id()), 1u) << "busy callback retains its exact original observation";
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(old_ack, ingress).is_ok());
    EXPECT_EQ(hops(f, original.packet_id()), 1u);
    f.link(1, 2).blocked->store(false, std::memory_order_relaxed);
    f.pump(406, 200);
    const auto restored = f.routers[2]->cached_managed_variable(f.ty);
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(restored->packet_id(), original.packet_id());
    EXPECT_EQ(restored->timestamp(), 99u);
    EXPECT_EQ(hops(f, original.packet_id()), 0u);
    EXPECT_FALSE(f.routers[1]->can_write_managed_variable(f.ty));
    EXPECT_FALSE(f.routers[2]->can_write_managed_variable(f.ty));
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshNoGetDoesNotBypassCompletedDuplicate) {
    Fixture f = committed("no_get", {{0, 1}, {1, 2}}, false);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    EXPECT_TRUE(f.routers[2]->invalidate_network_variable_cache(f.ty));
    const RouterSideId upstream = f.link(0, 1).side;
    const auto packet = wire_format::pack_packet(original);
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(packet.span(), upstream).is_ok());
    f.pump(400, 200);
    EXPECT_FALSE(f.routers[2]->cached_managed_variable(f.ty).has_value());
    EXPECT_EQ(hops(f, original.packet_id()), 0u);
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshDuplicateRequestAndObservationAreBounded) {
    Fixture f = committed("repeated", {{0, 1}, {1, 2}}, false);
    invalidate_request_and_assert(f);
    const uint64_t before = f.callbacks->load(std::memory_order_relaxed);
    const auto request = first_frame(f, 2, 1, DataType::MANAGED_VARIABLE_REQUEST);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    const auto value = wire_format::pack_packet(original);
    const RouterSideId down = f.link(2, 1).side;
    const RouterSideId up = f.link(0, 1).side;
    const size_t before_frames = count_frames(f, 1, 2, f.ty);
    for (int i = 0; i < 32; ++i) {
        ASSERT_TRUE(f.routers[1]->rx_packed_from_side(request, down).is_ok());
        ASSERT_TRUE(f.routers[1]->rx_packed_from_side(value.span(), up).is_ok());
    }
    f.pump(5400, 200);
    EXPECT_EQ(pending_grants(f), 0u);
    EXPECT_EQ(hops(f, original.packet_id()), 0u);
    EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), before);
    EXPECT_EQ(count_frames(f, 1, 2, f.ty), before_frames) << "replayed request IDs cannot mint more hop sends";
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshGrantCancelsOnDifferentRevision) {
    Fixture f = committed("changed", {{0, 1}, {1, 2}}, false);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    EXPECT_TRUE(f.routers[2]->invalidate_network_variable_cache(f.ty));
    ASSERT_TRUE(f.routers[2]->get_network_variable(f.ty, std::nullopt).is_ok());
    f.pump(400, 2);
    EXPECT_EQ(pending_grants(f), 1u);
    const RouterSideId upstream = f.link(0, 1).side;
    const Packet newer =
        Packet::make(f.ty, std::span<const DataEndpoint>(&f.ep, 1), "writer", 401, bytes_of({2})).value().with_nonce(2);
    ASSERT_TRUE(f.routers[1]->rx_from_side(newer, upstream).is_ok());
    EXPECT_EQ(pending_grants(f), 0u) << "new revision invalidates, never counts as the owed unchanged response";
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(wire_format::pack_packet(original).span(), upstream).is_ok());
    EXPECT_EQ(hops(f, original.packet_id()), 0u);
    f.pump(402, 200);
    EXPECT_EQ(payload_of(f.routers[2]->cached_managed_variable(f.ty).value()), std::vector<uint8_t>{2});
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshSharedAdmissionRefusalKeepsGrant) {
    Fixture f = committed("shared_refusal", {{0, 1}, {1, 2}}, false);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    EXPECT_TRUE(f.routers[2]->invalidate_network_variable_cache(f.ty));
    ASSERT_TRUE(f.routers[2]->get_network_variable(f.ty, std::nullopt).is_ok());
    f.pump(400, 2);
    EXPECT_EQ(pending_grants(f), 1u);
    // Fault injection at the exact shared-admission boundary; no public budget
    // policy is changed by production code or relaxed by this test.
    size_t limit = 0;
    {
        auto state = f.routers[1]->state.lock();
        limit = state->memory.max_queue_budget;
        state->memory.max_queue_budget = 0;
    }
    f.pump(402, 1);
    f.routers[1]->state.lock()->memory.max_queue_budget = limit;
    EXPECT_EQ(f.errors, 1u);
    EXPECT_EQ(pending_grants(f), 1u);
    EXPECT_EQ(hops(f, original.packet_id()), 0u);
    std::optional<std::vector<uint8_t>> reply;
    for (const auto& [from, to, b] : f.frames) {
        if (from != 0 || to != 1 || !envelope_is(b, f.ty)) continue;
        if (wire_format::peek_envelope(b).value().target_senders.empty()) {
            reply = b;
            break;
        }
    }
    ASSERT_TRUE(reply.has_value());
    const RouterSideId upstream = f.link(0, 1).side;
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(*reply, upstream).is_ok());
    EXPECT_EQ(hops(f, original.packet_id()), 1u);
    EXPECT_EQ(pending_grants(f), 0u);
    f.pump(403, 200);
    EXPECT_EQ(f.routers[2]->cached_managed_variable(f.ty).value().packet_id(), original.packet_id());
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshWrongIngressDoesNotConsumeGrant) {
    Fixture f = committed("wrong_ingress", {{0, 1}, {1, 2}}, false);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    EXPECT_TRUE(f.routers[2]->invalidate_network_variable_cache(f.ty));
    ASSERT_TRUE(f.routers[2]->get_network_variable(f.ty, std::nullopt).is_ok());
    f.pump(400, 2);
    EXPECT_EQ(pending_grants(f), 1u);
    const RouterSideId downstream = f.link(2, 1).side;
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(wire_format::pack_packet(original).span(), downstream).is_ok());
    EXPECT_EQ(pending_grants(f), 1u);
    EXPECT_EQ(hops(f, original.packet_id()), 0u);
    f.pump(402, 200);
    EXPECT_EQ(f.routers[2]->cached_managed_variable(f.ty).value().packet_id(), original.packet_id());
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshLeaseAndClockBackstepCannotRearm) {
    for (bool rollback : {false, true}) {
        SCOPED_TRACE(rollback ? "rollback" : "expired");
        Fixture f = committed("expired", {{0, 1}, {1, 2}}, false);
        const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
        EXPECT_TRUE(f.routers[2]->invalidate_network_variable_cache(f.ty));
        ASSERT_TRUE(f.routers[2]->get_network_variable(f.ty, std::nullopt).is_ok());
        f.pump(400, 2);
        EXPECT_EQ(pending_grants(f), 1u);
        f.clock->store(rollback ? 398 : 401 + discovery::DISCOVERY_ROUTE_TTL_MS + 1, std::memory_order_relaxed);
        const RouterSideId upstream = f.link(0, 1).side;
        ASSERT_TRUE(f.routers[1]->rx_packed_from_side(wire_format::pack_packet(original).span(), upstream).is_ok());
        EXPECT_EQ(pending_grants(f), 0u);
        EXPECT_EQ(hops(f, original.packet_id()), 0u);
    }
}

TEST(RoutingManagedRefreshPaths, GenericManagedRefreshSameSourceIdentityDoesNotReapplyWarmObservers) {
    Fixture f = committed("observers", {{0, 1}, {1, 2}, {1, 3}}, false);
    std::vector<uint64_t> before;
    for (const auto& n : f.observer_callbacks) before.push_back(n->load(std::memory_order_relaxed));
    invalidate_request_and_assert(f);
    std::vector<uint64_t> after;
    for (const auto& n : f.observer_callbacks) after.push_back(n->load(std::memory_order_relaxed));
    EXPECT_EQ(after, before) << "source packet unchanged; transport recipient metadata is not a new application value";
}

}  // namespace
}  // namespace sedsnet::managed_refresh_test

#endif  // SEDSNET_FEATURE_STD
