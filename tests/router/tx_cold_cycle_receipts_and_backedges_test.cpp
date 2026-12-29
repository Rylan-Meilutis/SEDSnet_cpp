// Port of upstream src/tests/router_cold_cycle_trace/receipts_and_backedges.rs.
//
// Cycle receipts, back-edges and callback rejection.
#include <gtest/gtest.h>

#include <future>
#include <thread>

#include "tx_cold_cycle_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::cold_cycle;
using namespace std::chrono_literals;

TEST(TxColdCycleReceiptsAndBackedges, ColdCycleOwnedDependencyTrace) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_CYCLE_ENDPOINT", false));
    DataType ty = register_u8_type("GENERIC_CYCLE_VALUE", ep, ReliableMode::Ordered, 16);
    Fixture f = Fixture::make("cold_cycle", {{0, 1}, {1, 2}, {2, 3}, {3, 1}}, false, ty, ep);
    for (size_t i = 0; i < f.routers.size(); ++i) {
        std::cerr << "IDENTITY node=" << i << " sender=" << f.routers[i]->sender().view()
                  << " hash=" << Router::sender_hash(f.routers[i]->sender().view()) << "\n";
    }
    ASSERT_FALSE(f.rejected->load(std::memory_order_relaxed));
    f.publish(1, 1);
    f.pump(100, 1);
    f.audit(100, "first physical round");
    f.pump(101, 1);
    f.audit(101, "second physical round");
    f.pump(102, 398);
    f.audit(499, "400ms later");
    f.snapshots("diagnostic");
    EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(std::all_of(f.routers.begin(), f.routers.end(),
                            [&](const auto& r) { return r->cached_managed_variable(ty).has_value(); }));
    EXPECT_TRUE(f.all_settled());
    EXPECT_EQ(f.errors, 0u);
}

TEST(TxColdCycleReceiptsAndBackedges, CycleMissingLeafIsOwedByItsSegmentProxyNotTheRoot) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}, {2, 4}});
    f.link(2, 4).blocked->store(true, std::memory_order_relaxed);
    f.publish(1, 1);
    const uint64_t id = owner_id(f);
    f.pump(100, 500);
    // Each segment proxy acknowledges once it accepted the write; the
    // missing leaf is router 2's own delivery, never a root completion.
    EXPECT_FALSE(f.owes(0, id));
    EXPECT_TRUE(f.owes(2, id));
    EXPECT_FALSE(f.routers[4]->cached_managed_variable(f.ty).has_value());
}

TEST(TxColdCycleReceiptsAndBackedges, CycleCallbackRejectionCannotCloseBackedge) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}});
    std::weak_ptr<Router> weak = f.routers[1];
    const DataType ty = f.ty;
    unwrap(f.routers[1]->on_network_variable_update(f.ty, [weak, ty](const Packet&) -> Result<void> {
        (void)weak.lock()->invalidate_network_variable_cache(ty);
        return Err(TelemetryError::Io("local refused"));
    }));
    f.publish(1, 1);
    const uint64_t id = owner_id(f);
    f.pump(100, 1);
    {
        auto st = f.routers[1]->state.lock();
        const auto& route = st->reliable_return_routes.at(id);
        EXPECT_FALSE(route.local_admission_completed);
        EXPECT_FALSE(route.delivery_completed);
    }
    EXPECT_EQ(ack_count(f, 1, id), 0u);
    EXPECT_TRUE(f.owes(0, id));
    f.pump(101, 400);
    EXPECT_GT(f.errors, 0u);
    EXPECT_FALSE(any_ack_from(f, 1, id)) << "a refused callback must never emit a completion receipt";
}

