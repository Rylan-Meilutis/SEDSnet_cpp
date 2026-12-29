// Port of upstream src/tests/network_control_receipt_tests.rs
// (router/bound_control.rs: request-loss, exact receipt and compact-owner
// controls for schema-bound network control).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "router.hpp"
#include "../unit/test_support.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#include "small_payload.hpp"
#endif

namespace sedsnet::router {
namespace {

using config::RELIABLE_RETRANSMIT_MS;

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
using Clock64 = std::shared_ptr<std::atomic<uint64_t>>;

std::pair<RouterSideId, Wire> side(const Router& node, std::string_view name) {
    auto wire = std::make_shared<WireLog>();
    auto out = wire;
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = false;
    const RouterSideId id = node.add_side_packed_with_options(
        name,
        [out](std::span<const uint8_t> b) -> Result<void> {
            std::lock_guard<std::mutex> lock(out->mu);
            out->frames.emplace_back(b.begin(), b.end());
            return Ok();
        },
        opts);
    return {id, wire};
}

std::shared_ptr<Router> node(std::string_view name, const Clock64& clock) {
    auto now = clock;
    return Router::new_with_clock(RouterConfig::make({}).with_sender(name),
                                  make_fn_clock([now]() { return now->load(); }));
}

std::pair<DataType, DataEndpoint> target(const std::string& name) {
    auto ep = config::register_endpoint_with_description(name + "_ENDPOINT", "caller-owned", false);
    EXPECT_TRUE(ep.is_ok());
    const DataEndpoint endpoint = *ep;
    auto ty = config::register_data_type_with_description(
        name, "caller-owned managed sample", MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data),
        std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::Ordered, 80);
    EXPECT_TRUE(ty.is_ok());
    return {*ty, endpoint};
}

void peers(const Router& n, RouterSideId s) {
    const DataEndpoint discovery_ep = DataEndpoint::DISCOVERY;
    for (const char* name : {"GET_A", "GET_B"}) {
        auto announce = discovery::build_discovery_announce(name, 1000, std::span<const DataEndpoint>(&discovery_ep, 1));
        EXPECT_TRUE(announce.is_ok());
        EXPECT_TRUE(n.rx_from_side(*announce, s).is_ok());
    }
    n.clear_queues();
}

sedsnet::SharedSlice<uint8_t> u32_payload(uint32_t value) {
    const uint8_t le[4] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8),
                           static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 24)};
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(le, 4));
}

struct Writer {
    std::shared_ptr<Router> node;
    RouterSideId side = 0;
    Wire out;
    Clock64 clock;
    DataType ty;
    uint64_t value_id = 0;
};

Writer writer(const std::string& name) {
    test::ensure_common_test_schema();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto w = node(name, clock);
    auto [ws, out] = side(*w, "requesters");
    auto [ty, ep] = target(name + "_VALUE");
    EXPECT_TRUE(w->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    auto value = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), name, 42, u32_payload(91));
    EXPECT_TRUE(value.is_ok());
    const uint64_t id = value->packet_id();
    EXPECT_TRUE(w->set_network_variable(*value).is_ok());
    peers(*w, ws);
    out->clear();
    return Writer{w, ws, out, clock, ty, id};
}

/// `Router::send_reliable_to_side` (`#[cfg(test)]` upstream).
Result<void> send_reliable_to_side(const Router& n, RouterSideId s, RouterItem data, bool relayed) {
    SEDS_TRY_ASSIGN(SideTxAdmission admission, n.admit_side_tx(s));
    bool admitted = false;
    return n.send_reliable_to_admitted_side_with_service(admission, std::move(data), relayed, admitted,
                                                         EgressService{});
}

std::vector<uint8_t> frame_with_id(const Wire& out, uint64_t id) {
    for (const auto& wire : out->snapshot()) {
        auto wire_id = wire_format::packet_id_from_wire(wire);
        if (wire_id.is_ok() && *wire_id == id) return wire;
    }
    ADD_FAILURE() << "frame not sent";
    return {};
}

