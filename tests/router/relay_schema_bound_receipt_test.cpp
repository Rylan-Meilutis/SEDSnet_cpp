// Port of upstream src/tests/schema_bound_receipt_relay.rs: actual three-node
// transport ownership, Publisher -> forwarding-only Relay -> shared
// receiver. All owner mutation goes through actual public receive/send.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

/// `capture`.
using CapturedWire = FrameLog;

/// Relay facade ingress is asynchronous; exercise its actual queue worker
/// before assertions. No periodic announcements or clock advance are
/// introduced by this drain (`relay_receive`).
void relay_receive(const Relay& relay, size_t side, std::span<const uint8_t> wire) {
    ASSERT_TRUE(relay.rx_packed_from_side(side, wire).is_ok());
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
}

bool payload_is(std::span<const uint8_t> payload, uint64_t id) {
    if (payload.size() != 8) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (payload[i] != static_cast<uint8_t>(id >> (8 * i))) return false;
    }
    return true;
}

/// `schema_wire`.
std::vector<uint8_t> schema_wire(const CapturedWire& frames, uint64_t original) {
    for (const auto& wire : frames.snapshot()) {
        auto packet = wire_format::unpack_packet(wire);
        if (packet.is_ok() && packet.value().data_type() == DataType::DISCOVERY_SCHEMA &&
            packet.value().packet_id() == original) {
            return wire;
        }
    }
    ADD_FAILURE() << "the actual transport must emit this original Schema";
    return {};
}

/// `bound_receipt_wire`.
std::vector<uint8_t> bound_receipt_wire(const CapturedWire& frames, uint64_t original) {
    for (const auto& wire : frames.snapshot()) {
        auto packet = wire_format::unpack_packet(wire);
        if (packet.is_ok() && packet.value().data_type() == DataType::RELIABLE_ACK &&
            payload_is(packet.value().payload(), original) && packet.value().wire_target_senders().size() == 2) {
            return wire;
        }
    }
    ADD_FAILURE() << "successful actual shared Schema reception must emit its exact bound receipt";
    return {};
}

/// `history`.
std::vector<std::pair<uint32_t, uint64_t>> history(const Relay& relay, size_t side) {
    std::vector<std::pair<uint32_t, router::SharedBytes>> rows;
    {
        auto state = relay.core.state.lock();
        auto it = state->reliable_tx.find(std::make_pair(side, DataType::DISCOVERY_SCHEMA.as_u32()));
        if (it != state->reliable_tx.end()) {
            for (uint32_t seq : it->second.sent_order) {
                auto sent = it->second.sent.find(seq);
                if (sent == it->second.sent.end()) {
                    ADD_FAILURE() << "ordered row has retained bytes";
                    std::abort();
                }
                rows.emplace_back(seq, sent->second.bytes);
            }
        }
    }
    // Decode outside the actual Core owner, including in read-only assertions.
    std::vector<std::pair<uint32_t, uint64_t>> out;
    for (const auto& [seq, bytes] : rows) {
        auto packet = wire_format::unpack_packet(bytes.span());
        if (packet.is_err()) std::abort();
        out.emplace_back(seq, packet.value().packet_id());
    }
    return out;
}

/// `synthetic_receipt`.
std::vector<uint8_t> synthetic_receipt(const Router& receiver, uint64_t id, uint64_t publisher_hash) {
    auto data = receiver.build_end_to_end_ack_data(id, publisher_hash);
    if (data.is_err()) std::abort();
    if (const Packet* packet = data.value().as_packet()) return to_vec(wire_format::pack_packet(*packet).span());
    return to_vec(data.value().as_packed()->span());
}

}  // namespace

