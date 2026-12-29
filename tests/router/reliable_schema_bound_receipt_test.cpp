// Port of upstream src/tests/schema_bound_receipt_tests.rs: actual parser,
// transport history and finite owner boundary controls.
#include <gtest/gtest.h>

#include <mutex>
#include <tuple>
#include <vector>

#include "discovery.hpp"
#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

struct WireLog {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> g(m);
        return frames;
    }
    void clear() {
        std::lock_guard<std::mutex> g(m);
        frames.clear();
    }
    bool empty() {
        std::lock_guard<std::mutex> g(m);
        return frames.empty();
    }
};
using Wire = std::shared_ptr<WireLog>;

std::pair<RouterSideId, Wire> captured_side(const Router& node, std::string_view name) {
    auto wire = std::make_shared<WireLog>();
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = false;
    RouterSideId side = node.add_side_packed_with_options(
        name,
        [wire](std::span<const uint8_t> bytes) {
            std::lock_guard<std::mutex> g(wire->m);
            wire->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        opts);
    return {side, wire};
}

std::tuple<std::shared_ptr<Router>, RouterSideId, Wire> source(std::string_view name) {
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender(name),
                                       make_fn_clock([] { return uint64_t{1000}; }));
    auto [side, wire] = captured_side(*node, "receiver");
    node->clear_queues();
    wire->clear();
    return {node, side, wire};
}

DataEndpoint discovery_ep[1] = {DataEndpoint::DISCOVERY};

std::tuple<std::shared_ptr<Router>, RouterSideId, Wire, std::shared_ptr<std::atomic<uint64_t>>> receiver() {
    sedsnet::test::ensure_common_test_schema();
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto node = Router::new_with_clock(RouterConfig().with_sender("BOUND_RECEIVER"), manual_clock(now));
    auto [side, wire] = captured_side(*node, "shared");
    for (const char* sender : {"SCHEMA_A", "SCHEMA_B"}) {
        auto announce = discovery::build_discovery_announce(sender, 1000, discovery_ep);
        EXPECT_TRUE(announce.is_ok());
        EXPECT_TRUE(node->rx_from_side(announce.value(), side).is_ok());
    }
    {
        auto st = node->state.lock();
        EXPECT_TRUE(node->side_has_multiple_announcers_locked(st.get(), side, 1000));
    }
    node->clear_queues();
    wire->clear();
    return {node, side, wire, now};
}

std::tuple<uint64_t, std::vector<uint8_t>, uint32_t> send_schema(const Router& node, RouterSideId side, const Wire& out,
                                                                 uint64_t stamp) {
    auto packet = discovery::build_discovery_schema(node.sender_arc().view(), stamp);
    EXPECT_TRUE(packet.is_ok());
    uint64_t id = packet.value().packet_id();
    EXPECT_TRUE(send_reliable_to_side(node, side, RouterItem::from_packet(std::move(packet).value()), false).is_ok());
    std::vector<uint8_t> bytes;
    for (const auto& wire : out->snapshot()) {
        auto wid = wire_format::packet_id_from_wire(wire);
        if (wid.is_ok() && wid.value() == id) {
            bytes = wire;
            break;
        }
    }
    EXPECT_FALSE(bytes.empty());
    auto info = wire_format::peek_frame_info(bytes);
    uint32_t seq = info.is_ok() && info.value().reliable ? info.value().reliable->seq : 0;
    return {id, bytes, seq};
}

bool payload_is(std::span<const uint8_t> payload, uint64_t id) {
    if (payload.size() != 8) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (payload[i] != static_cast<uint8_t>(id >> (8 * i))) return false;
    }
    return true;
}