std::vector<std::vector<uint8_t>> frames_with_id(const Wire& out, uint64_t id) {
    std::vector<std::vector<uint8_t>> found;
    for (const auto& wire : out->snapshot()) {
        auto wire_id = wire_format::packet_id_from_wire(wire);
        if (wire_id.is_ok() && *wire_id == id) found.push_back(wire);
    }
    return found;
}

struct Request {
    uint64_t id = 0;
    std::vector<uint8_t> wire;
    uint32_t seq = 0;
};

Request request(const Router& n, RouterSideId s, const Wire& out, DataType ty, uint64_t stamp) {
    auto packet = discovery::build_managed_variable_request(n.sender_arc().view(), stamp, ty);
    EXPECT_TRUE(packet.is_ok());
    const uint64_t id = packet->packet_id();
    EXPECT_TRUE(send_reliable_to_side(n, s, RouterItem::from_packet(*packet), false).is_ok());
    auto wire = frame_with_id(out, id);
    auto info = wire_format::peek_frame_info(wire);
    EXPECT_TRUE(info.is_ok() && info->reliable.has_value());
    return Request{id, wire, info->reliable->seq};
}

bool is_bound_receipt_for(const Packet& p, uint64_t id) {
    uint8_t id_le[8];
    for (int i = 0; i < 8; ++i) id_le[i] = static_cast<uint8_t>(id >> (8 * i));
    return p.data_type() == DataType::RELIABLE_ACK && p.payload().size() == 8 &&
           std::memcmp(p.payload().data(), id_le, 8) == 0 && p.wire_target_senders().size() == 2;
}

std::vector<uint8_t> ack(const Wire& out, uint64_t id) {
    const auto frames = out->snapshot();
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
        auto p = wire_format::unpack_packet(*it);
        if (p.is_ok() && is_bound_receipt_for(*p, id)) return *it;
    }
    ADD_FAILURE() << "real bound GET receipt";
    return {};
}

std::vector<uint32_t> pending(const Router& n, RouterSideId s, DataType ty) {
    auto st = n.state.lock();
    std::vector<uint32_t> out;
    auto it = st->reliable_tx.find(Router::reliable_key(s, ty));
    if (it != st->reliable_tx.end()) {
        for (const auto& [seq, row] : it->second.sent) {
            (void)row;
            out.push_back(seq);
        }
    }
    return out;
}

RouterTxHandlerFn binding(const Router& n, RouterSideId s) {
    auto st = n.state.lock();
    auto entry = Router::side_ref(*st, s);
    EXPECT_TRUE(entry.is_ok());
    return (*entry)->tx_handler;
}

TEST(RxNetworkControlReceipt, RequestPolicyIsExactAndKeepsGetSchemaValuesAndApplicationOrdering) {
    test::ensure_common_test_schema();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto source = node("REQUEST_POLICY", clock);
    auto [s, out] = side(*source, "peer");
    source->clear_queues();
    auto topology_request = discovery::build_discovery_topology_request("REQUEST_POLICY", 1001);
    auto schema_request = discovery::build_discovery_schema_request("REQUEST_POLICY", 1002);
    ASSERT_TRUE(topology_request.is_ok());
    ASSERT_TRUE(schema_request.is_ok());
    for (const Packet& packet : {*topology_request, *schema_request}) {
        const DataType ty = packet.data_type();
        const uint64_t id = packet.packet_id();
        ASSERT_TRUE(send_reliable_to_side(*source, s, RouterItem::from_packet(packet), false).is_ok());
        auto w = frame_with_id(out, id);
        auto info = wire_format::peek_frame_info(w);
        ASSERT_TRUE(info.is_ok() && info->reliable.has_value());
        EXPECT_EQ(info->reliable->seq, 0u);
        EXPECT_EQ(info->reliable->flags, wire_format::RELIABLE_FLAG_UNSEQUENCED);
        EXPECT_TRUE(pending(*source, s, ty).empty());
    }
    for (DataType ty : {DataType::DISCOVERY_SCHEMA, DataType::MANAGED_VARIABLE_REQUEST,
                        DataType::MANAGED_VARIABLE_VALUE, DataType::P2P_MESSAGE}) {
        EXPECT_FALSE(discovery::is_periodic_discovery_request_type(ty));
    }
    EXPECT_FALSE(is_bound_network_control(DataType::MANAGED_VARIABLE_VALUE));
    EXPECT_FALSE(is_bound_network_control(DataType::P2P_MESSAGE));
    auto [ty, ep] = target("APP_ORDERED_POLICY");
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "REQUEST_POLICY", 1003, u32_payload(4));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(send_reliable_to_side(*source, s, RouterItem::from_packet(*packet), false).is_ok());
    EXPECT_EQ(pending(*source, s, ty), std::vector<uint32_t>{1});
}

