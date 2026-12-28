// Port of src/tests/toside_inspection_metadata.rs.
#include "tx_support.hpp"

#include <tuple>

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;
using router::QueuedDelivery;
using router::RouterInner;
using router::RouterItem;
using router::RouterTxItem;
using router::TxQueued;

std::tuple<DataEndpoint, DataType, DataType> schema() {
    const DataEndpoint ep = config::register_endpoint("TOSIDE_INSPECTION_METADATA", false).value();
    const DataEndpoint eps[] = {ep};
    const DataType bulk = config::register_data_type_with_description(
                              "TOSIDE_INSPECTION_BULK", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                              eps, ReliableMode::Ordered, 16)
                              .value();
    const DataType stop = config::register_data_type_with_description(
                              "TOSIDE_INSPECTION_STOP", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                              eps, ReliableMode::Unordered, 240)
                              .value();
    return {ep, bulk, stop};
}

/// Upstream `register_*` returns the existing id on a repeat registration.
const std::tuple<DataEndpoint, DataType, DataType>& schema_once() {
    static const auto s = schema();
    return s;
}

void queue(const Router& node, RouterItem data, uint32_t provided) {
    const auto dst = node.add_side_packed("held-for-inspection", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    ASSERT_TRUE(node.state.lock()
                    ->push_transmit(TxQueued{0, RouterTxItem(RouterTxItem::ToSide{std::nullopt, dst, std::move(data)}), true,
                                             16, QueuedDelivery::Untracked, provided, 0, 0})
                    .is_ok());
}

bool is_to_side(const TxQueued& q) { return q.item.as_to_side() != nullptr; }

TEST(TxTosideInspectionMetadata, TosideKnownBulkAndStopKeepUntrackedSemantics) {
    const auto& [ep, bulk, stop] = schema_once();
    for (DataType ty : {bulk, stop}) {
        auto node = Router::make(RouterConfig::make({}).with_sender("inspection-host"));
        const DataEndpoint eps[] = {ep};
        auto packet = Packet::make(ty, eps, "inspection-source", 1, bytes_of({1}));
        ASSERT_TRUE(packet.is_ok());
        queue(*node,
              RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet.value()))),
              0);
        EXPECT_EQ(node->has_pending_reliable_tx_type(stop), ty == stop);
        auto state = node->state.lock();
        const TxQueued* entry = nullptr;
        for (const TxQueued& q : state->transmit_queue.iter()) {
            if (is_to_side(q)) {
                entry = &q;
                break;
            }
        }
        ASSERT_NE(entry, nullptr);
        EXPECT_EQ(entry->accepted_type, ty.as_u32());
        EXPECT_EQ(entry->delivery_state, QueuedDelivery::Untracked);
        EXPECT_EQ(RouterInner::reliable_original_type(*entry), std::nullopt);
        EXPECT_EQ(RouterInner::ordered_original_type(*entry), std::nullopt);
        state->cancel_accepted_type(ty.as_u32());
        bool any = false;
        for (const TxQueued& q : state->transmit_queue.iter()) any = any || is_to_side(q);
        EXPECT_TRUE(any) << "cancel of app original must not cancel side work";
    }
}

TEST(TxTosideInspectionMetadata, TosideMalformedUnknownAndExplicitProvenanceStayConservative) {
    const auto& [ep, bulk, stop] = schema_once();
    (void)ep;
    for (const std::vector<uint8_t>& raw : {std::vector<uint8_t>{}, std::vector<uint8_t>{0, 0, 0x80}, std::vector<uint8_t>(32, 0xff)}) {
        auto node = Router::make(RouterConfig::make({}));
        queue(*node, RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(bytes_of(raw))), 0);
        EXPECT_TRUE(node->has_pending_reliable_tx_type(stop));
        EXPECT_TRUE(node->has_pending_reliable_tx_type(bulk));
    }
    auto node = Router::make(RouterConfig::make({}));
    queue(*node, RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(bytes_of(std::vector<uint8_t>{}))),
          stop.as_u32());
    EXPECT_TRUE(node->has_pending_reliable_tx_type(stop));
    EXPECT_FALSE(node->has_pending_reliable_tx_type(bulk));
    auto st = node->state.lock();
    for (const TxQueued& q : st->transmit_queue.iter()) {
        if (is_to_side(q)) EXPECT_EQ(q.accepted_type, stop.as_u32());
    }
}

// Not ported: toside_reuse_has_zero_layout_growth_extra_field_has_a_cost
// compares Rust struct layouts (`size_of` of a test-local struct and a tuple)
// that the port does not record; it asserts nothing about router behaviour.

}  // namespace