TEST(RelaySchemaBoundReceipt, ActualRelayOwnedSchemaAcceptsPublisherBoundReceiptWithoutLocalServiceAuthority) {
    // Seed before any fixture memory observation; no production schema/default changes.
    (void)config::try_get_message_meta(DataType::TELEMETRY_ERROR);
    ensure_common_test_schema();
    auto clock_1000 = [] { return router::make_fn_clock([] { return uint64_t{1000}; }); };
    auto publisher = Router::new_with_clock(RouterConfig{}.with_sender("SCHEMA_ORIGIN"), clock_1000());
    Relay relay(RelayConfig{}.with_sender("SCHEMA_RELAY"), clock_1000());
    auto receiver = Router::new_with_clock(RouterConfig{}.with_sender("SCHEMA_RECEIVER"), clock_1000());
    EXPECT_FALSE(routing_config::local_services(relay.core.cfg.role));
    EXPECT_EQ(relay.core.state.lock()->local_services, nullptr);
    CapturedWire publisher_wire;
    publisher->add_side_packed("publisher-to-relay", publisher_wire.handler());
    const auto ingress =
        relay.add_side_packed("relay-upstream", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    CapturedWire relay_wire;
    RelaySideOptions relay_opts{};
    relay_opts.reliable_enabled = true;
    const auto egress = relay.add_side_packed_with_options("relay-shared-downstream", relay_wire.handler(), relay_opts);
    CapturedWire receiver_wire;
    RouterSideOptions receiver_opts{};
    receiver_opts.reliable_enabled = true;
    const auto receiver_side =
        receiver->add_side_packed_with_options("receiver-shared", receiver_wire.handler(), receiver_opts);
    // Actual discovery teaches the original name upstream. Receiver observes
    // two real logical announcers on its shared side; the relay itself has no
    // multi-peer egress hint.
    const DataEndpoint discovery_ep[] = {DataEndpoint::DISCOVERY};
    auto origin_announce = discovery::build_discovery_announce("SCHEMA_ORIGIN", 1000, discovery_ep);
    ASSERT_TRUE(origin_announce.is_ok());
    const auto origin_wire = wire_format::pack_packet(origin_announce.value());
    relay_receive(relay, ingress, origin_wire.span());
    ASSERT_TRUE(receiver->rx_packed_from_side(origin_wire.span(), receiver_side).is_ok());
    auto relay_announce = discovery::build_discovery_announce("SCHEMA_RELAY", 1000, discovery_ep);
    ASSERT_TRUE(relay_announce.is_ok());
    ASSERT_TRUE(
        receiver->rx_packed_from_side(wire_format::pack_packet(relay_announce.value()).span(), receiver_side).is_ok());
    {
        auto st = receiver->state.lock();
        EXPECT_TRUE(receiver->side_has_multiple_announcers_locked(st.get(), receiver_side, 1000));
    }
    {
        auto st = relay.core.state.lock();
        EXPECT_FALSE(relay.core.side_has_multiple_announcers_locked(st.get(), egress, 1000));
    }
    publisher->clear_queues();
    relay.clear_queues();
    receiver->clear_queues();
    publisher_wire.clear();
    relay_wire.clear();
    receiver_wire.clear();

    auto first = discovery::build_discovery_schema("SCHEMA_ORIGIN", 1001);
    auto second = discovery::build_discovery_schema("SCHEMA_ORIGIN", 1002);
    ASSERT_TRUE(first.is_ok());
    ASSERT_TRUE(second.is_ok());
    const uint64_t first_id = first.value().packet_id();
    const uint64_t second_id = second.value().packet_id();
    ASSERT_NE(first_id, second_id);
    for (auto* packet : {&first.value(), &second.value()}) {
        const uint64_t id = packet->packet_id();
        ASSERT_TRUE(publisher->tx(*packet).is_ok());
        relay_receive(relay, ingress, schema_wire(publisher_wire, id));
    }
    const auto retained = history(relay, egress);
    ASSERT_EQ(retained.size(), 2u) << "actual relay output must retain two hop owners";
    EXPECT_EQ((std::vector<uint64_t>{retained[0].second, retained[1].second}),
              (std::vector<uint64_t>{first_id, second_id}));
    const auto first_wire = schema_wire(relay_wire, first_id);
    auto forwarded = wire_format::unpack_packet(first_wire);
    ASSERT_TRUE(forwarded.is_ok());
    EXPECT_EQ(sender_address_u32(forwarded.value().sender()), sender_address_u32("SCHEMA_ORIGIN"));
    EXPECT_NE(sender_address_u32(forwarded.value().sender()), sender_address_u32(relay.sender().view()));
    auto first_info = wire_format::peek_routing_frame_info(first_wire);
    ASSERT_TRUE(first_info.is_ok());
    ASSERT_TRUE(first_info.value().reliable.has_value());
    EXPECT_EQ(first_info.value().reliable->seq, retained[0].first);

    ASSERT_TRUE(receiver->rx_packed_from_side(first_wire, receiver_side).is_ok());
    ASSERT_TRUE(receiver->process_all_queues().is_ok());
    const auto receipt = bound_receipt_wire(receiver_wire, first_id);
    auto decoded = wire_format::unpack_packet(receipt);
    ASSERT_TRUE(decoded.is_ok());
    const uint64_t publisher_hash = Router::sender_hash("SCHEMA_ORIGIN");
    ASSERT_EQ(decoded.value().wire_target_senders().size(), 2u);
    EXPECT_EQ(decoded.value().wire_target_senders()[1], publisher_hash);
    EXPECT_NE(decoded.value().wire_target_senders()[1], Router::sender_hash(relay.sender().view()));

    EXPECT_NE(first_id ^ 1, second_id) << "negative ID must not target the other accepted original";
    // Controlled negative packets use the actual receipt encoder; no retained
    // owner is injected.
    relay_receive(relay, ingress, receipt);
    EXPECT_EQ(history(relay, egress), retained) << "another ingress cannot clear this hop";
    for (const auto& wrong : {synthetic_receipt(*receiver, first_id, Router::sender_hash("WRONG_ORIGINAL_PUBLISHER")),
                              synthetic_receipt(*receiver, first_id ^ 1, publisher_hash)}) {
        relay_receive(relay, egress, wrong);
        EXPECT_EQ(history(relay, egress), retained) << "wrong publisher/ID is not completion";
    }
    relay_receive(relay, egress, receipt);
    EXPECT_EQ(history(relay, egress), (std::vector<std::pair<uint32_t, uint64_t>>{retained[1]}))
        << "exact receipt clears only first relay-owned hop";
    relay_receive(relay, egress, receipt);
    EXPECT_EQ(history(relay, egress), (std::vector<std::pair<uint32_t, uint64_t>>{retained[1]}))
        << "duplicate receipt cannot clear another original";
    ASSERT_TRUE(receiver->rx_packed_from_side(schema_wire(relay_wire, second_id), receiver_side).is_ok());
    ASSERT_TRUE(receiver->process_all_queues().is_ok());
    relay_receive(relay, egress, bound_receipt_wire(receiver_wire, second_id));
    EXPECT_TRUE(history(relay, egress).empty());
    EXPECT_EQ(relay.core.state.lock()->local_services, nullptr);
}

#endif  // SEDSNET_FEATURE_STD