TEST(RxNetworkControlReceipt, LostGetAndLostReceiptRetrySameOriginalWithoutRestampingCachedValue) {
    auto w = writer("LOSS_WRITER");
    auto sender = node("GET_A", w.clock);
    auto [ss, sent] = side(*sender, "writer");
    sender->clear_queues();
    const Request first = request(*sender, ss, sent, w.ty, 1001);
    EXPECT_EQ(first.seq, 1u);  // first request is deliberately not delivered
    w.clock->fetch_add(RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    auto attempts = frames_with_id(sent, first.id);
    ASSERT_GE(attempts.size(), 2u);
    ASSERT_TRUE(w.node->rx_packed_from_side(attempts.back(), w.side).is_ok());
    ASSERT_TRUE(w.node->process_all_queues().is_ok());
    (void)ack(w.out, first.id);  // deliberately lost
    EXPECT_EQ(pending(*sender, ss, DataType::MANAGED_VARIABLE_REQUEST), std::vector<uint32_t>{1});
    w.clock->fetch_add(RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    ASSERT_TRUE(w.node->rx_packed_from_side(first.wire, w.side).is_ok());
    ASSERT_TRUE(w.node->process_all_queues().is_ok());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(w.out, first.id), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss, DataType::MANAGED_VARIABLE_REQUEST).empty());
    size_t values = 0;
    for (const auto& wire : w.out->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        if (!p.is_ok() || p->data_type() != w.ty) continue;
        values += 1;
        EXPECT_EQ(p->timestamp(), 42u);
        EXPECT_EQ(p->packet_id(), w.value_id);
    }
    EXPECT_GT(values, 0u);
}

TEST(RxNetworkControlReceipt, TwoGetPublishersSameSeqRetireOnlyTheirOwnOriginal) {
    auto w = writer("TWO_GET_WRITER");
    auto a = node("GET_A", w.clock);
    auto b = node("GET_B", w.clock);
    auto [as, ao] = side(*a, "writer");
    auto [bs, bo] = side(*b, "writer");
    a->clear_queues();
    b->clear_queues();
    const Request ar = request(*a, as, ao, w.ty, 1001);
    const Request br = request(*b, bs, bo, w.ty, 1001);
    EXPECT_EQ(ar.seq, 1u);
    EXPECT_EQ(br.seq, 1u);
    EXPECT_NE(ar.id, br.id);
    ASSERT_TRUE(w.node->rx_packed_from_side(ar.wire, w.side).is_ok());
    ASSERT_TRUE(w.node->process_all_queues().is_ok());
    const auto first = ack(w.out, ar.id);
    ASSERT_TRUE(a->rx_packed_from_side(first, as).is_ok());
    ASSERT_TRUE(b->rx_packed_from_side(first, bs).is_ok());
    EXPECT_TRUE(pending(*a, as, DataType::MANAGED_VARIABLE_REQUEST).empty());
    EXPECT_EQ(pending(*b, bs, DataType::MANAGED_VARIABLE_REQUEST), std::vector<uint32_t>{1});
    ASSERT_TRUE(w.node->rx_packed_from_side(br.wire, w.side).is_ok());
    ASSERT_TRUE(w.node->process_all_queues().is_ok());
    ASSERT_TRUE(b->rx_packed_from_side(ack(w.out, br.id), bs).is_ok());
    EXPECT_TRUE(pending(*b, bs, DataType::MANAGED_VARIABLE_REQUEST).empty());
}

