// Port of upstream src/tests/replay_ownership_router.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <tuple>

#include "config.hpp"
#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

std::unique_ptr<Clock> fixed_1000() { return make_fn_clock([] { return uint64_t{1000}; }); }

/// Upstream's `#[cfg(test)] Router::process_end_to_end_reliable_timeouts`.
Result<void> e2e_timeouts(const Router& node) {
    uint64_t now = node.clock->now_ms();
    return node.process_end_to_end_reliable_timeouts_at(now, node.retry_write_progress());
}

Packet gps(uint64_t ts) {
    const float v[3] = {1.0f, 2.0f, 3.0f};
    DataEndpoint radio = DataEndpoint::named("RADIO");
    auto p = Packet::from_f32_slice(DataType::named("GPS_DATA"), v, std::span<const DataEndpoint>(&radio, 1), ts);
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

Packet contract_packet() {
    DataEndpoint radio = DataEndpoint::named("RADIO");
    const uint64_t targets[1] = {1};
    auto p = Packet::new_with_wire_contract(DataType::named("GPS_DATA"), std::span<const DataEndpoint>(&radio, 1),
                                            "publisher", 1, 1, filled(12, 0), std::nullopt,
                                            SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(targets, 1)));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

Packet ack_packet(uint64_t ts) {
    auto p = Packet::make(DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_ref(), "E2EACK:peer",
                          ts, filled(8, 0));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

std::tuple<std::shared_ptr<Router>, RouterSideId, DataType> hop_node() {
    sedsnet::test::ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}), fixed_1000());
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    RouterSideId side = node->add_side_packed_with_options("CAN", [](std::span<const uint8_t>) { return Ok(); }, opts);
    node->clear_queues();
    DataType ty = DataType::named("GPS_DATA");
    EXPECT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(gps(1)), false).is_ok());
    {
        auto st = node->state.lock();
        EXPECT_EQ(st->reliable_tx.at(Router::reliable_key(side, ty)).sent.count(1), 1u);
    }
    return {node, side, ty};
}

std::pair<std::shared_ptr<Router>, uint64_t> end_to_end_node() {
    sedsnet::test::ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}), fixed_1000());
    node->clear_queues();
    Packet packet = contract_packet();
    uint64_t id = packet.packet_id();
    std::map<uint64_t, RouterSideId> dests{{1, 0}};
    EXPECT_TRUE(node->register_end_to_end_reliable_tx(RouterItem::from_packet(std::move(packet)), dests).is_ok());
    return {node, id};
}

bool hop_queued(const Router& node, RouterSideId side, DataType ty) {
    auto st = node.state.lock();
    return st->reliable_tx.at(Router::reliable_key(side, ty)).sent.at(1).queued;
}

TEST(ReliableReplayOwnershipRouter, RefusedRouterHopReplayDoesNotPinQueuedFlag) {
    auto [node, side, ty] = hop_node();
    node->state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(1, 1, 1.0);
    EXPECT_TRUE(node->queue_reliable_retransmit(side, ty, 1, true).is_err());
    EXPECT_FALSE(hop_queued(*node, side, ty)) << "a refused retry owns no queue entry and must remain eligible for retry";
    node->state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(4096, 512, 1.25);
    ASSERT_TRUE(node->queue_reliable_retransmit(side, ty, 1, true).is_ok());
    EXPECT_EQ(node->state.lock()->transmit_queue.len(), 1u);
}

TEST(ReliableReplayOwnershipRouter, EvictedRouterHopReplayDoesNotPinQueuedFlag) {
    auto [node, side, ty] = hop_node();
    ASSERT_TRUE(node->queue_reliable_retransmit(side, ty, 1, true).is_ok());
    {
        auto st = node->state.lock();
        EXPECT_TRUE(st->pop_shared_queue_item(RouterQueueKind::Transmit));
        const ReliableTxState& tx = st->reliable_tx.at(Router::reliable_key(side, ty));
        EXPECT_FALSE(tx.sent.at(1).queued)
            << "shared-budget eviction must release the retry marker, not its retained payload";
        EXPECT_EQ(tx.sent.count(1), 1u);
    }
    ASSERT_TRUE(node->queue_reliable_retransmit(side, ty, 1, true).is_ok());
    EXPECT_EQ(node->state.lock()->transmit_queue.len(), 1u);
}