std::vector<uint8_t> ack(const Wire& out, uint64_t id) {
    for (const auto& wire : out->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        if (p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK && payload_is(p.value().payload(), id) &&
            p.value().wire_target_senders().size() == 2) {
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
        for (const auto& [seq, sent] : it->second.sent) out.push_back(seq);
    }
    return out;
}

RouterTxHandlerFn binding(const Router& node, RouterSideId side) {
    auto st = node.state.lock();
    auto side_ref = Router::side_ref(st.get(), side);
    EXPECT_TRUE(side_ref.is_ok());
    return side_ref.value()->tx_handler;
}

RouterItem owned_ack(const Router& node, uint64_t id, std::string_view publisher) {
    auto data = node.build_end_to_end_ack_data(id, Router::sender_hash(publisher));
    EXPECT_TRUE(data.is_ok());
    return std::move(data).value();
}

const ReliableRxState& rx_row(const RouterInner& st, RouterSideId side) {
    return st.reliable_rx.at(Router::reliable_key(side, DataType::DISCOVERY_SCHEMA));
}

TEST(ReliableSchemaBoundReceipt, TwoIndependentPublishersSameSeqCannotRetireEachOther) {
    auto [recv, rs, out, now] = receiver();
    auto [a, as_, ao] = source("SCHEMA_A");
    auto [b, bs, bo] = source("SCHEMA_B");
    auto [aid, awire, aseq] = send_schema(*a, as_, ao, 1001);
    auto [bid, bwire, bseq] = send_schema(*b, bs, bo, 1001);
    EXPECT_EQ(aseq, 1u);
    EXPECT_EQ(bseq, 1u);
    EXPECT_NE(aid, bid);
    ASSERT_TRUE(recv->rx_packed_from_side(awire, rs).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    std::vector<uint8_t> first = ack(out, aid);
    ASSERT_TRUE(a->rx_packed_from_side(first, as_).is_ok());
    ASSERT_TRUE(b->rx_packed_from_side(first, bs).is_ok());
    EXPECT_TRUE(pending(*a, as_).empty());
    EXPECT_EQ(pending(*b, bs), std::vector<uint32_t>{1});
    ASSERT_TRUE(b->rx_packed_from_side(first, bs).is_ok());
    EXPECT_EQ(pending(*b, bs), std::vector<uint32_t>{1});
    ASSERT_TRUE(recv->rx_packed_from_side(bwire, rs).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    ASSERT_TRUE(b->rx_packed_from_side(ack(out, bid), bs).is_ok());
    EXPECT_TRUE(pending(*b, bs).empty());
}

TEST(ReliableSchemaBoundReceipt, InvalidSchemaKeepsOneReservedOwnerAndLaterGoodRetrySucceeds) {
    auto [recv, side, out, now] = receiver();
    const uint8_t junk[3] = {255, 7, 0};
    auto malformed_pkt =
        Packet::make(DataType::DISCOVERY_SCHEMA, discovery_ep, "SCHEMA_A", 1001, bytes_of(junk));
    ASSERT_TRUE(malformed_pkt.is_ok());
    sedsnet::SharedSlice<uint8_t> malformed =
        wire_format::pack_packet_with_reliable(malformed_pkt.value(), wire_format::ReliableHeader{0, 1, 0});
    EXPECT_TRUE(recv->rx_packed_from_side(malformed.span(), side).is_err());
    uint64_t token;
    size_t count;
    {
        auto st = recv->state.lock();
        const ReliableRxState& row = rx_row(st.get(), side);
        EXPECT_EQ(row.control_mode, ControlRxMode::Reserved);
        token = row.control_token;
        count = st->reliable_rx.size();
    }
    for (const auto& wire : out->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        EXPECT_TRUE(p.is_err() || p.value().wire_target_senders().size() != 2);
    }
    EXPECT_TRUE(recv->rx_packed_from_side(malformed.span(), side).is_err());
    EXPECT_EQ(recv->state.lock()->local_admission_sequence, token);
    auto [src, ss, sw] = source("SCHEMA_A");
    auto [id, good, seq] = send_schema(*src, ss, sw, 1002);
    (void)seq;
    ASSERT_TRUE(recv->rx_packed_from_side(good, side).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    (void)ack(out, id);
    EXPECT_TRUE(recv->rx_packed_from_side(malformed.span(), side).is_err());
    auto st = recv->state.lock();
    const ReliableRxState& row = rx_row(st.get(), side);
    EXPECT_EQ(row.control_mode, ControlRxMode::BoundReceipt);
    EXPECT_EQ(row.control_token, token);
    EXPECT_EQ(st->reliable_rx.size(), count);
}

TEST(ReliableSchemaBoundReceipt, SharedToSingleIsStickyAndRemoveSideDestroysTheOwner) {
    auto [recv, rs, out, now] = receiver();
    auto [sender, ss, sw] = source("SCHEMA_A");
    auto [first, wire, s1] = send_schema(*sender, ss, sw, 1001);
    (void)s1;
    ASSERT_TRUE(recv->rx_packed_from_side(wire, rs).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(out, first), ss).is_ok());
    uint32_t expected;
    uint64_t token;
    {
        auto st = recv->state.lock();
        expected = rx_row(st.get(), rs).expected_seq;
        token = rx_row(st.get(), rs).control_token;
    }
    now->store(1000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1);
    auto announce = discovery::build_discovery_announce("SCHEMA_A", now->load(), discovery_ep);
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(recv->rx_from_side(announce.value(), rs).is_ok());
    {
        auto st = recv->state.lock();
        EXPECT_FALSE(recv->side_has_multiple_announcers_locked(st.get(), rs, now->load()));
    }
    auto [second, wire2, seq] = send_schema(*sender, ss, sw, 1002);
    EXPECT_EQ(seq, 2u);
    ASSERT_TRUE(recv->rx_packed_from_side(wire2, rs).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(out, second), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss).empty());
    {
        auto st = recv->state.lock();
        const ReliableRxState& row = rx_row(st.get(), rs);
        EXPECT_EQ(row.expected_seq, expected);
        EXPECT_EQ(row.control_token, token);
        EXPECT_EQ(row.control_mode, ControlRxMode::BoundReceipt);
    }
    ASSERT_TRUE(recv->remove_side(rs).is_ok());
    EXPECT_EQ(recv->state.lock()->reliable_rx.count(Router::reliable_key(rs, DataType::DISCOVERY_SCHEMA)), 0u);
    auto [new_side, new_wire] = captured_side(*recv, "replacement");
    (void)new_wire;
    EXPECT_EQ(new_side, rs);
    EXPECT_EQ(recv->state.lock()->reliable_rx.count(Router::reliable_key(new_side, DataType::DISCOVERY_SCHEMA)), 0u);
}

TEST(ReliableSchemaBoundReceipt, ValidMaxSequenceDoesNotBecomeAModeSentinel) {
    auto [recv, side, out, now] = receiver();
    auto packet = discovery::build_discovery_schema("SCHEMA_A", 1003);
    ASSERT_TRUE(packet.is_ok());
    uint64_t id = packet.value().packet_id();
    sedsnet::SharedSlice<uint8_t> wire =
        wire_format::pack_packet_with_reliable(packet.value(), wire_format::ReliableHeader{0, UINT32_MAX, 0});
    ASSERT_TRUE(recv->rx_packed_from_side(wire.span(), side).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    (void)ack(out, id);
    auto st = recv->state.lock();
    const ReliableRxState& row = rx_row(st.get(), side);
    EXPECT_EQ(row.expected_seq, 1u) << "bound protocol never rebases numeric hop window";
    EXPECT_EQ(row.control_mode, ControlRxMode::BoundReceipt);
    EXPECT_EQ(static_cast<uint32_t>(UINT32_MAX + 1u), 0u) << "zero is an ordinary numeric wrap, not a mode tag";
}

TEST(ReliableSchemaBoundReceipt, ColdLogicalAdmissionRefusalNeverOwnsAReceipt) {
    auto [recv, side, out, now] = receiver();
    size_t original_budget;
    {
        auto st = recv->state.lock();
        original_budget = st->memory.max_queue_budget;
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    RouterTxHandlerFn bind = binding(*recv, side);
    uint64_t token = recv->state.lock()->local_admission_sequence;
    EXPECT_TRUE(recv->reserve_bound_control_mode(side, DataType::DISCOVERY_SCHEMA, bind).is_err());
    EXPECT_EQ(recv->state.lock()->reliable_rx.count(Router::reliable_key(side, DataType::DISCOVERY_SCHEMA)), 0u);
    EXPECT_EQ(recv->state.lock()->local_admission_sequence, token);
    EXPECT_TRUE(out->empty());
    recv->state.lock()->memory.max_queue_budget = original_budget;
    EXPECT_TRUE(recv->reserve_bound_control_mode(side, DataType::DISCOVERY_SCHEMA, bind).is_ok());
}

TEST(ReliableSchemaBoundReceipt, OldReservedOwnerCannotCommitAfterRealSideRemoveReadd) {
    auto [recv, side, out, now] = receiver();
    RouterTxHandlerFn old_binding = binding(*recv, side);
    auto old_token = recv->reserve_bound_control_mode(side, DataType::DISCOVERY_SCHEMA, old_binding);
    ASSERT_TRUE(old_token.is_ok());
    auto packet = discovery::build_discovery_schema("SCHEMA_A", 1003);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(recv->learn_discovery_packet(packet.value(), side, false).is_ok());
    RouterItem ack_item = owned_ack(*recv, packet.value().packet_id(), "SCHEMA_A");
    auto priority = Router::router_item_priority(ack_item);
    ASSERT_TRUE(priority.is_ok());
    ASSERT_TRUE(recv->remove_side(side).is_ok());
    auto [new_side, new_out] = captured_side(*recv, "new actual side");
    EXPECT_EQ(new_side, side);
    RouterTxHandlerFn new_binding = binding(*recv, new_side);
    auto new_token = recv->reserve_bound_control_mode(new_side, DataType::DISCOVERY_SCHEMA, new_binding);
    ASSERT_TRUE(new_token.is_ok());
    EXPECT_GT(new_token.value(), old_token.value());
    EXPECT_TRUE(recv->commit_bound_control_receipt(side, DataType::DISCOVERY_SCHEMA, old_token.value(), old_binding,
                                                   std::move(ack_item), priority.value())
                    .is_err());
    auto st = recv->state.lock();
    const ReliableRxState& row = rx_row(st.get(), side);
    EXPECT_EQ(row.control_token, new_token.value());
    EXPECT_EQ(row.control_mode, ControlRxMode::Reserved);
    EXPECT_TRUE(out->empty());
    EXPECT_TRUE(new_out->empty());
}

TEST(ReliableSchemaBoundReceipt, ExistingRxRowLayoutAndLogicalChargeAreMeasured) {
    // Upstream also prints the Rust layout as JSON (diagnostic only; not ported).
    auto [recv, side, out, now] = receiver();
    RouterTxHandlerFn owner = binding(*recv, side);
    size_t before = recv->state.lock()->reliable_rx_buffered_bytes();
    ASSERT_TRUE(recv->reserve_bound_control_mode(side, DataType::DISCOVERY_SCHEMA, owner).is_ok());
    size_t after = recv->state.lock()->reliable_rx_buffered_bytes();
    EXPECT_GE(after, before + CONTROL_RX_ROW_LOGICAL_BYTES + CONTROL_RX_TAG_LOGICAL_BYTES);
}

TEST(ReliableSchemaBoundReceipt, ReliableSchemaLostDataAndReceiptKeepExactOriginalUntilRetirement) {
    const uint64_t retransmit = config::RELIABLE_RETRANSMIT_MS;
    auto [recv, rs, out, clock] = receiver();
    auto sender = Router::new_with_clock(RouterConfig::make({}).with_sender("SCHEMA_A"), manual_clock(clock));
    auto [ss, sent] = captured_side(*sender, "shared receiver");
    sender->clear_queues();
    sent->clear();
    auto [id, first, seq] = send_schema(*sender, ss, sent, 1001);
    EXPECT_EQ(seq, 1u);
    auto attempts_of = [&]() {
        std::vector<std::vector<uint8_t>> v;
        for (const auto& wire : sent->snapshot()) {
            auto wid = wire_format::packet_id_from_wire(wire);
            if (wid.is_ok() && wid.value() == id) v.push_back(wire);
        }
        return v;
    };
    auto timestamp_of = [](const std::vector<uint8_t>& wire) {
        auto p = wire_format::unpack_packet(wire);
        return p.is_ok() ? p.value().timestamp() : 0;
    };
    // Drop first DATA; the actual default reliable side must retry the same owner.
    clock->fetch_add(retransmit + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    auto attempts = attempts_of();
    ASSERT_GE(attempts.size(), 2u);
    for (const auto& w : attempts) EXPECT_EQ(timestamp_of(w), 1001u);
    ASSERT_TRUE(recv->rx_packed_from_side(attempts.back(), rs).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    (void)ack(out, id);  // the lost receipt
    EXPECT_EQ(pending(*sender, ss), std::vector<uint32_t>{1});
    clock->fetch_add(retransmit + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    ASSERT_TRUE(recv->rx_packed_from_side(first, rs).is_ok());
    ASSERT_TRUE(recv->process_all_queues().is_ok());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(out, id), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss).empty());
    attempts = attempts_of();
    ASSERT_GE(attempts.size(), 3u);
    for (const auto& w : attempts) {
        EXPECT_EQ(timestamp_of(w), 1001u);
        auto info = wire_format::peek_frame_info(w);
        ASSERT_TRUE(info.is_ok() && info.value().reliable.has_value());
        EXPECT_EQ(info.value().reliable->seq, 1u);
    }
}

}  // namespace