TEST(RxNetworkControlReceipt, MalformedSelfGetAndSchemaNeverReceiveBoundReceipts) {
    auto w = writer("SELF_INVALID_WRITER");
    const DataEndpoint discovery_ep = DataEndpoint::DISCOVERY;
    const uint8_t garbage[3] = {255, 7, 0};
    for (DataType ty : {DataType::MANAGED_VARIABLE_REQUEST, DataType::DISCOVERY_SCHEMA}) {
        auto packet = Packet::make(ty, std::span<const DataEndpoint>(&discovery_ep, 1), "SELF_INVALID_WRITER", 1002,
                                   sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(garbage, 3)));
        ASSERT_TRUE(packet.is_ok());
        const uint64_t id = packet->packet_id();
        const auto bytes = wire_format::pack_packet_with_reliable(*packet, wire_format::ReliableHeader{0, 1, 0});
        EXPECT_TRUE(w.node->rx_packed_from_side(bytes.span(), w.side).is_err());
        for (const auto& wire : w.out->snapshot()) {
            auto p = wire_format::unpack_packet(wire);
            EXPECT_TRUE(p.is_err() || !is_bound_receipt_for(*p, id));
        }
    }
}

TEST(RxNetworkControlReceipt, ReadOnlyGetRequiresForwardAdmissionAndDoesNotInventAValue) {
    test::ensure_common_test_schema();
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
    const Request req = request(*sender, ss, sent, ty, 1001);
    ASSERT_TRUE(replica->rx_packed_from_side(req.wire, rs).is_ok());
    EXPECT_FALSE(replica->state.lock()->recent_rx.contains(req.id));
    {
        auto state = replica->state.lock();
        const DiscoverySideState* route = state->discovery_routes.find(rs);
        ASSERT_NE(route, nullptr);
        const ManagedVariableSubscription* found = nullptr;
        for (const auto& r : route->requested_network_variables) {
            if (r.ty == ty) {
                found = &r;
                break;
            }
        }
        ASSERT_NE(found, nullptr) << "actual bounded subscription admitted before processing receipt";
        EXPECT_EQ(found->request_id, req.id);
        EXPECT_EQ(found->requester, packet::sender_address_u32("GET_A"));
    }
    ASSERT_TRUE(replica->process_all_queues().is_ok());
    (void)ack(out, req.id);  // lost leaf processing receipt
    {
        auto cached = replica->get_cached_network_variable(ty);
        ASSERT_TRUE(cached.is_ok());
        EXPECT_FALSE(cached->has_value());
    }
    auto [unused, forwarded] = side(*replica, "writer link");
    (void)unused;
    ASSERT_TRUE(replica->rx_packed_from_side(req.wire, rs).is_ok());
    ASSERT_TRUE(replica->process_all_queues().is_ok());
    EXPECT_FALSE(frames_with_id(forwarded, req.id).empty());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(out, req.id), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss, DataType::MANAGED_VARIABLE_REQUEST).empty());
    auto cached = replica->get_cached_network_variable(ty);
    ASSERT_TRUE(cached.is_ok());
    EXPECT_FALSE(cached->has_value());
}

