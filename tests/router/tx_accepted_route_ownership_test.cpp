// Port of src/tests/accepted_route_ownership.rs.
#include "tx_support.hpp"

#include <array>

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;
using router::QueuedDelivery;
using router::RouterItem;
using router::RouterTxItem;

TEST(TxAcceptedRouteOwnership, GenericRetryAtHighUptimeStartsItsOwnDeferralClock) {
    sedsnet::test::ensure_common_test_schema();
    auto ep = config::register_endpoint("GENERIC_RETRY_REMOTE", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type_with_description(
        "GENERIC_RETRY_ORDERED", "", MessageElement::Static(2, MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::Ordered, 255);
    ASSERT_TRUE(ty.is_ok());
    auto now = std::make_shared<std::atomic<uint64_t>>(123'456'789);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("VB"), fn_clock([now] { return now->load(); }));
    node->clear_queues();
    auto packet = Packet::make(ty.value(), eps, "VB", 1, bytes_of({0, 0}));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(node->tx_queue_item_for_retry(RouterTxItem(RouterTxItem::Broadcast{RouterItem::from_packet(packet.value())}),
                                              true)
                    .is_ok());
    now->fetch_add(1);
    ASSERT_TRUE(node->process_tx_queue().is_ok());
    auto st = node->state.lock();
    ASSERT_FALSE(st->transmit_queue.is_empty());
    const router::TxQueued& retry = *st->transmit_queue.get(0);
    EXPECT_EQ(retry.delivery_state, QueuedDelivery::DeferredOrdered);
    EXPECT_EQ(retry.deferred_since_ms, 123'456'790u);
}

// Upstream checks `size_of::<TxQueued>()` of the Rust layout; the port
// carries those measured sizes as `rust_size::*`.
TEST(TxAcceptedRouteOwnership, QueueMetadataGrowthRespectsTargetAlignment) {
    namespace rs = router::rust_size;
    const size_t alignment = 8;
    // Freeze the intended field budget independently of Rust's tuple ordering.
    const size_t metadata_bytes = 24;
    const size_t expected = (rs::ROUTER_TX_ITEM + metadata_bytes + alignment - 1) / alignment * alignment;
    EXPECT_EQ(rs::TX_QUEUED, expected);
    // Not ported: the legacy-tuple comparisons (`size_of::<(RouterTxItem, bool,
    // u8, u64)>()` and friends) need Rust layouts the port does not record.
}

TEST(TxAcceptedRouteOwnership, AdditiveSchemaPriorityMergeKeepsAcceptedOrderedBand) {
    sedsnet::test::ensure_common_test_schema();
    auto ep = config::register_endpoint("PRIORITY_MERGE_REMOTE", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto registered = config::register_data_type_with_description(
        "PRIORITY_MERGE_ORDERED", "", MessageElement::Static(44, MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::Ordered, 20);
    ASSERT_TRUE(registered.is_ok());
    const DataType ty = registered.value();
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("SOURCE"), fn_clock([] { return uint64_t{1000}; }));
    node->clear_queues();
    std::array<uint8_t, 44> zeros{};
    ASSERT_TRUE(node->log_queue<uint8_t>(ty, std::span<const uint8_t>(zeros)).is_ok());
    config::OwnedRuntimeSchemaSnapshot snapshot = config::export_schema();
    snapshot.endpoints.clear();
    std::erase_if(snapshot.types, [&](const config::OwnedDataTypeDefinition& definition) { return definition.id != ty; });
    ASSERT_EQ(snapshot.types.size(), 1u);
    snapshot.types[0].priority = 200;
    (void)config::merge_owned_schema_snapshot(std::move(snapshot));
    EXPECT_EQ(message_priority(ty), 200);
    std::array<uint8_t, 44> ones;
    ones.fill(1);
    ASSERT_TRUE(node->log_queue<uint8_t>(ty, std::span<const uint8_t>(ones)).is_ok());
    {
        auto st = node->state.lock();
        std::vector<const router::TxQueued*> packets;
        for (const router::TxQueued& item : st->transmit_queue.iter()) {
            if (item.accepted_type == ty.as_u32()) packets.push_back(&item);
        }
        ASSERT_EQ(packets.size(), 2u);
        EXPECT_EQ(packets[0]->priority, 20);
        EXPECT_EQ(packets[1]->priority, 20);
        auto first_byte = [](const router::TxQueued* q) -> int {
            const auto* b = q->item.as_broadcast();
            if (b == nullptr || b->data.as_packet() == nullptr) return -1;
            return b->data.as_packet()->payload()[0];
        };
        EXPECT_EQ(first_byte(packets[0]), 0);
        EXPECT_EQ(first_byte(packets[1]), 1);
    }
    node->clear_tx_queue();
    std::array<uint8_t, 44> twos;
    twos.fill(2);
    ASSERT_TRUE(node->log_queue<uint8_t>(ty, std::span<const uint8_t>(twos)).is_ok());
    auto st = node->state.lock();
    const router::TxQueued* found = nullptr;
    for (const router::TxQueued& item : st->transmit_queue.iter()) {
        if (item.accepted_type == ty.as_u32()) {
            found = &item;
            break;
        }
    }
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->priority, 200);
}

}  // namespace
