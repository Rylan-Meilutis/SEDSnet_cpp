// Port of upstream src/tests/network_control_receipt_tests.rs: request-loss,
// exact receipt and actual compact-owner controls.
#include <gtest/gtest.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "config.hpp"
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
using SharedClock = std::shared_ptr<std::atomic<uint64_t>>;

DataEndpoint discovery_ep[1] = {DataEndpoint::DISCOVERY};

std::pair<RouterSideId, Wire> side(const Router& node, std::string_view name) {
    auto wire = std::make_shared<WireLog>();
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = false;
    RouterSideId id = node.add_side_packed_with_options(
        name,
        [wire](std::span<const uint8_t> b) {
            std::lock_guard<std::mutex> g(wire->m);
            wire->frames.emplace_back(b.begin(), b.end());
            return Ok();
        },
        opts);
    return {id, wire};
}

std::shared_ptr<Router> node(std::string_view name, const SharedClock& clock) {
    return Router::new_with_clock(RouterConfig::make({}).with_sender(name), manual_clock(clock));
}

std::pair<DataType, DataEndpoint> target(const std::string& name) {
    auto ep = config::register_endpoint_with_description(name + "_ENDPOINT", "caller-owned", false);
    EXPECT_TRUE(ep.is_ok());
    DataEndpoint e = ep.value();
    auto ty = config::register_data_type_with_description(
        name, "caller-owned managed sample", MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data),
        std::span<const DataEndpoint>(&e, 1), ReliableMode::Ordered, 80);
    EXPECT_TRUE(ty.is_ok());
    return {ty.value(), e};
}

void peers(const Router& n, RouterSideId s) {
    for (const char* name : {"GET_A", "GET_B"}) {
        auto announce = discovery::build_discovery_announce(name, 1000, discovery_ep);
        ASSERT_TRUE(announce.is_ok());
        ASSERT_TRUE(n.rx_from_side(announce.value(), s).is_ok());
    }
    n.clear_queues();
}

sedsnet::SharedSlice<uint8_t> le_u32(uint32_t v) {
    const uint8_t b[4] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16),
                          static_cast<uint8_t>(v >> 24)};
    return bytes_of(b);
}

struct Writer {
    std::shared_ptr<Router> writer;
    RouterSideId ws;
    Wire out;
    SharedClock clock;
    DataType ty;
    uint64_t value_id;
};

Writer make_writer(const std::string& name) {
    sedsnet::test::ensure_common_test_schema();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto w = node(name, clock);
    auto [ws, out] = side(*w, "requesters");
    auto [ty, ep] = target(name + "_VALUE");
    EXPECT_TRUE(w->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    auto value = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), name, 42, le_u32(91));
    EXPECT_TRUE(value.is_ok());
    uint64_t id = value.value().packet_id();
    EXPECT_TRUE(w->set_network_variable(std::move(value).value()).is_ok());
    peers(*w, ws);
    out->clear();
    return Writer{w, ws, out, clock, ty, id};
}

std::optional<std::vector<uint8_t>> find_id(const Wire& out, uint64_t id) {
    for (const auto& wire : out->snapshot()) {
        auto wid = wire_format::packet_id_from_wire(wire);
        if (wid.is_ok() && wid.value() == id) return wire;
    }
    return std::nullopt;
}

std::vector<std::vector<uint8_t>> all_with_id(const Wire& out, uint64_t id) {
    std::vector<std::vector<uint8_t>> v;
    for (const auto& wire : out->snapshot()) {
        auto wid = wire_format::packet_id_from_wire(wire);
        if (wid.is_ok() && wid.value() == id) v.push_back(wire);
    }
    return v;
}

std::tuple<uint64_t, std::vector<uint8_t>, uint32_t> request(const Router& n, RouterSideId s, const Wire& out,
                                                             DataType ty, uint64_t stamp) {
    auto packet = discovery::build_managed_variable_request(n.sender_arc().view(), stamp, ty);
    EXPECT_TRUE(packet.is_ok());
    uint64_t id = packet.value().packet_id();
    EXPECT_TRUE(send_reliable_to_side(n, s, RouterItem::from_packet(std::move(packet).value()), false).is_ok());
    auto wire = find_id(out, id);
    EXPECT_TRUE(wire.has_value());
    std::vector<uint8_t> bytes = wire.value_or(std::vector<uint8_t>{});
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

bool is_bound_receipt_for(std::span<const uint8_t> wire, uint64_t id) {
    auto p = wire_format::unpack_packet(wire);
    return p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK && payload_is(p.value().payload(), id) &&
           p.value().wire_target_senders().size() == 2;
}

std::vector<uint8_t> ack(const Wire& out, uint64_t id) {
    auto frames = out->snapshot();
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
        if (is_bound_receipt_for(*it, id)) return *it;
    }
    ADD_FAILURE() << "real bound GET receipt";
    return {};
}