// Upstream re-runs itself in a child process so the global tuning change
// cannot leak into concurrently running tests; a death-test fork does the same.
TEST(RxNetworkControlReceiptDeathTest, BothControlClassesAreChargedAndExistingConfiguredLimitRefusesTheSecond) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        ([&] {
            auto check = [](bool ok) {
                if (!ok) std::exit(1);
            };
            auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
            auto n = node("COLD_CONTROL_LIMIT", clock);
            auto [s, out] = side(*n, "peer");
            n->clear_queues();
            out->clear();
            const RouterTxHandlerFn owner = binding(*n, s);
            const config::RuntimeTuningConfig original = config::runtime_tuning_config();
            config::RuntimeTuningConfig limited = original;
            limited.reliable_max_pending = 1;
            check(config::set_runtime_tuning_config(limited).is_ok());
            check(n->reserve_bound_control_mode(s, DataType::DISCOVERY_SCHEMA, owner).is_ok());
            check(n->reserve_bound_control_mode(s, DataType::MANAGED_VARIABLE_REQUEST, owner).is_err());
            check(out->snapshot().empty());
            check(config::set_runtime_tuning_config(original).is_ok());
            const size_t before = n->state.lock()->reliable_rx_buffered_bytes();
            check(n->reserve_bound_control_mode(s, DataType::MANAGED_VARIABLE_REQUEST, owner).is_ok());
            const size_t after = n->state.lock()->reliable_rx_buffered_bytes();
            check(after >= before + CONTROL_RX_ROW_LOGICAL_BYTES + CONTROL_RX_TAG_LOGICAL_BYTES);
            check(n->state.lock()->reliable_rx.size() == 2);
            check(n->reserve_bound_control_mode(s, DataType::MANAGED_VARIABLE_VALUE, owner).is_err());
            std::exit(0);
        })(),
        ::testing::ExitedWithCode(0), "");
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
struct ArenaReset {
    ~ArenaReset() { packet_store::set_default_store(nullptr); }
};

TEST(RxNetworkControlReceipt, ActualGlobalManagedSchemaOwnerSurvivesCompactionWithoutPins) {
    ArenaReset reset;
    auto made = packet_store::PacketStore::make(256 * 1024, 1024, SIZE_MAX);
    ASSERT_TRUE(made.is_ok());
    std::shared_ptr<packet_store::PacketStore> store = *made;
    packet_store::set_default_store(store);
    const std::vector<uint8_t> zeros(128, 0);
    std::optional<packet_store::StoredBytes> hole;
    {
        auto stored = store->store(zeros);
        ASSERT_TRUE(stored.is_ok());
        hole.emplace(std::move(stored).value());
    }
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto sender = node("MANAGED_SCHEMA_A", clock);
    auto [ss, sent] = side(*sender, "receiver");
    auto receiver = node("MANAGED_RECEIVER", clock);
    auto [rs, out] = side(*receiver, "shared");
    const DataEndpoint discovery_ep = DataEndpoint::DISCOVERY;
    for (const char* name : {"MANAGED_SCHEMA_A", "MANAGED_SCHEMA_B"}) {
        auto announce = discovery::build_discovery_announce(name, 1000, std::span<const DataEndpoint>(&discovery_ep, 1));
        ASSERT_TRUE(announce.is_ok());
        ASSERT_TRUE(receiver->rx_from_side(*announce, rs).is_ok());
    }
    sender->clear_queues();
    receiver->clear_queues();
    sent->clear();
    out->clear();
    auto packet = discovery::build_discovery_schema("MANAGED_SCHEMA_A", 1001);
    ASSERT_TRUE(packet.is_ok());
    const uint64_t id = packet->packet_id();
    ASSERT_TRUE(send_reliable_to_side(*sender, ss, RouterItem::from_packet(*packet), false).is_ok());
    {
        auto state = sender->state.lock();
        const auto& row = state->reliable_tx.at(Router::reliable_key(ss, DataType::DISCOVERY_SCHEMA)).sent.at(1);
        EXPECT_EQ(row.bytes.kind(), SmallPayload<0>::Kind::Managed);
    }
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
    const size_t before = store->stats().moves;
    hole.reset();
    store->compact();
    EXPECT_GT(store->stats().moves, before);
    auto wire = frame_with_id(sent, id);
    ASSERT_TRUE(receiver->rx_packed_from_side(wire, rs).is_ok());
    ASSERT_TRUE(receiver->process_all_queues().is_ok());
    ASSERT_TRUE(sender->rx_packed_from_side(ack(out, id), ss).is_ok());
    EXPECT_TRUE(pending(*sender, ss, DataType::DISCOVERY_SCHEMA).empty());
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
}

