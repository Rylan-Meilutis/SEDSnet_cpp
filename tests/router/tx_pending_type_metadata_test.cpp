// Port of upstream src/tests/pending_type_metadata.rs.
#include "tx_support.hpp"

#include <map>
#include <tuple>
#include <vector>

#include "discovery.hpp"
#include "router/reliable_state.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;
using router::PENDING_TYPE_METADATA_BYTES;
using router::RouterItem;
using router::RouterSideId;
using router::RouterTxItem;

struct Retained {
    std::shared_ptr<Router> router;
    DataType ty;
    DataType unrelated;
    uint64_t id;
};

Retained retained(bool send_stop) {
    const DataEndpoint ep = config::register_endpoint("PENDING_TYPE_LEAF", false).value();
    const DataType bulk = config::register_data_type_with_description(
                              "PENDING_TYPE_BULK", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                              std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 16)
                              .value();
    const DataType stop = config::register_data_type_with_description(
                              "PENDING_TYPE_STOP", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                              std::span<const DataEndpoint>(&ep, 1), ReliableMode::Unordered, 200)
                              .value();
    const DataType ty = send_stop ? stop : bulk;
    const DataType unrelated = send_stop ? bulk : stop;
    auto router = Router::make(RouterConfig::make({}).with_sender("host"));
    const RouterSideId side = router->add_side_packed("busy-bulk", [ty](std::span<const uint8_t> wire) -> Result<void> {
        auto frame = wire_format::peek_frame_info(wire);
        if (frame.is_ok() && frame.value().envelope.ty == ty) return Err(TelemetryError::Io("test busy"));
        return Ok();
    });
    EXPECT_TRUE(router
                    ->rx_from_side(discovery::build_discovery_announce("leaf", 123, std::span<const DataEndpoint>(&ep, 1)).value(),
                                   side)
                    .is_ok());
    EXPECT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    const Packet packet = Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "host", 100, 77,
                                                 bytes_of(std::vector<uint8_t>(1024, 0x53)))
                              .value();
    const uint64_t id = packet.packet_id();
    EXPECT_TRUE(router->tx_packed_queue(wire_format::pack_packet(packet)).is_ok());
    EXPECT_FALSE(router->has_pending_reliable_tx_type(unrelated)) << "initial typed queue is exact";
    (void)router->process_all_queues_with_timeout(0);
    {
        auto state = router->state.lock();
        EXPECT_TRUE(state->transmit_queue.is_empty());
        EXPECT_EQ(state->end_to_end_reliable_tx.size(), 1u);
        auto it = state->end_to_end_reliable_tx.find(id);
        if (it == state->end_to_end_reliable_tx.end()) std::abort();
        const auto& owner = *it->second;
        EXPECT_TRUE(owner.data.is_packed());
        std::vector<uint64_t> keys;
        for (const auto& [k, _] : owner.pending_destinations) keys.push_back(k);
        EXPECT_EQ(keys, std::vector<uint64_t>{Router::sender_hash("leaf")});
    }
    return {router, ty, unrelated, id};
}

TEST(TxPendingTypeMetadata, RetainedPackedOwnerHasExactLogicalTypeWithoutMaterialization) {
    const auto [router, ty, stop, id] = retained(false);
    (void)id;
    EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
    EXPECT_FALSE(router->has_pending_reliable_tx_type(stop)) << "known unrelated Packed E2E owner must not masquerade as Stop";
}

TEST(TxPendingTypeMetadata, CachedE2eReplayUnknownMetadataAndActiveGuardRemainConservative) {
    const auto [router, ty, stop, id] = retained(false);
    ASSERT_TRUE(router->tx_queue_item_for_retry(RouterTxItem::EndToEndReplay{id}, true).is_ok());
    EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
    EXPECT_FALSE(router->has_pending_reliable_tx_type(stop));
    router->state.lock()->end_to_end_reliable_tx.at(id)->pending_type = 0;
    EXPECT_TRUE(router->has_pending_reliable_tx_type(stop)) << "unknown owner metadata fails closed even with a replay marker";
    const auto fallback = router->export_reliable_pending_stats();
    ASSERT_EQ(fallback.size(), 1u);
    EXPECT_EQ(std::make_pair(fallback[0].packet_id, fallback[0].data_type), std::make_pair(id, ty));
    router->state.lock()->end_to_end_reliable_tx.at(id)->pending_type = ty.as_u32();
    router->active_queued_tx.fetch_add(1, std::memory_order_acq_rel);
    EXPECT_TRUE(router->has_pending_reliable_tx_type(stop)) << "conservative in-progress dispatch contract unchanged";
    router->active_queued_tx.fetch_sub(1, std::memory_order_acq_rel);
    EXPECT_FALSE(router->has_pending_reliable_tx_type(stop));
}