TEST(ReliableReplayOwnershipRouter, EvictedEndToEndReplayDoesNotPinQueuedFlag) {
    auto [node, id] = end_to_end_node();
    ASSERT_TRUE(node->queue_end_to_end_reliable_retransmit(id).is_ok());
    {
        auto st = node->state.lock();
        EXPECT_TRUE(st->pop_shared_queue_item(RouterQueueKind::Transmit));
        EXPECT_FALSE(st->end_to_end_reliable_tx.at(id)->queued)
            << "retained delivery must recover after its control marker was evicted";
    }
    ASSERT_TRUE(node->queue_end_to_end_reliable_retransmit(id).is_ok());
    EXPECT_EQ(node->state.lock()->transmit_queue.len(), 1u);
}

TEST(ReliableReplayOwnershipRouter, RingSlotEvictionReleasesEndToEndReplayMarker) {
    auto [node, id] = end_to_end_node();
    node->state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(512, 1, 1.0);
    ASSERT_TRUE(node->queue_end_to_end_reliable_retransmit(id).is_ok());
    auto st = node->state.lock();
    TxQueued q;
    q.disposable = TX_DISPOSABLE;
    q.item = RouterTxItem::ToSide{std::nullopt, 0, RouterItem::from_packet(ack_packet(1))};
    q.ignore_local = true;
    q.priority = 255;
    q.delivery_state = QueuedDelivery::Untracked;
    ASSERT_TRUE(st->push_transmit(std::move(q)).is_ok());
    EXPECT_FALSE(st->end_to_end_reliable_tx.at(id)->queued)
        << "fixed ring capacity may evict a replay even when the shared byte budget has room";
}

TEST(ReliableReplayOwnershipRouter, EvictedTimerMarkerDoesNotSpendRetryBudgetOnEveryPoll) {
    auto [node, id] = end_to_end_node();
    node->state.lock()->end_to_end_reliable_tx.at(id)->last_send_ms = 0;
    ASSERT_TRUE(node->queue_end_to_end_reliable_retransmit(id).is_ok());
    for (int i = 0; i < 32; ++i) {
        (void)node->state.lock()->pop_shared_queue_item(RouterQueueKind::Transmit);
        ASSERT_TRUE(e2e_timeouts(*node).is_ok());
    }
    auto st = node->state.lock();
    ASSERT_EQ(st->end_to_end_reliable_tx.count(id), 1u) << "queue eviction is not repeated wire delivery failure";
    EXPECT_EQ(st->end_to_end_reliable_tx.at(id)->retries, 0u)
        << "a successful marker reservation starts one retry interval even if subsequently evicted";
}

TEST(ReliableReplayOwnershipRouter, ClearingRouterReplaysReleasesReservationsWithoutLosingRetainedDelivery) {
    for (bool all : {false, true}) {
        auto [node, id] = end_to_end_node();
        ASSERT_TRUE(node->queue_end_to_end_reliable_retransmit(id).is_ok());
        if (all) {
            node->clear_queues();
        } else {
            node->clear_tx_queue();
        }
        EXPECT_TRUE(node->state.lock()->transmit_queue.is_empty());
        EXPECT_FALSE(node->state.lock()->end_to_end_reliable_tx.at(id)->queued);
        ASSERT_TRUE(node->queue_end_to_end_reliable_retransmit(id).is_ok());
        EXPECT_EQ(node->state.lock()->transmit_queue.len(), 1u);
    }
}

TEST(ReliableReplayOwnershipRouter, DisabledRouterEgressDoesNotPinARemovedRetryMarker) {
    auto [node, side, ty] = hop_node();
    ASSERT_TRUE(node->queue_reliable_retransmit(side, ty, 1, true).is_ok());
    ASSERT_TRUE(node->set_side_egress_enabled(side, false).is_ok());
    EXPECT_FALSE(hop_queued(*node, side, ty));
    ASSERT_TRUE(node->set_side_egress_enabled(side, true).is_ok());
    ASSERT_TRUE(node->queue_reliable_retransmit(side, ty, 1, true).is_ok());
    EXPECT_EQ(node->state.lock()->transmit_queue.len(), 1u);
}

bool queued_with_id(const RouterInner& st, uint64_t id, bool broadcast_only) {
    for (const TxQueued& q : st.transmit_queue.iter()) {
        const RouterItem* d = broadcast_only ? (q.item.as_broadcast() ? &q.item.as_broadcast()->data : nullptr)
                                             : q.item.data();
        if (d != nullptr && Router::get_hash(*d) == id) return true;
    }
    return false;
}