TEST(RxNetworkControlReceipt, ManagedOwnerComparisonIsIdentityNotEqualBytesOrSlotNumber) {
    auto made = packet_store::PacketStore::make(4096, 16, SIZE_MAX);
    auto made_other = packet_store::PacketStore::make(4096, 16, SIZE_MAX);
    ASSERT_TRUE(made.is_ok() && made_other.is_ok());
    std::shared_ptr<packet_store::PacketStore> store = *made;
    std::shared_ptr<packet_store::PacketStore> other = *made_other;
    const uint8_t data[3] = {1, 2, 3};
    auto park = [&](const std::shared_ptr<packet_store::PacketStore>& s) {
        auto stored = s->store(std::span<const uint8_t>(data, 3));
        EXPECT_TRUE(stored.is_ok());
        return SmallPayload<0>::managed(packet_store::ParkedPayload(std::move(stored).value()));
    };
    const SmallPayload<0> left = park(store);
    const SmallPayload<0> alias = left;
    const SmallPayload<0> same_bytes = park(store);
    const SmallPayload<0> other_store = park(other);
    EXPECT_TRUE(shared_bytes::same_owner(left, alias));
    EXPECT_FALSE(shared_bytes::same_owner(left, same_bytes));
    EXPECT_FALSE(shared_bytes::same_owner(left, other_store));
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
    EXPECT_EQ(other->stats().pinned_bytes, 0u);
}
#endif

TEST(RxNetworkControlReceipt, GetReservedTokenCannotPublishAfterRealSideRemoveReadd) {
    auto w = writer("GET_ABA_WRITER");
    const RouterTxHandlerFn old_binding = binding(*w.node, w.side);
    auto old_token = w.node->reserve_bound_control_mode(w.side, DataType::MANAGED_VARIABLE_REQUEST, old_binding);
    ASSERT_TRUE(old_token.is_ok());
    auto packet = discovery::build_managed_variable_request("GET_A", 1001, w.ty);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(discovery::decode_managed_variable_request(*packet).is_ok());
    const uint64_t id = packet->packet_id();
    auto receipt = w.node->build_end_to_end_ack_data(id, Router::sender_hash("GET_A"));
    ASSERT_TRUE(receipt.is_ok());
    auto priority = Router::router_item_priority(*receipt);
    ASSERT_TRUE(priority.is_ok());
    ASSERT_TRUE(w.node->remove_side(w.side).is_ok());
    auto [new_side, new_out] = side(*w.node, "replacement query side");
    EXPECT_EQ(new_side, w.side);
    const RouterTxHandlerFn new_binding = binding(*w.node, new_side);
    auto new_token = w.node->reserve_bound_control_mode(new_side, DataType::MANAGED_VARIABLE_REQUEST, new_binding);
    ASSERT_TRUE(new_token.is_ok());
    EXPECT_GT(*new_token, *old_token);
    EXPECT_TRUE(w.node
                    ->commit_bound_control_receipt(w.side, DataType::MANAGED_VARIABLE_REQUEST, *old_token, old_binding,
                                                   std::move(receipt).value(), *priority)
                    .is_err());
    uint8_t id_le[8];
    for (int i = 0; i < 8; ++i) id_le[i] = static_cast<uint8_t>(id >> (8 * i));
    for (const auto& wire : w.out->snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        if (p.is_ok()) {
            EXPECT_TRUE(p->data_type() != DataType::RELIABLE_ACK || p->payload().size() != 8 ||
                        std::memcmp(p->payload().data(), id_le, 8) != 0);
        }
    }
    EXPECT_TRUE(new_out->snapshot().empty());
    EXPECT_EQ(w.clock->load(), 1000u);
}

}  // namespace
}  // namespace sedsnet::router
