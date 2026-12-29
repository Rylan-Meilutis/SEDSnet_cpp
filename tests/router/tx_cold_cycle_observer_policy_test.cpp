// Port of upstream src/tests/router_cold_cycle_trace/observer_policy.rs.
//
// Observer ingress/egress policy changes during callbacks.
#include <gtest/gtest.h>

#include <future>
#include <thread>

#include "tx_cold_cycle_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::cold_cycle;
using namespace std::chrono_literals;

void observer_pre_disabled_rx(bool packed) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_SILENT_OBSERVER_EP", false));
    DataType ty = register_u8_type("GENERIC_SILENT_OBSERVER_VALUE", ep, ReliableMode::Ordered, 16);
    std::shared_ptr<Router> node = Router::new_with_clock(RouterConfig{}.with_sender("silent-observer"),
                                                          make_fn_clock([] { return uint64_t{99}; }));
    unwrap(node->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY));
    auto calls = std::make_shared<std::atomic<uint64_t>>(0);
    unwrap(node->on_network_variable_update(ty, [calls](const Packet&) -> Result<void> {
        calls->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    }));
    Wire sent = new_wire();
    const RouterSideId side = node->add_side_packed("parent", [sent](std::span<const uint8_t> bytes) -> Result<void> {
        sent->push(bytes);
        return Ok();
    });
    unwrap(node->set_side_egress_enabled(side, false));
    Packet packet = make_packet(ty, ep, "observer-writer", 99, one_byte(7), 101);
    const uint64_t id = packet.packet_id();
    auto wire = wire_format::pack_packet(packet);
    for (int attempt = 0; attempt < 2; ++attempt) {
        Result<void> result = packed ? node->rx_packed_from_side(wire.span(), side) : node->rx_from_side(packet, side);
        std::cerr << "OBSERVER_PRE_DISABLED packed=" << packed << " attempt=" << attempt
                  << " result=" << (result.is_ok() ? "Ok" : result.error().to_string())
                  << " calls=" << calls->load(std::memory_order_relaxed) << "\n";
        EXPECT_TRUE(result.is_ok()) << "preconfigured receive-only policy is not RX cancellation";
        EXPECT_EQ(calls->load(std::memory_order_relaxed), 1u);
        auto cached = node->cached_managed_variable(ty);
        ASSERT_TRUE(cached.has_value());
        EXPECT_EQ(cached->packet_id(), id);
        unwrap(node->process_all_queues_with_timeout(0));
        auto state = node->state.lock();
        EXPECT_TRUE(state->transmit_queue.is_empty());
        EXPECT_TRUE(state->end_to_end_reliable_tx.empty()) << "observer must not republish";
        const auto& route = state->reliable_return_routes.at(id);
        EXPECT_FALSE(route.delivery_completed) << "silent observation is not aggregate receipt completion";
        EXPECT_EQ(route.local_admission_token, 0u);
        EXPECT_TRUE(sent->snapshot().empty()) << "observer must not transmit ACK or payload";
    }
}

TEST(TxColdCycleObserverPolicy, ObserverPreDisabledPacketAcceptsOnceWithoutReceipt) { observer_pre_disabled_rx(false); }

TEST(TxColdCycleObserverPolicy, ObserverPreDisabledPackedAcceptsOnceWithoutReceipt) { observer_pre_disabled_rx(true); }

TEST(TxColdCycleObserverPolicy, ObserverPreDisabledFrozenPublisherKeepsOwedOwner) {
    Fixture f = cycle_fixture({{0, 1}});
    const RouterSideId side = f.link(1, 0).side;
    unwrap(f.routers[1]->set_side_egress_enabled(side, false));
    for (const Link& link : f.links) link.wire->clear();
    f.publish(102, 7);
    const uint64_t id = owner_id(f);
    f.pump(100, 400);
    EXPECT_EQ(f.errors, 0u);
    EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(f.routers[1]->cached_managed_variable(f.ty).has_value());
    {
        auto state = f.routers[0]->state.lock();
        auto it = state->end_to_end_reliable_tx.find(id);
        ASSERT_NE(it, state->end_to_end_reliable_tx.end()) << "no receipt: publisher still owes observer";
        EXPECT_EQ(it->second->pending_destinations.size(), 1u);
    }
    EXPECT_EQ(ack_count(f, 1, id), 0u);
    EXPECT_FALSE(any_ack_from(f, 1, id));
    auto route = f.routers[1]->state.lock();
    EXPECT_FALSE(route->reliable_return_routes.at(id).delivery_completed);
}