std::vector<uint32_t> pending(const Router& n, RouterSideId s, DataType ty) {
    auto st = n.state.lock();
    std::vector<uint32_t> out;
    auto it = st->reliable_tx.find(Router::reliable_key(s, ty));
    if (it != st->reliable_tx.end()) {
        for (const auto& [seq, sent] : it->second.sent) out.push_back(seq);
    }
    return out;
}

RouterTxHandlerFn binding(const Router& n, RouterSideId s) {
    auto st = n.state.lock();
    auto r = Router::side_ref(st.get(), s);
    EXPECT_TRUE(r.is_ok());
    return r.value()->tx_handler;
}

TEST(ReliableNetworkControlReceipt, RequestPolicyIsExactAndKeepsGetSchemaValuesAndApplicationOrdering) {
    sedsnet::test::ensure_common_test_schema();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto source = node("REQUEST_POLICY", clock);
    auto [s, out] = side(*source, "peer");
    source->clear_queues();
    std::vector<Packet> packets;
    {
        auto a = discovery::build_discovery_topology_request("REQUEST_POLICY", 1001);
        auto b = discovery::build_discovery_schema_request("REQUEST_POLICY", 1002);
        ASSERT_TRUE(a.is_ok() && b.is_ok());
        packets.push_back(std::move(a).value());
        packets.push_back(std::move(b).value());
    }
    for (Packet& packet : packets) {
        DataType ty = packet.data_type();
        uint64_t id = packet.packet_id();
        ASSERT_TRUE(send_reliable_to_side(*source, s, RouterItem::from_packet(packet), false).is_ok());
        auto w = find_id(out, id);
        ASSERT_TRUE(w.has_value());
        auto info = wire_format::peek_frame_info(*w);
        ASSERT_TRUE(info.is_ok() && info.value().reliable.has_value());
        EXPECT_EQ(info.value().reliable->seq, 0u);
        EXPECT_EQ(info.value().reliable->flags, wire_format::RELIABLE_FLAG_UNSEQUENCED);
        EXPECT_TRUE(pending(*source, s, ty).empty());
    }
    for (DataType ty : {DataType::DISCOVERY_SCHEMA, DataType::MANAGED_VARIABLE_REQUEST, DataType::MANAGED_VARIABLE_VALUE,
                        DataType::P2P_MESSAGE}) {
        EXPECT_FALSE(discovery::is_periodic_discovery_request_type(ty));
    }
    EXPECT_FALSE(is_bound_network_control(DataType::MANAGED_VARIABLE_VALUE));
    EXPECT_FALSE(is_bound_network_control(DataType::P2P_MESSAGE));
    auto [ty, ep] = target("APP_ORDERED_POLICY");
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "REQUEST_POLICY", 1003, le_u32(4));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(send_reliable_to_side(*source, s, RouterItem::from_packet(std::move(packet).value()), false).is_ok());
    EXPECT_EQ(pending(*source, s, ty), std::vector<uint32_t>{1});
}

TEST(ReliableNetworkControlReceipt, LostGetAndLostReceiptRetrySameOriginalWithoutRestampingCachedValue) {
    Writer w = make_writer("LOSS_WRITER");
    auto sender = node("GET_A", w.clock);
    auto [ss, sent] = side(*sender, "writer");
    sender->clear_queues();
    auto [id, first, seq] = request(*sender, ss, sent, w.ty, 1001);
    EXPECT_EQ(seq, 1u);  // first request is deliberately not delivered
    w.clock->fetch_add(config::RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    auto attempts = all_with_id(sent, id);
    ASSERT_GE(attempts.size(), 2u);
    ASSERT_TRUE(w.writer->rx_packed_from_side(attempts.back(), w.ws).is_ok());
    ASSERT_TRUE(w.writer->process_all_queues().is_ok());
    (void)ack(w.out, id);  // deliberately lost
    EXPECT_EQ(pending(*sender, ss, DataType::MANAGED_VARIABLE_REQUEST), std::vector<uint32_t>{1});
    w.clock->fetch_add(config::RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    ASSERT_TRUE(w.writer->rx_packed_from_side(first, w.ws).is_ok());
    ASSERT_TRUE(w.writer->process_all_queues().is_ok());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(w.out, id), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss, DataType::MANAGED_VARIABLE_REQUEST).empty());
    size_t values = 0;
    for (const auto& wire : w.out->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        if (p.is_err() || p.value().data_type() != w.ty) continue;
        ++values;
        EXPECT_EQ(p.value().timestamp(), 42u);
        EXPECT_EQ(p.value().packet_id(), w.value_id);
    }
    EXPECT_GT(values, 0u);
}

