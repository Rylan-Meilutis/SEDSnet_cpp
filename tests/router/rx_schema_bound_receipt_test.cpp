// Port of upstream src/tests/schema_bound_receipt_tests.rs (router/bound_control.rs:
// schema-bound network control receipts, their reserved owner and retirement).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "router.hpp"
#include "../unit/test_support.hpp"

namespace sedsnet::router {
namespace {

/// `Arc<Mutex<Vec<Vec<u8>>>>`.
struct WireLog {
    std::mutex mu;
    std::vector<std::vector<uint8_t>> frames;

    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return frames;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        frames.clear();
    }
};
using Wire = std::shared_ptr<WireLog>;

std::pair<RouterSideId, Wire> captured_side(const Router& node, std::string_view name) {
    auto wire = std::make_shared<WireLog>();
    auto out = wire;
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = false;
    const RouterSideId side = node.add_side_packed_with_options(
        name,
        [out](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lock(out->mu);
            out->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        opts);
    return {side, wire};
}

struct Source {
    std::shared_ptr<Router> node;
    RouterSideId side = 0;
    Wire wire;
};

Source source(std::string_view name) {
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender(name),
                                       make_fn_clock([]() -> uint64_t { return 1000; }));
    auto [side, wire] = captured_side(*node, "receiver");
    node->clear_queues();
    wire->clear();
    return Source{node, side, wire};
}

struct Receiver {
    std::shared_ptr<Router> node;
    RouterSideId side = 0;
    Wire wire;
    std::shared_ptr<std::atomic<uint64_t>> now;
};

Receiver receiver() {
    test::ensure_common_test_schema();
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto clock = now;
    auto node = Router::new_with_clock(RouterConfig().with_sender("BOUND_RECEIVER"),
                                       make_fn_clock([clock]() { return clock->load(); }));
    auto [side, wire] = captured_side(*node, "shared");
    const DataEndpoint discovery_ep = DataEndpoint::DISCOVERY;
    for (const char* sender : {"SCHEMA_A", "SCHEMA_B"}) {
        auto announce =
            discovery::build_discovery_announce(sender, 1000, std::span<const DataEndpoint>(&discovery_ep, 1));
        EXPECT_TRUE(announce.is_ok());
        EXPECT_TRUE(node->rx_from_side(*announce, side).is_ok());
    }
    {
        auto st = node->state.lock();
        EXPECT_TRUE(node->side_has_multiple_announcers_locked(*st, side, 1000));
    }
    node->clear_queues();
    wire->clear();
    return Receiver{node, side, wire, now};
}

/// `Router::send_reliable_to_side` (`#[cfg(test)]` upstream).
Result<void> send_reliable_to_side(const Router& node, RouterSideId side, RouterItem data, bool relayed) {
    SEDS_TRY_ASSIGN(SideTxAdmission admission, node.admit_side_tx(side));
    bool admitted = false;
    return node.send_reliable_to_admitted_side_with_service(admission, std::move(data), relayed, admitted,
                                                            EgressService{});
}

struct Sent {
    uint64_t id = 0;
    std::vector<uint8_t> bytes;
    uint32_t seq = 0;
};

Sent send_schema(const Router& node, RouterSideId side, const Wire& out, uint64_t stamp) {
    auto packet = discovery::build_discovery_schema(node.sender_arc().view(), stamp);
    EXPECT_TRUE(packet.is_ok());
    const uint64_t id = packet->packet_id();
    EXPECT_TRUE(send_reliable_to_side(node, side, RouterItem::from_packet(*packet), false).is_ok());
    std::vector<uint8_t> bytes;
    for (const auto& wire : out->snapshot()) {
        auto wire_id = wire_format::packet_id_from_wire(wire);
        if (wire_id.is_ok() && *wire_id == id) {
            bytes = wire;
            break;
        }
    }
    EXPECT_FALSE(bytes.empty());
    auto info = wire_format::peek_frame_info(bytes);
    EXPECT_TRUE(info.is_ok() && info->reliable.has_value());
    return Sent{id, bytes, info->reliable->seq};
}

std::vector<uint8_t> ack(const Wire& out, uint64_t id) {
    uint8_t id_le[8];
    for (int i = 0; i < 8; ++i) id_le[i] = static_cast<uint8_t>(id >> (8 * i));
    for (const auto& wire : out->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        if (p.is_ok() && p->data_type() == DataType::RELIABLE_ACK && p->payload().size() == 8 &&
            std::memcmp(p->payload().data(), id_le, 8) == 0 && p->wire_target_senders().size() == 2) {
            return wire;
        }
    }
    ADD_FAILURE() << "actual bound receipt";
    return {};
}

std::vector<uint32_t> pending(const Router& node, RouterSideId side) {
    auto st = node.state.lock();
    std::vector<uint32_t> out;
    auto it = st->reliable_tx.find(Router::reliable_key(side, DataType::DISCOVERY_SCHEMA));
    if (it != st->reliable_tx.end()) {
        for (const auto& [seq, row] : it->second.sent) {
            (void)row;
            out.push_back(seq);
        }
    }
    return out;
}

RouterTxHandlerFn binding(const Router& node, RouterSideId side) {
    auto st = node.state.lock();
    auto entry = Router::side_ref(*st, side);
    EXPECT_TRUE(entry.is_ok());
    return (*entry)->tx_handler;
}

RouterItem owned_ack(const Router& node, uint64_t id, std::string_view publisher) {
    auto item = node.build_end_to_end_ack_data(id, Router::sender_hash(publisher));
    EXPECT_TRUE(item.is_ok());
    return std::move(item).value();
}

TEST(RxSchemaBoundReceipt, TwoIndependentPublishersSameSeqCannotRetireEachOther) {
    auto r = receiver();
    auto a = source("SCHEMA_A");
    auto b = source("SCHEMA_B");
    const Sent as = send_schema(*a.node, a.side, a.wire, 1001);
    const Sent bs = send_schema(*b.node, b.side, b.wire, 1001);
    EXPECT_EQ(as.seq, 1u);
    EXPECT_EQ(bs.seq, 1u);
    EXPECT_NE(as.id, bs.id);
    ASSERT_TRUE(r.node->rx_packed_from_side(as.bytes, r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    const auto first = ack(r.wire, as.id);
    ASSERT_TRUE(a.node->rx_packed_from_side(first, a.side).is_ok());
    ASSERT_TRUE(b.node->rx_packed_from_side(first, b.side).is_ok());
    EXPECT_TRUE(pending(*a.node, a.side).empty());
    EXPECT_EQ(pending(*b.node, b.side), std::vector<uint32_t>{1});
    ASSERT_TRUE(b.node->rx_packed_from_side(first, b.side).is_ok());
    EXPECT_EQ(pending(*b.node, b.side), std::vector<uint32_t>{1});
    ASSERT_TRUE(r.node->rx_packed_from_side(bs.bytes, r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    ASSERT_TRUE(b.node->rx_packed_from_side(ack(r.wire, bs.id), b.side).is_ok());
    EXPECT_TRUE(pending(*b.node, b.side).empty());
}

TEST(RxSchemaBoundReceipt, InvalidSchemaKeepsOneReservedOwnerAndLaterGoodRetrySucceeds) {
    auto r = receiver();
    const DataEndpoint discovery_ep = DataEndpoint::DISCOVERY;
    const uint8_t garbage[3] = {255, 7, 0};
    auto malformed_pkt =
        Packet::make(DataType::DISCOVERY_SCHEMA, std::span<const DataEndpoint>(&discovery_ep, 1), "SCHEMA_A", 1001,
                     sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(garbage, 3)));
    ASSERT_TRUE(malformed_pkt.is_ok());
    const auto malformed = wire_format::pack_packet_with_reliable(*malformed_pkt, wire_format::ReliableHeader{0, 1, 0});
    EXPECT_TRUE(r.node->rx_packed_from_side(malformed.span(), r.side).is_err());
    uint64_t token = 0;
    size_t count = 0;
    {
        auto state = r.node->state.lock();
        const ReliableRxState& row = state->reliable_rx.at(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA));
        EXPECT_EQ(row.control_mode, ControlRxMode::Reserved);
        token = row.control_token;
        count = state->reliable_rx.size();
    }
    for (const auto& wire : r.wire->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        EXPECT_TRUE(p.is_err() || p->wire_target_senders().size() != 2);
    }
    EXPECT_TRUE(r.node->rx_packed_from_side(malformed.span(), r.side).is_err());
    EXPECT_EQ(r.node->state.lock()->local_admission_sequence, token);
    auto s = source("SCHEMA_A");
    const Sent good = send_schema(*s.node, s.side, s.wire, 1002);
    ASSERT_TRUE(r.node->rx_packed_from_side(good.bytes, r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    (void)ack(r.wire, good.id);
    EXPECT_TRUE(r.node->rx_packed_from_side(malformed.span(), r.side).is_err());
    auto state = r.node->state.lock();
    const ReliableRxState& row = state->reliable_rx.at(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA));
    EXPECT_EQ(row.control_mode, ControlRxMode::BoundReceipt);
    EXPECT_EQ(row.control_token, token);
    EXPECT_EQ(state->reliable_rx.size(), count);
}

TEST(RxSchemaBoundReceipt, SharedToSingleIsStickyAndRemoveSideDestroysTheOwner) {
    auto r = receiver();
    auto s = source("SCHEMA_A");
    const Sent first = send_schema(*s.node, s.side, s.wire, 1001);
    ASSERT_TRUE(r.node->rx_packed_from_side(first.bytes, r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    ASSERT_TRUE(s.node->rx_packed_from_side(ack(r.wire, first.id), s.side).is_ok());
    uint32_t expected = 0;
    uint64_t token = 0;
    {
        auto st = r.node->state.lock();
        const ReliableRxState& row = st->reliable_rx.at(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA));
        expected = row.expected_seq;
        token = row.control_token;
    }
    r.now->store(1000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1);
    const DataEndpoint discovery_ep = DataEndpoint::DISCOVERY;
    auto announce =
        discovery::build_discovery_announce("SCHEMA_A", r.now->load(), std::span<const DataEndpoint>(&discovery_ep, 1));
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(r.node->rx_from_side(*announce, r.side).is_ok());
    {
        auto st = r.node->state.lock();
        EXPECT_FALSE(r.node->side_has_multiple_announcers_locked(*st, r.side, r.now->load()));
    }
    const Sent second = send_schema(*s.node, s.side, s.wire, 1002);
    EXPECT_EQ(second.seq, 2u);
    ASSERT_TRUE(r.node->rx_packed_from_side(second.bytes, r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    ASSERT_TRUE(s.node->rx_packed_from_side(ack(r.wire, second.id), s.side).is_ok());
    EXPECT_TRUE(pending(*s.node, s.side).empty());
    {
        auto st = r.node->state.lock();
        const ReliableRxState& row = st->reliable_rx.at(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA));
        EXPECT_EQ(row.expected_seq, expected);
        EXPECT_EQ(row.control_token, token);
        EXPECT_EQ(row.control_mode, ControlRxMode::BoundReceipt);
    }
    ASSERT_TRUE(r.node->remove_side(r.side).is_ok());
    EXPECT_EQ(r.node->state.lock()->reliable_rx.count(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA)), 0u);
    auto [new_side, unused] = captured_side(*r.node, "replacement");
    (void)unused;
    EXPECT_EQ(new_side, r.side);
    EXPECT_EQ(r.node->state.lock()->reliable_rx.count(Router::reliable_key(new_side, DataType::DISCOVERY_SCHEMA)), 0u);
}

TEST(RxSchemaBoundReceipt, ValidMaxSequenceDoesNotBecomeAModeSentinel) {
    auto r = receiver();
    auto packet = discovery::build_discovery_schema("SCHEMA_A", 1003);
    ASSERT_TRUE(packet.is_ok());
    const uint64_t id = packet->packet_id();
    const auto wire = wire_format::pack_packet_with_reliable(*packet, wire_format::ReliableHeader{0, UINT32_MAX, 0});
    ASSERT_TRUE(r.node->rx_packed_from_side(wire.span(), r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    (void)ack(r.wire, id);
    auto state = r.node->state.lock();
    const ReliableRxState& row = state->reliable_rx.at(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA));
    EXPECT_EQ(row.expected_seq, 1u) << "bound protocol never rebases numeric hop window";
    EXPECT_EQ(row.control_mode, ControlRxMode::BoundReceipt);
    EXPECT_EQ(static_cast<uint32_t>(UINT32_MAX + 1u), 0u) << "zero is an ordinary numeric wrap, not a mode tag";
}

TEST(RxSchemaBoundReceipt, ColdLogicalAdmissionRefusalNeverOwnsAReceipt) {
    auto r = receiver();
    size_t original_budget = 0;
    {
        auto state = r.node->state.lock();
        original_budget = state->memory.max_queue_budget;
        state->memory.max_queue_budget = state->shared_queue_bytes_used();
    }
    const RouterTxHandlerFn owner = binding(*r.node, r.side);
    const uint64_t token = r.node->state.lock()->local_admission_sequence;
    EXPECT_TRUE(r.node->reserve_bound_control_mode(r.side, DataType::DISCOVERY_SCHEMA, owner).is_err());
    EXPECT_EQ(r.node->state.lock()->reliable_rx.count(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA)), 0u);
    EXPECT_EQ(r.node->state.lock()->local_admission_sequence, token);
    EXPECT_TRUE(r.wire->snapshot().empty());
    r.node->state.lock()->memory.max_queue_budget = original_budget;
    EXPECT_TRUE(r.node->reserve_bound_control_mode(r.side, DataType::DISCOVERY_SCHEMA, owner).is_ok());
}

TEST(RxSchemaBoundReceipt, OldReservedOwnerCannotCommitAfterRealSideRemoveReadd) {
    auto r = receiver();
    const RouterTxHandlerFn old_binding = binding(*r.node, r.side);
    auto old_token = r.node->reserve_bound_control_mode(r.side, DataType::DISCOVERY_SCHEMA, old_binding);
    ASSERT_TRUE(old_token.is_ok());
    auto packet = discovery::build_discovery_schema("SCHEMA_A", 1003);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(r.node->learn_discovery_packet(*packet, r.side, false).is_ok());
    RouterItem receipt = owned_ack(*r.node, packet->packet_id(), "SCHEMA_A");
    auto priority = Router::router_item_priority(receipt);
    ASSERT_TRUE(priority.is_ok());
    ASSERT_TRUE(r.node->remove_side(r.side).is_ok());
    auto [new_side, new_out] = captured_side(*r.node, "new actual side");
    EXPECT_EQ(new_side, r.side);
    const RouterTxHandlerFn new_binding = binding(*r.node, new_side);
    auto new_token = r.node->reserve_bound_control_mode(new_side, DataType::DISCOVERY_SCHEMA, new_binding);
    ASSERT_TRUE(new_token.is_ok());
    EXPECT_GT(*new_token, *old_token);
    EXPECT_TRUE(r.node
                    ->commit_bound_control_receipt(r.side, DataType::DISCOVERY_SCHEMA, *old_token, old_binding,
                                                   std::move(receipt), *priority)
                    .is_err());
    auto st = r.node->state.lock();
    const ReliableRxState& row = st->reliable_rx.at(Router::reliable_key(r.side, DataType::DISCOVERY_SCHEMA));
    EXPECT_EQ(row.control_token, *new_token);
    EXPECT_EQ(row.control_mode, ControlRxMode::Reserved);
    EXPECT_TRUE(r.wire->snapshot().empty());
    EXPECT_TRUE(new_out->snapshot().empty());
}

TEST(RxSchemaBoundReceipt, ExistingRxRowLayoutAndLogicalChargeAreMeasured) {
    // Upstream also prints the Rust layout (`SCHEMA_RX_LAYOUT`); the sizes it
    // pins are rust_size::RELIABLE_RX_STATE / CONTROL_RX_MODE here.
    auto r = receiver();
    const RouterTxHandlerFn owner = binding(*r.node, r.side);
    const size_t before = r.node->state.lock()->reliable_rx_buffered_bytes();
    ASSERT_TRUE(r.node->reserve_bound_control_mode(r.side, DataType::DISCOVERY_SCHEMA, owner).is_ok());
    const size_t after = r.node->state.lock()->reliable_rx_buffered_bytes();
    EXPECT_GE(after, before + CONTROL_RX_ROW_LOGICAL_BYTES + CONTROL_RX_TAG_LOGICAL_BYTES);
}

TEST(RxSchemaBoundReceipt, ReliableSchemaLostDataAndReceiptKeepExactOriginalUntilRetirement) {
    auto r = receiver();
    auto clock = r.now;
    auto now = clock;
    auto sender = Router::new_with_clock(RouterConfig::make({}).with_sender("SCHEMA_A"),
                                         make_fn_clock([now]() { return now->load(); }));
    auto [ss, sent] = captured_side(*sender, "shared receiver");
    sender->clear_queues();
    sent->clear();
    const Sent first = send_schema(*sender, ss, sent, 1001);
    EXPECT_EQ(first.seq, 1u);
    auto attempts_of = [&](uint64_t id) {
        std::vector<std::vector<uint8_t>> attempts;
        for (const auto& wire : sent->snapshot()) {
            auto wire_id = wire_format::packet_id_from_wire(wire);
            if (wire_id.is_ok() && *wire_id == id) attempts.push_back(wire);
        }
        return attempts;
    };
    // Drop first DATA; the actual default reliable side must retry the same owner.
    clock->fetch_add(config::RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    auto attempts = attempts_of(first.id);
    EXPECT_GE(attempts.size(), 2u);
    for (const auto& wire : attempts) {
        auto p = wire_format::unpack_packet(wire);
        ASSERT_TRUE(p.is_ok());
        EXPECT_EQ(p->timestamp(), 1001u);
    }
    ASSERT_TRUE(r.node->rx_packed_from_side(attempts.back(), r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    (void)ack(r.wire, first.id);  // lost receipt
    EXPECT_EQ(pending(*sender, ss), std::vector<uint32_t>{1});
    clock->fetch_add(config::RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    ASSERT_TRUE(r.node->rx_packed_from_side(first.bytes, r.side).is_ok());
    ASSERT_TRUE(r.node->process_all_queues().is_ok());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(r.wire, first.id), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss).empty());
    attempts = attempts_of(first.id);
    EXPECT_GE(attempts.size(), 3u);
    for (const auto& wire : attempts) {
        auto p = wire_format::unpack_packet(wire);
        ASSERT_TRUE(p.is_ok());
        EXPECT_EQ(p->timestamp(), 1001u);
        auto info = wire_format::peek_frame_info(wire);
        ASSERT_TRUE(info.is_ok() && info->reliable.has_value());
        EXPECT_EQ(info->reliable->seq, 1u);
    }
}

}  // namespace
}  // namespace sedsnet::router