void observer_held_egress_policy(uint8_t action) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_OBSERVER_HELD_EP", false));
    DataType ty = register_u8_type("GENERIC_OBSERVER_HELD_VALUE", ep, ReliableMode::Ordered, 16);
    auto entered = std::make_shared<Signal>();
    auto release = std::make_shared<Signal>();
    auto calls = std::make_shared<std::atomic<uint64_t>>(0);
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [calls, entered, release](const Packet&) -> Result<void> {
        calls->fetch_add(1, std::memory_order_relaxed);
        entered->send();
        release->recv();
        return Ok();
    }));
    std::shared_ptr<Router> node =
        Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("held-observer"),
                               make_fn_clock([] { return uint64_t{99}; }));
    Wire sent = new_wire();
    const RouterSideId side = node->add_side_packed("parent", [sent](std::span<const uint8_t> bytes) -> Result<void> {
        sent->push(bytes);
        return Ok();
    });
    if (action != 1) unwrap(node->set_side_egress_enabled(side, false));
    Packet packet = make_packet(ty, ep, "observer-writer", 99, one_byte(7), 103);
    const uint64_t id = packet.packet_id();
    const uint64_t self_hash = Router::sender_hash(node->sender().view());
    RouterItem data = unwrap(
        node->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)), std::span(&self_hash, 1)));
    const std::vector<uint8_t> wire = item_wire(data);
    std::shared_ptr<Router> worker = node;
    auto join = std::async(std::launch::async, [worker, wire, side] { return worker->rx_packed_from_side(wire, side); });
    ASSERT_TRUE(entered->recv_timeout(2s));
    switch (action) {
        case 0:
            unwrap(node->set_side_egress_enabled(side, false));
            unwrap(node->set_side_egress_enabled(side, false));
            break;
        case 1:
            unwrap(node->set_side_egress_enabled(side, false));
            unwrap(node->set_side_egress_enabled(side, false));
            EXPECT_TRUE(node->state.lock()->reliable_return_routes.at(id).admission_cancelled);
            break;
        case 2:
            unwrap(node->set_side_egress_enabled(side, true));
            break;
        default:
            std::abort();  // unreachable!()
    }
    release->send();
    Result<void> result = join.get();
    if (action == 1) {
        EXPECT_TRUE(result.is_err());
        unwrap(node->set_side_egress_enabled(side, true));
    } else {
        EXPECT_TRUE(result.is_ok()) << "unchanged false is not revocation; enable authorizes current egress: "
                                    << (result.is_ok() ? "Ok" : result.error().to_string());
    }
    // Draining after re-enable catches deferred stale receipts too.
    unwrap(node->dispatch_tx_queue_with_timeout(0));
    unwrap(node->process_rx_queue());
    unwrap(node->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(calls->load(std::memory_order_relaxed), 1u);
    const auto frames = sent->snapshot();
    const auto receipts = std::count_if(frames.begin(), frames.end(), [&](const auto& b) { return is_ack_for(b, id); });
    EXPECT_EQ(receipts, action == 2 ? 1 : 0);
    auto state = node->state.lock();
    if (action == 1) {
        EXPECT_EQ(state->reliable_return_routes.count(id), 0u);
    } else {
        EXPECT_EQ(state->reliable_return_routes.at(id).delivery_completed, action == 2);
    }
    EXPECT_TRUE(state->transmit_queue.is_empty());
}

TEST(TxColdCycleObserverPolicy, ObserverRepeatedFalseDuringCallbackIsNotCancellation) {
    observer_held_egress_policy(0);
}

TEST(TxColdCycleObserverPolicy, ObserverTrueToFalseStillCancelsAndNeverAcksAfterDrain) {
    observer_held_egress_policy(1);
}

TEST(TxColdCycleObserverPolicy, ObserverFalseToTrueDuringCallbackCanEmitLegitimateReceipt) {
    observer_held_egress_policy(2);
}

TEST(TxColdCycleObserverPolicy, ObserverRepeatedFalseIsNotBusyForUnchangedCommitPolicy) {
    std::shared_ptr<Router> node = Router::new_with_clock(RouterConfig{}.with_sender("observer-commit"),
                                                          make_fn_clock([] { return uint64_t{99}; }));
    const RouterSideId side =
        node->add_side_packed("parent", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    unwrap(node->set_side_egress_enabled(side, false));
    auto guard = unwrap(node->begin_reliable_local_admission(side, 104));
    ASSERT_TRUE(guard.has_value());
    unwrap(guard->begin_commit(true));
    EXPECT_TRUE(node->set_side_egress_enabled(side, false).is_ok());
    unwrap(guard->check());
    EXPECT_FALSE(node->state.lock()->reliable_return_routes.at(104).delivery_completed);
}

TEST(TxColdCycleObserverPolicy, ObserverEgressBadargInvalidSidePreservesPublicError) {
    std::shared_ptr<Router> node = Router::new_with_clock(RouterConfig{}.with_sender("invalid-side-control"),
                                                          make_fn_clock([] { return uint64_t{99}; }));
    for (bool enabled : {false, true}) {
        Result<void> result = node->set_side_egress_enabled(SIZE_MAX, enabled);
        EXPECT_TRUE(result.is_err() && result.error().kind() == TelemetryError::Kind::BadArg)
            << "invalid side enabled=" << enabled << " result=" << (result.is_ok() ? "Ok" : result.error().to_string());
    }
}

TEST(TxColdCycleObserverPolicy, ObserverEgressBadargRemovedSidePreservesPublicError) {
    std::shared_ptr<Router> node = Router::new_with_clock(RouterConfig{}.with_sender("removed-side-control"),
                                                          make_fn_clock([] { return uint64_t{99}; }));
    const RouterSideId side =
        node->add_side_packed("removed", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    unwrap(node->remove_side(side));
    for (bool enabled : {false, true}) {
        Result<void> result = node->set_side_egress_enabled(side, enabled);
        EXPECT_TRUE(result.is_err() && result.error().kind() == TelemetryError::Kind::BadArg)
            << "removed side enabled=" << enabled << " result=" << (result.is_ok() ? "Ok" : result.error().to_string());
    }
}

}  // namespace