TEST(ReliableNetworkControlReceipt, TwoGetPublishersSameSeqRetireOnlyTheirOwnOriginal) {
    Writer w = make_writer("TWO_GET_WRITER");
    auto a = node("GET_A", w.clock);
    auto b = node("GET_B", w.clock);
    auto [as_, ao] = side(*a, "writer");
    auto [bs, bo] = side(*b, "writer");
    a->clear_queues();
    b->clear_queues();
    auto [aid, aw, aseq] = request(*a, as_, ao, w.ty, 1001);
    auto [bid, bw, bseq] = request(*b, bs, bo, w.ty, 1001);
    EXPECT_EQ(aseq, 1u);
    EXPECT_EQ(bseq, 1u);
    EXPECT_NE(aid, bid);
    ASSERT_TRUE(w.writer->rx_packed_from_side(aw, w.ws).is_ok());
    ASSERT_TRUE(w.writer->process_all_queues().is_ok());
    auto first = ack(w.out, aid);
    ASSERT_TRUE(a->rx_packed_from_side(first, as_).is_ok());
    ASSERT_TRUE(b->rx_packed_from_side(first, bs).is_ok());
    EXPECT_TRUE(pending(*a, as_, DataType::MANAGED_VARIABLE_REQUEST).empty());
    EXPECT_EQ(pending(*b, bs, DataType::MANAGED_VARIABLE_REQUEST), std::vector<uint32_t>{1});
    ASSERT_TRUE(w.writer->rx_packed_from_side(bw, w.ws).is_ok());
    ASSERT_TRUE(w.writer->process_all_queues().is_ok());
    ASSERT_TRUE(b->rx_packed_from_side(ack(w.out, bid), bs).is_ok());
    EXPECT_TRUE(pending(*b, bs, DataType::MANAGED_VARIABLE_REQUEST).empty());
}

TEST(ReliableNetworkControlReceipt, MalformedSelfGetAndSchemaNeverReceiveBoundReceipts) {
    Writer w = make_writer("SELF_INVALID_WRITER");
    const uint8_t junk[3] = {255, 7, 0};
    for (DataType ty : {DataType::MANAGED_VARIABLE_REQUEST, DataType::DISCOVERY_SCHEMA}) {
        auto packet = Packet::make(ty, discovery_ep, "SELF_INVALID_WRITER", 1002, bytes_of(junk));
        ASSERT_TRUE(packet.is_ok());
        uint64_t id = packet.value().packet_id();
        sedsnet::SharedSlice<uint8_t> bytes =
            wire_format::pack_packet_with_reliable(packet.value(), wire_format::ReliableHeader{0, 1, 0});
        EXPECT_TRUE(w.writer->rx_packed_from_side(bytes.span(), w.ws).is_err());
        for (const auto& wire : w.out->snapshot()) EXPECT_FALSE(is_bound_receipt_for(wire, id));
    }
}

TEST(ReliableNetworkControlReceipt, ReadOnlyGetRequiresForwardAdmissionAndDoesNotInventAValue) {
    sedsnet::test::ensure_common_test_schema();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto replica = node("READ_ONLY_REPLICA", clock);
    auto [rs, out] = side(*replica, "readers");
    auto [ty, ep] = target("READ_ONLY_GET_TARGET");
    (void)ep;
    ASSERT_TRUE(replica->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    peers(*replica, rs);
    out->clear();
    auto sender = node("GET_A", clock);
    auto [ss, sent] = side(*sender, "replica");
    auto [id, wire, seq] = request(*sender, ss, sent, ty, 1001);
    (void)seq;
    ASSERT_TRUE(replica->rx_packed_from_side(wire, rs).is_ok());
    EXPECT_FALSE(replica->state.lock()->recent_rx.contains(id));
    {
        auto st = replica->state.lock();
        const DiscoverySideState* route = st->discovery_routes.find(rs);
        ASSERT_NE(route, nullptr);
        const ManagedVariableSubscription* req = nullptr;
        for (const auto& r : route->requested_network_variables) {
            if (r.ty == ty) {
                req = &r;
                break;
            }
        }
        ASSERT_NE(req, nullptr) << "actual bounded subscription admitted before processing receipt";
        EXPECT_EQ(req->request_id, id);
        EXPECT_EQ(req->requester, packet::sender_address_u32("GET_A"));
    }
    ASSERT_TRUE(replica->process_all_queues().is_ok());
    (void)ack(out, id);  // lost leaf processing receipt
    {
        auto cached = replica->get_cached_network_variable(ty);
        ASSERT_TRUE(cached.is_ok());
        EXPECT_FALSE(cached.value().has_value());
    }
    auto [fs, forwarded] = side(*replica, "writer link");
    (void)fs;
    ASSERT_TRUE(replica->rx_packed_from_side(wire, rs).is_ok());
    ASSERT_TRUE(replica->process_all_queues().is_ok());
    EXPECT_TRUE(find_id(forwarded, id).has_value());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(out, id), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss, DataType::MANAGED_VARIABLE_REQUEST).empty());
    auto cached = replica->get_cached_network_variable(ty);
    ASSERT_TRUE(cached.is_ok());
    EXPECT_FALSE(cached.value().has_value());
}