TEST(ReliableReplayOwnershipRouter, AcceptedOriginalContractSurvivesControlEvictionBeforeFirstDispatch) {
    sedsnet::test::ensure_common_test_schema();
    for (bool packed : {false, true}) {
        auto node = Router::new_with_clock(RouterConfig::make({}), fixed_1000());
        node->clear_queues();
        node->state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(512, 1, 1.0);
        Packet packet = contract_packet();
        uint64_t id = packet.packet_id();
        if (packed) {
            ASSERT_TRUE(node->tx_packed_queue(wire_format::pack_packet(packet)).is_ok());
        } else {
            ASSERT_TRUE(node->tx_queue(std::move(packet)).is_ok());
        }
        // A control may be backpressured if the only slot owns reliable data.
        (void)node->tx_queue_item_with_priority(
            RouterTxItem::ToSide{std::nullopt, 0, RouterItem::from_packet(ack_packet(1))}, true, 255);
        auto st = node->state.lock();
        EXPECT_TRUE(queued_with_id(st.get(), id, false) || st->end_to_end_reliable_tx.count(id) != 0)
            << "accepted original must remain owned until delivery; packed=" << packed;
    }
}

TEST(ReliableReplayOwnershipRouter, ControlAdmissionReclaimsBestEffortBeforeAnAcceptedReliableOriginal) {
    (void)config::try_get_message_meta(DataType::TELEMETRY_ERROR);
    sedsnet::test::ensure_common_test_schema();
    // Upstream's first schema query above runs the cfg(test)
    // `seed_test_schema` (telemetry_config.test.json), which is what declares
    // BAROMETER_DATA. The C++ library has no implicit test seeding, so register
    // that one declared type the way upstream's
    // router_runtime_memory_budget_caps_queued_state does when it is missing.
    if (!DataType::try_named("BAROMETER_DATA")) {
        auto fixture = config::schema_snapshot_from_json_str(test::read_file(test::root_path("telemetry_config.test.json")));
        ASSERT_TRUE(fixture.is_ok());
        auto barometer = std::find_if(fixture->types.begin(), fixture->types.end(),
                                      [](const auto& ty) { return ty.name == "BAROMETER_DATA"; });
        ASSERT_NE(barometer, fixture->types.end());
        ASSERT_TRUE(config::register_data_type_with_description(barometer->name, barometer->description,
                                                                barometer->element, barometer->endpoints,
                                                                barometer->reliable, barometer->priority)
                        .is_ok());
    }
    for (bool packed : {false, true}) {
        auto node = Router::new_with_clock(RouterConfig::make({}), fixed_1000());
        node->clear_queues();
        node->state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(1024, 2 * rust_size::TX_QUEUED, 1.0);
        Packet original = contract_packet();
        uint64_t id = original.packet_id();
        if (packed) {
            ASSERT_TRUE(node->tx_packed_queue(wire_format::pack_packet(original)).is_ok());
        } else {
            ASSERT_TRUE(node->tx_queue(std::move(original)).is_ok());
        }
        const float v[3] = {1.0f, 2.0f, 3.0f};
        DataEndpoint radio = DataEndpoint::named("RADIO");
        auto disposable = Packet::from_f32_slice(DataType::named("BAROMETER_DATA"), v,
                                                 std::span<const DataEndpoint>(&radio, 1), 2);
        ASSERT_TRUE(disposable.is_ok());
        // Place disposable work ahead of the reliable original, so choosing the
        // queue tail would discard the only owner of accepted data.
        ASSERT_TRUE(node->tx_queue_item_with_priority(
                            RouterTxItem::Broadcast{RouterItem::from_packet(std::move(disposable).value())}, true, 200)
                        .is_ok());
        ASSERT_TRUE(node->tx_queue_item_with_priority(
                            RouterTxItem::ToSide{std::nullopt, 0, RouterItem::from_packet(ack_packet(3))}, true, 255)
                        .is_ok());
        auto st = node->state.lock();
        EXPECT_EQ(st->transmit_queue.len(), 2u);
        EXPECT_TRUE(queued_with_id(st.get(), id, true));
    }
}

TEST(ReliableReplayOwnershipRouter, SharedBudgetBackpressuresInsteadOfDiscardingTheOnlyReliableOwner) {
    sedsnet::test::ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}), fixed_1000());
    node->clear_queues();
    Packet original = gps(1);
    uint64_t id = original.packet_id();
    ASSERT_TRUE(node->tx_queue(std::move(original)).is_ok());
    auto st = node->state.lock();
    st->memory.max_queue_budget = st->shared_queue_bytes_used();
    EXPECT_TRUE(st->make_shared_queue_room(1, 255, nullptr).is_err());
    ASSERT_EQ(st->transmit_queue.len(), 1u);
    const TxQueued* head = st->transmit_queue.get(0);
    ASSERT_NE(head->item.as_broadcast(), nullptr);
    EXPECT_EQ(Router::get_hash(head->item.as_broadcast()->data), id);
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

}  // namespace