TEST(TxColdCycleReceiptsAndBackedges, CycleEdgeReceiptRefusalDuplicatesAndParentAreBounded) {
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
    const RouterSideId parent = f.routers[1]->state.lock()->reliable_return_routes.at(id).side;
    size_t limit;
    {
        auto st = f.routers[1]->state.lock();
        limit = st->memory.max_queue_budget;
        st->memory.max_queue_budget = 0;
    }
    EXPECT_TRUE(f.routers[1]->rx_packed_from_side(body, held.side).is_err());
    EXPECT_EQ(ack_count(f, 1, id), 0u);
    f.routers[1]->state.lock()->memory.max_queue_budget = limit;
    for (int i = 0; i < 32; ++i) unwrap(f.routers[1]->rx_packed_from_side(body, held.side));
    EXPECT_EQ(ack_count(f, 1, id), 1u);
    std::vector<uint8_t> first;
    {
        auto it = std::find_if(f.frames.begin(), f.frames.end(), [&](const auto& fr) {
            return std::get<0>(fr) == 0 && std::get<1>(fr) == 1 && envelope_is(std::get<2>(fr), f.ty);
        });
        ASSERT_NE(it, f.frames.end());
        first = std::get<2>(*it);
    }
    for (int i = 0; i < 32; ++i) unwrap(f.routers[1]->rx_packed_from_side(first, parent));
    // The parent's segment receipt went out on acceptance; its retries are
    // answered again, once per queue (the edge receipt plus one parent).
    EXPECT_EQ(ack_count(f, 1, id), 2u);
    {
        auto st = f.routers[1]->state.lock();
        const auto& route = st->reliable_return_routes.at(id);
        EXPECT_EQ(route.side, parent);
        EXPECT_TRUE(route.delivery_completed);
        // Router 2 acknowledged as a segment proxy; router 3's receipt is
        // behind the held back edge.
        std::vector<uint64_t> keys;
        for (const auto& [k, v] : st->end_to_end_reliable_tx.at(id)->pending_destinations) keys.push_back(k);
        EXPECT_EQ(keys, std::vector<uint64_t>{Router::sender_hash(f.routers[3]->sender().view())});
    }
    auto busy = f.link(1, 3).blocked;
    busy->store(true, std::memory_order_relaxed);
    f.links.push_back(held);
    f.pump(101, 10);
    // The root holds router 1's segment receipt.
    EXPECT_FALSE(f.owes(0, id));
    EXPECT_EQ(ack_count(f, 1, id), 1u) << "physical refusal must retain exactly one edge receipt";
    const uint64_t due = 100 + config::runtime_reliable_retransmit_ms();
    f.clock->store(due, std::memory_order_relaxed);
    const std::vector<uint8_t> echo = body;
    const RouterSideId src = f.link(3, 1).side;
    for (int i = 0; i < 32; ++i) unwrap(f.routers[1]->rx_packed_from_side(echo, src));
    EXPECT_EQ(ack_count(f, 1, id), 1u) << "a due duplicate cannot stack behind a physically refused receipt";
    busy->store(false, std::memory_order_relaxed);
    f.pump(due + 1, 499 - due);
    EXPECT_TRUE(f.all_settled());
}

TEST(TxColdCycleReceiptsAndBackedges, CycleReversedArrivalOrderStillCompletesWithin500ms) {
    for (bool reverse : {true, false}) {
        Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}});
        if (reverse) {
            std::reverse(f.links.begin(), f.links.end());
        } else {
            std::rotate(f.links.begin(), f.links.begin() + 3, f.links.end());
        }
        f.publish(1, 1);
        f.pump(100, 500);
        EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u) << "reverse=" << reverse;
        EXPECT_EQ(f.errors, 0u) << "reverse=" << reverse;
        EXPECT_TRUE(f.all_settled()) << "reverse=" << reverse;
    }
}

TEST(TxColdCycleReceiptsAndBackedges, CycleNormalEndpointRejectionNeverAcknowledges) {
    DataType ty;
    DataEndpoint ep;
    {
        Fixture seed = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}});
        ty = seed.ty;
        ep = seed.ep;
    }
    Fixture f =
        Fixture::new_with_endpoint_failure("endpoint_refused", {{0, 1}, {1, 2}, {2, 3}, {3, 1}}, false, ty, ep, true);
    f.publish(1, 1);
    const uint64_t id = owner_id(f);
    f.pump(100, 1);
    EXPECT_FALSE(f.routers[1]->state.lock()->reliable_return_routes.at(id).local_admission_completed);
    f.pump(101, 400);
    EXPECT_GT(f.errors, 0u);
    EXPECT_FALSE(any_ack_from(f, 1, id));
}

TEST(TxColdCycleReceiptsAndBackedges, CycleDisabledNonparentEgressDoesNotConsumeReceipt) {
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
    const RouterSideId parent = f.routers[1]->state.lock()->reliable_return_routes.at(id).side;
    unwrap(f.routers[1]->set_side_egress_enabled(held.side, false));
    unwrap(f.routers[1]->rx_packed_from_side(body, held.side));
    {
        auto st = f.routers[1]->state.lock();
        const auto& route = st->reliable_return_routes.at(id);
        EXPECT_EQ(route.side, parent);
        // Completed toward the parent on acceptance (the segment receipt),
        // not by the refused non-parent edge.
        EXPECT_TRUE(route.delivery_completed);
    }
    unwrap(f.routers[1]->set_side_egress_enabled(held.side, true));
    unwrap(f.routers[1]->rx_packed_from_side(body, held.side));
    EXPECT_EQ(ack_count(f, 1, id), 1u);
    f.links.push_back(held);
    f.pump(101, 399);
    EXPECT_TRUE(f.all_settled());
}