TEST(TxPendingTypeMetadata, CachedTypeNativeRecordGrowthIsFullyCharged) {
    // Not ported: the first assertion compares Rust `size_of` of the record
    // before and after the cached type (`after <= before +
    // PENDING_TYPE_METADATA_BYTES`), a Rust layout fact; the accounting it
    // backs is checked below.
    const auto [router, ty, stop, id] = retained(false);
    (void)ty;
    (void)stop;
    auto state = router->state.lock();
    const size_t charged = state->protected_metadata_bytes_used();
    auto it = state->end_to_end_reliable_tx.find(id);
    ASSERT_NE(it, state->end_to_end_reliable_tx.end());
    auto owned = std::move(it->second);
    state->end_to_end_reliable_tx.erase(it);
    const size_t released = charged - state->protected_metadata_bytes_used();
    EXPECT_EQ(released, PENDING_TYPE_METADATA_BYTES + static_cast<size_t>(owned->completion_epoch != 0) * sizeof(uint64_t));
    state->end_to_end_reliable_tx.insert_or_assign(id, std::move(owned));
}

TEST(TxPendingTypeMetadata, RetainedPackedStopOwnerIsNotHidden) {
    const auto [router, stop, other, id] = retained(true);
    EXPECT_TRUE(router->has_pending_reliable_tx_type(stop));
    EXPECT_FALSE(router->has_pending_reliable_tx_type(other));
    EXPECT_EQ(router->state.lock()->end_to_end_reliable_tx.at(id)->pending_type, stop.as_u32());
}

TEST(TxPendingTypeMetadata, IncrementalCacheBudgetIsReservedTransactionallyAndReleasedOnReceipt) {
    const auto [router, ty, unused, id] = retained(false);
    (void)unused;
    RouterItem data;
    OrdMap<uint64_t, RouterSideId> destinations;
    RouterSideId side = 0;
    size_t original_budget = 0;
    {
        auto state = router->state.lock();
        auto it = state->end_to_end_reliable_tx.find(id);
        ASSERT_NE(it, state->end_to_end_reliable_tx.end());
        auto owner = std::move(it->second);
        state->end_to_end_reliable_tx.erase(it);
        side = owner->pending_destinations.begin()->second;
        original_budget = state->memory.max_queue_budget;
        data = std::move(owner->data);
        destinations = std::move(owner->pending_destinations);
    }
    size_t before = 0;
    {
        auto state = router->state.lock();
        const size_t used = state->shared_queue_bytes_used();
        state->memory.max_queue_budget = used + PENDING_TYPE_METADATA_BYTES - 1;
        before = state->protected_metadata_bytes_used();
    }
    EXPECT_TRUE(router->register_end_to_end_reliable_tx(data, destinations).is_err());
    {
        auto state = router->state.lock();
        EXPECT_TRUE(state->end_to_end_reliable_tx.empty());
        EXPECT_TRUE(state->transmit_queue.is_empty());
        EXPECT_EQ(state->protected_metadata_bytes_used(), before);
    }
    router->state.lock()->memory.max_queue_budget += 1;
    {
        auto accepted = router->register_end_to_end_reliable_tx(data, destinations);
        ASSERT_TRUE(accepted.is_ok());
        EXPECT_TRUE(accepted.value());
    }
    const size_t accepted = router->state.lock()->protected_metadata_bytes_used();
    EXPECT_EQ(accepted - before, PENDING_TYPE_METADATA_BYTES);
    EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
    router->state.lock()->memory.max_queue_budget = original_budget;
    const uint64_t owner = Router::sender_hash("leaf");
    uint8_t id_le[8];
    for (int i = 0; i < 8; ++i) id_le[i] = static_cast<uint8_t>(id >> (8 * i));
    const Packet ack = Packet::new_with_wire_contract(
                           DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_ref(), "leaf", 101, 78,
                           sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(id_le, 8)), std::nullopt,
                           sedsnet::SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(&owner, 1)))
                           .value();
    ASSERT_TRUE(router->rx_from_side(ack, side).is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    auto state = router->state.lock();
    EXPECT_TRUE(state->end_to_end_reliable_tx.empty());
    EXPECT_TRUE(state->transmit_queue.is_empty());
    EXPECT_EQ(accepted - state->protected_metadata_bytes_used(), PENDING_TYPE_METADATA_BYTES);
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
