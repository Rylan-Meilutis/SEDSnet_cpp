// Port of upstream src/tests/replay_ownership_relay.rs: relay hop replay
// markers never pin the retained frame's queued flag (a
// relay_legacy_contracts.rs submodule, gated on `std`).
#include <gtest/gtest.h>

#include <cstdint>
#include <tuple>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::Router;
using router::RouterQueueKind;

/// `hop_node`.
std::tuple<std::unique_ptr<Relay>, RelaySideId, DataType> hop_node() {
    ensure_common_test_schema();
    auto node = std::make_unique<Relay>(router::make_fn_clock([] { return uint64_t{1000}; }));
    RelaySideOptions opts{};
    opts.reliable_enabled = true;
    const auto side =
        node->add_side_packed_with_options("CAN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);
    node->clear_queues();
    const DataType ty = DataType::named("GPS_DATA");
    const float values[] = {1.0f, 2.0f, 3.0f};
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    auto packet = Packet::from_f32_slice(ty, values, eps, 1);
    if (packet.is_err()) std::abort();
    if (send_reliable_to_side(*node, side, RouterItem::from_packet(std::move(packet).value()), true).is_err()) {
        std::abort();
    }
    EXPECT_TRUE(node->core.state.lock()->reliable_tx.at(Router::reliable_key(side, ty)).sent.contains(1));
    return {std::move(node), side, ty};
}

/// `assert_replay_marker`.
void assert_replay_marker(const Relay& node, RelaySideId side, DataType ty) {
    auto state = node.core.state.lock();
    ASSERT_EQ(state->transmit_queue.len(), 1u);
    const auto& marker = state->transmit_queue.iter()[0];
    const auto* replay = std::get_if<RouterTxItem::ReliableReplay>(&marker.item.v);
    ASSERT_NE(replay, nullptr);
    const auto& sent = state->reliable_tx.at(Router::reliable_key(side, ty)).sent.at(1);
    EXPECT_TRUE(replay->dst == side && replay->ty == ty && replay->seq == 1 && replay->bytes == sent.bytes);
    EXPECT_TRUE(sent.queued);
}

bool sent_queued(const Relay& node, RelaySideId side, DataType ty) {
    return node.core.state.lock()->reliable_tx.at(Router::reliable_key(side, ty)).sent.at(1).queued;
}

}  // namespace

TEST(RelayReplayOwnership, RefusedRelayHopReplayDoesNotPinQueuedFlag) {
    auto [node, side, ty] = hop_node();
    node->core.state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(1, 1, 1.0);
    EXPECT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_err());
    EXPECT_FALSE(sent_queued(*node, side, ty));
    node->core.state.lock()->transmit_queue = BoundedDeque<TxQueued>::make(4096, 512, 1.25);
    ASSERT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_ok());
    assert_replay_marker(*node, side, ty);
}

TEST(RelayReplayOwnership, EvictedRelayHopReplayDoesNotPinQueuedFlag) {
    auto [node, side, ty] = hop_node();
    ASSERT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_ok());
    {
        auto state = node->core.state.lock();
        EXPECT_TRUE(state->pop_shared_queue_item(RouterQueueKind::Transmit));
        EXPECT_FALSE(state->reliable_tx.at(Router::reliable_key(side, ty)).sent.at(1).queued);
        EXPECT_TRUE(state->reliable_tx.at(Router::reliable_key(side, ty)).sent.contains(1));
    }
    ASSERT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_ok());
    assert_replay_marker(*node, side, ty);
}

TEST(RelayReplayOwnership, ClearingRelayReplaysReleasesReservationsWithoutLosingRetainedDelivery) {
    for (bool all : {false, true}) {
        auto [node, side, ty] = hop_node();
        ASSERT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_ok());
        if (all) {
            node->clear_queues();
        } else {
            node->clear_tx_queue();
        }
        EXPECT_TRUE(node->core.state.lock()->transmit_queue.is_empty());
        EXPECT_FALSE(sent_queued(*node, side, ty));
        ASSERT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_ok());
        assert_replay_marker(*node, side, ty);
    }
}

TEST(RelayReplayOwnership, DisabledRelayEgressDoesNotPinARemovedRetryMarker) {
    auto [node, side, ty] = hop_node();
    ASSERT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_ok());
    ASSERT_TRUE(node->set_side_egress_enabled(side, false).is_ok());
    EXPECT_FALSE(sent_queued(*node, side, ty));
    ASSERT_TRUE(node->set_side_egress_enabled(side, true).is_ok());
    ASSERT_TRUE(node->core.queue_reliable_retransmit(side, ty, 1, true).is_ok());
    assert_replay_marker(*node, side, ty);
}

#endif  // SEDSNET_FEATURE_STD