TEST(TxColdCycleReceiptsAndBackedges, CycleConcurrentUncommittedNvCallbackIsNotAcceptance) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}});
    std::shared_ptr<Router> node = f.routers[1];
    const DataType ty = f.ty;
    std::weak_ptr<Router> weak = node;
    auto entered = std::make_shared<Signal>();
    auto release = std::make_shared<Signal>();
    auto first_call = std::make_shared<std::atomic<bool>>(true);
    unwrap(node->on_network_variable_update(ty, [=](const Packet&) -> Result<void> {
        if (first_call->exchange(false, std::memory_order_relaxed)) {
            entered->send();
            release->recv();
            (void)weak.lock()->invalidate_network_variable_cache(ty);
            return Err(TelemetryError::Io("held validation rejected"));
        }
        return Ok();
    }));
    Packet packet = make_packet(ty, f.ep, "writer", 99, one_byte(1), 41);
    const uint64_t id = packet.packet_id();
    const uint64_t target = Router::sender_hash(node->sender().view());
    RouterItem data = unwrap(f.routers[0]->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)),
                                                                        std::span<const uint64_t>(&target, 1)));
    const std::vector<uint8_t> wire = item_wire(data);
    const RouterSideId parent = f.link(0, 1).side;
    const RouterSideId alternate = f.link(3, 1).side;
    std::shared_ptr<Router> worker = node;
    const std::vector<uint8_t> first_wire = wire;
    auto join = std::async(std::launch::async, [worker, first_wire, parent] {
        return worker->rx_packed_from_side(first_wire, parent);
    });
    ASSERT_TRUE(entered->recv_timeout(2s));
    Result<void> duplicate = node->rx_packed_from_side(wire, alternate);
    bool accepted;
    {
        auto st = node->state.lock();
        auto it = st->reliable_return_routes.find(id);
        accepted = it != st->reliable_return_routes.end() && it->second.local_admission_completed;
    }
    DataEndpoint stop_ep = unwrap(config::register_endpoint("GENERIC_CYCLE_STOP_ENDPOINT", false));
    DataType stop_ty = register_u8_type("GENERIC_CYCLE_STOP", stop_ep, ReliableMode::Ordered, 200);
    unwrap(node->enable_network_variable(stop_ty, NetworkVariablePermissions::READ_ONLY));
    auto stop_count = std::make_shared<std::atomic<uint64_t>>(0);
    unwrap(node->on_network_variable_update(stop_ty, [stop_count](const Packet&) -> Result<void> {
        stop_count->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    }));
    Packet stop = make_packet(stop_ty, stop_ep, "writer", 99, one_byte(1), 42);
    std::shared_ptr<Router> stop_node = node;
    auto stop_join = std::async(std::launch::async, [stop_node, stop, parent] {
        return stop_node->rx_from_side(stop, parent);
    });
    const bool stop_done = stop_join.wait_for(2s) == std::future_status::ready;
    // Fill beyond the return-route cap while the callback is held: its admission
    // row is pinned, all unrelated fixture leases retire immediately.
    const uint64_t token = node->state.lock()->reliable_return_routes.at(id).local_admission_token;
    for (size_t extra = 1; extra < config::runtime_reliable_max_return_routes() + 17; ++extra) {
        ASSERT_TRUE(note_reliable_return_route(*node, parent, id + static_cast<uint64_t>(extra)));
    }
    {
        auto st = node->state.lock();
        EXPECT_EQ(st->reliable_return_routes.at(id).local_admission_token, token);
        EXPECT_LE(st->reliable_return_routes.size(), config::runtime_reliable_max_return_routes());
    }
    release->send();
    EXPECT_TRUE(join.get().is_err());
    Result<void> stop_result = stop_join.get();
    EXPECT_TRUE(stop_done);
    EXPECT_TRUE(stop_result.is_ok());
    EXPECT_EQ(stop_count->load(std::memory_order_relaxed), 1u);
    std::cerr << "concurrent duplicate_result=" << (duplicate.is_ok() ? "Ok" : duplicate.error().to_string())
              << " accepted_while_callback_pending=" << accepted << "\n";
    EXPECT_FALSE(accepted) << "a pending/rejected required callback cannot be certified by a duplicate cache hit";
}

TEST(TxColdCycleReceiptsAndBackedges, CycleMultipleBackedgesKeepAllOwnerDeadline) {
    for (bool reverse : {false, true}) {
        Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}, {1, 4}, {4, 5}, {5, 1}});
        if (reverse) std::reverse(f.links.begin(), f.links.end());
        f.publish(1, 1);
        f.pump(100, 500);
        EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u) << "reverse=" << reverse;
        EXPECT_EQ(f.errors, 0u) << "reverse=" << reverse;
        EXPECT_TRUE(f.all_settled()) << "reverse=" << reverse;
    }
}

}  // namespace