// Upstream re-runs this test in a child process because it changes the global
// runtime tuning; here it runs in-process and restores the tuning afterwards.
TEST(ReliableNetworkControlReceipt, BothControlClassesAreChargedAndExistingConfiguredLimitRefusesTheSecond) {
    sedsnet::test::ensure_common_test_schema();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto n = node("COLD_CONTROL_LIMIT", clock);
    auto [s, out] = side(*n, "peer");
    n->clear_queues();
    out->clear();
    RouterTxHandlerFn bind = binding(*n, s);
    config::RuntimeTuningConfig original = config::runtime_tuning_config();
    config::RuntimeTuningConfig limited = original;
    limited.reliable_max_pending = 1;
    ASSERT_TRUE(config::set_runtime_tuning_config(limited).is_ok());
    bool first_ok = n->reserve_bound_control_mode(s, DataType::DISCOVERY_SCHEMA, bind).is_ok();
    bool second_err = n->reserve_bound_control_mode(s, DataType::MANAGED_VARIABLE_REQUEST, bind).is_err();
    ASSERT_TRUE(config::set_runtime_tuning_config(original).is_ok());
    EXPECT_TRUE(first_ok);
    EXPECT_TRUE(second_err);
    EXPECT_TRUE(out->empty());
    size_t before = n->state.lock()->reliable_rx_buffered_bytes();
    ASSERT_TRUE(n->reserve_bound_control_mode(s, DataType::MANAGED_VARIABLE_REQUEST, bind).is_ok());
    size_t after = n->state.lock()->reliable_rx_buffered_bytes();
    EXPECT_GE(after, before + CONTROL_RX_ROW_LOGICAL_BYTES + CONTROL_RX_TAG_LOGICAL_BYTES);
    EXPECT_EQ(n->state.lock()->reliable_rx.size(), 2u);
    EXPECT_TRUE(n->reserve_bound_control_mode(s, DataType::MANAGED_VARIABLE_VALUE, bind).is_err());
}

// Not ported: actual_global_managed_schema_owner_survives_compaction_without_pins
// and managed_owner_comparison_is_identity_not_equal_bytes_or_slot_number
// (compact-packet-store only; they exercise packet_store arena internals that
// belong to the packet store's own tests, not this group's router code).

TEST(ReliableNetworkControlReceipt, GetReservedTokenCannotPublishAfterRealSideRemoveReadd) {
    Writer w = make_writer("GET_ABA_WRITER");
    RouterTxHandlerFn old_binding = binding(*w.writer, w.ws);
    auto old_token = w.writer->reserve_bound_control_mode(w.ws, DataType::MANAGED_VARIABLE_REQUEST, old_binding);
    ASSERT_TRUE(old_token.is_ok());
    auto packet = discovery::build_managed_variable_request("GET_A", 1001, w.ty);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(discovery::decode_managed_variable_request(packet.value()).is_ok());
    uint64_t id = packet.value().packet_id();
    auto receipt = w.writer->build_end_to_end_ack_data(id, Router::sender_hash("GET_A"));
    ASSERT_TRUE(receipt.is_ok());
    auto priority = Router::router_item_priority(receipt.value());
    ASSERT_TRUE(priority.is_ok());
    ASSERT_TRUE(w.writer->remove_side(w.ws).is_ok());
    auto [new_side, new_out] = side(*w.writer, "replacement query side");
    EXPECT_EQ(new_side, w.ws);
    RouterTxHandlerFn new_binding = binding(*w.writer, new_side);
    auto new_token = w.writer->reserve_bound_control_mode(new_side, DataType::MANAGED_VARIABLE_REQUEST, new_binding);
    ASSERT_TRUE(new_token.is_ok());
    EXPECT_GT(new_token.value(), old_token.value());
    EXPECT_TRUE(w.writer
                    ->commit_bound_control_receipt(w.ws, DataType::MANAGED_VARIABLE_REQUEST, old_token.value(),
                                                   old_binding, std::move(receipt).value(), priority.value())
                    .is_err());
    for (const auto& wire : w.out->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        if (p.is_ok()) EXPECT_FALSE(p.value().data_type() == DataType::RELIABLE_ACK && payload_is(p.value().payload(), id));
    }
    EXPECT_TRUE(new_out->empty());
    EXPECT_EQ(w.clock->load(), 1000u);
}

}  // namespace
