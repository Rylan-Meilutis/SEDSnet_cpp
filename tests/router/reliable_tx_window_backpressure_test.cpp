// Port of upstream src/tests/reliable_tx_window_backpressure.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

std::string b(bool v) { return v ? "true" : "false"; }

void check_window_credit(bool ordered, bool packed, bool route_churn) {
    test::ensure_common_test_schema();
    // Upstream registers the same names for both route_churn values; a second
    // registration of an existing name returns it again.
    DataEndpoint remote =
        config::register_endpoint_with_description("WINDOW_REMOTE_" + b(ordered) + "_" + b(packed), "", false).value();
    DataEndpoint local =
        config::register_endpoint_with_description("WINDOW_LOCAL_" + b(ordered) + "_" + b(packed), "", false).value();
    const DataEndpoint eps[2] = {remote, local};
    DataType ty = config::register_data_type_with_description(
                      "WINDOW_ACCEPTED_BATCH_" + b(ordered) + "_" + b(packed), "",
                      MessageElement::Static(44, MessageDataType::UInt8, MessageClass::Data), eps,
                      ordered ? ReliableMode::Ordered : ReliableMode::Unordered, 0)
                      .value();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto time = std::make_shared<std::atomic<uint64_t>>(1000);
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(local, [hits](const Packet&) -> Result<void> {
        hits->fetch_add(1);
        return Ok();
    }));
    auto node = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("publisher"),
                                       manual_clock(time));
    auto wanted = std::make_shared<std::atomic<uint64_t>>(0);
    auto output = std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
    RouterSideId side = node->add_side_packed("CAN", [wanted, output, ty](std::span<const uint8_t> bytes) -> Result<void> {
        auto env = wire_format::peek_routing_envelope(bytes);
        auto id = wire_format::packet_id_from_wire(bytes);
        if (env.is_ok() && env.value().ty == ty && id.is_ok() && id.value() == wanted->load()) {
            std::lock_guard<std::mutex> g(output->first);
            output->second.emplace_back(bytes.begin(), bytes.end());
        }
        return Ok();
    });
    auto output_len = [&] {
        std::lock_guard<std::mutex> g(output->first);
        return output->second.size();
    };
    node->clear_queues();
    uint64_t owner = Router::sender_hash("sink");
    {
        auto st = node->state.lock();
        DiscoverySideState& route = st->discovery_routes.get_mut()[side];
        auto sink = std::make_unique<DiscoverySenderState>();
        sink->last_seen_ms = 1000;
        sink->advertised_address = packet::sender_address_u32("sink");
        sink->reachable = {remote};
        sink->advertised_reachable = {remote};
        sink->topology_boards = std::make_shared<std::vector<discovery::TopologyBoardNode>>(
            std::vector<discovery::TopologyBoardNode>{{"sink", {remote}, {}, {}}});
        sink->has_full_topology = true;
        sink->has_schema = true;
        route.announcers.insert_or_assign("sink", std::move(sink));
        Router::recompute_discovery_side_state(route);
    }
    const size_t window = std::max<size_t>(config::runtime_reliable_max_end_to_end_pending(), 1);
    std::vector<uint64_t> predecessors;
    for (size_t n = 0; n < window; ++n) {
        const uint64_t owners[1] = {owner};
        Packet packet = Packet::new_with_wire_contract(ty, eps, "publisher", n + 1, static_cast<uint16_t>(n + 1),
                                                       filled(44, 1), std::nullopt,
                                                       SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(owners)))
                            .value();
        predecessors.push_back(packet.packet_id());
        ASSERT_TRUE(node->register_end_to_end_reliable_tx(RouterItem::from_packet(packet),
                                                          std::map<uint64_t, RouterSideId>{{owner, side}})
                        .is_ok());
    }
    ASSERT_EQ(node->state.lock()->end_to_end_reliable_tx.size(), window);
    // The frozen retry must keep the canonical logical identity even when
    // callers supplied duplicate endpoints in a different order.
    const DataEndpoint dup_eps[3] = {local, remote, local};
    Packet packet = Packet::make(ty, dup_eps, "publisher", 10000, filled(44, 42)).value();
    uint64_t id = packet.packet_id();
    wanted->store(id);
    ASSERT_TRUE(node->should_route_remote(RouterItem::from_packet(packet), std::nullopt).value());
    if (packed) {
        ASSERT_TRUE(node->tx_packed_queue(wire_format::pack_packet(packet)).is_ok());
    } else {
        ASSERT_TRUE(node->tx_queue(packet).is_ok());
    }
    ASSERT_TRUE(node->process_tx_queue().is_ok())
        << "accepted queued data must wait for an ACK, not be lost when the reliable window is full";
    ASSERT_EQ(hits->load(), 1u);
    ASSERT_EQ(output_len(), 0u);
    ASSERT_EQ(node->state.lock()->transmit_queue.len(), 1u);
    ASSERT_FALSE(node->state.lock()->recent_rx.contains(id));
    if (route_churn) {
        auto st = node->state.lock();
        DiscoverySideState& route = st->discovery_routes.get_mut().at(side);
        auto newcomer = std::make_unique<DiscoverySenderState>(*route.announcers.at("sink"));
        newcomer->advertised_address = packet::sender_address_u32("new_sink");
        newcomer->topology_boards = std::make_shared<std::vector<discovery::TopologyBoardNode>>(
            std::vector<discovery::TopologyBoardNode>{{"new_sink", {remote}, {}, {}}});
        route.announcers.insert_or_assign("new_sink", std::move(newcomer));
        Router::recompute_discovery_side_state(route);
    }
    auto release = [&](uint64_t oldest) {
        const uint64_t contract[2] = {owner, Router::sender_hash("publisher")};
        Packet ack = Packet::new_with_wire_contract(DataType::RELIABLE_ACK,
                                                    message_meta(DataType::RELIABLE_ACK).endpoints_ref(), "E2EACK:sink",
                                                    1000, 1, le_u64(oldest), std::nullopt,
                                                    SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(contract)))
                         .value();
        ASSERT_TRUE(node->rx_from_side(ack, side).is_ok());
        time->store(1002);
        ASSERT_TRUE(node->process_tx_queue().is_ok());
    };
    release(predecessors[0]);
    if (ordered) {
        ASSERT_EQ(output_len(), 0u) << "ordered tail must wait for every earlier unconfirmed packet";
        for (size_t i = 1; i < predecessors.size(); ++i) release(predecessors[i]);
    }
    ASSERT_EQ(hits->load(), 1u) << "retry cannot reapply a local actuator or variable handler";
    {
        auto st = node->state.lock();
        auto it = st->end_to_end_reliable_tx.find(id);
        ASSERT_NE(it, st->end_to_end_reliable_tx.end());
        std::vector<uint64_t> keys;
        for (const auto& [k, v] : it->second->pending_destinations) keys.push_back(k);
        ASSERT_EQ(keys, std::vector<uint64_t>{owner})
            << "route discovery must not add receipt owners outside the frozen wire cohort";
    }
    {
        std::lock_guard<std::mutex> g(output->first);
        ASSERT_EQ(output->second.size(), 1u);
        ASSERT_EQ(wire_format::packet_id_from_wire(output->second[0]).value(), id);
    }
    ASSERT_EQ(node->state.lock()->end_to_end_reliable_tx.count(id), 1u)
        << "ordered=" << ordered << " packed=" << packed;
}

TEST(ReliableTxWindowBackpressure,
     AcceptedQueuedReliablePacketWaitsForWindowCreditWithoutRepeatingLocalHandler) {
    for (bool ordered : {false, true}) {
        for (bool packed : {false, true}) {
            for (bool route_churn : {false, true}) {
                SCOPED_TRACE("ordered=" + b(ordered) + " packed=" + b(packed) + " churn=" + b(route_churn));
                check_window_credit(ordered, packed, route_churn);
            }
        }
    }
}

TEST(ReliableTxWindowBackpressure, AcceptedHopReliableQueueWaitsForAckCredit) {
    for (bool ordered : {false, true}) {
        for (bool packed : {false, true}) {
            test::ensure_common_test_schema();
            DataEndpoint ep =
                config::register_endpoint_with_description("HOP_WINDOW_" + b(ordered) + "_" + b(packed), "", false)
                    .value();
            const DataEndpoint eps[1] = {ep};
            DataType ty = config::register_data_type_with_description(
                              "HOP_BATCH_" + b(ordered) + "_" + b(packed), "",
                              MessageElement::Static(44, MessageDataType::UInt8, MessageClass::Data), eps,
                              ordered ? ReliableMode::Ordered : ReliableMode::Unordered, 0)
                              .value();
            auto time = std::make_shared<std::atomic<uint64_t>>(1000);
            auto hits = std::make_shared<std::atomic<size_t>>(0);
            std::vector<EndpointHandler> handlers;
            handlers.push_back(EndpointHandler::new_packet_handler(ep, [hits](const Packet&) -> Result<void> {
                hits->fetch_add(1);
                return Ok();
            }));
            auto node = Router::new_with_clock(RouterConfig::make(std::move(handlers)), manual_clock(time));
            auto wanted = std::make_shared<std::atomic<uint64_t>>(0);
            auto frames = std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
            RouterSideOptions opts;
            opts.reliable_enabled = true;
            opts.header_template_enabled = false;
            RouterSideId side = node->add_side_packed_with_options(
                "CAN",
                [wanted, frames](std::span<const uint8_t> bytes) -> Result<void> {
                    auto id = wire_format::packet_id_from_wire(bytes);
                    if (id.is_ok() && id.value() == wanted->load()) {
                        std::lock_guard<std::mutex> g(frames->first);
                        frames->second.emplace_back(bytes.begin(), bytes.end());
                    }
                    return Ok();
                },
                opts);
            auto frames_len = [&] {
                std::lock_guard<std::mutex> g(frames->first);
                return frames->second.size();
            };
            node->clear_queues();
            for (size_t n = 0; n < config::runtime_reliable_max_pending(); ++n) {
                Packet packet = Packet::make(ty, eps, "source", n + 1, filled(44, 1)).value();
                ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(packet), false).is_ok());
            }
            Packet packet = Packet::make(ty, eps, "source", 10000, filled(44, 42)).value();
            uint64_t id = packet.packet_id();
            wanted->store(id);
            RouterItem data = packed ? RouterItem::from_packed(
                                           shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet)))
                                     : RouterItem::from_packet(packet);
            ASSERT_TRUE(node->tx_queue_item_with_flags(RouterTxItem::ToSide{std::nullopt, side, std::move(data)}, false)
                            .is_ok());
            ASSERT_TRUE(node->process_tx_queue().is_ok())
                << "hop history pressure must preserve an accepted queue item";
            ASSERT_EQ(frames_len(), 0u);
            ASSERT_EQ(hits->load(), 1u);
            ASSERT_EQ(node->state.lock()->transmit_queue.len(), 1u);
            ASSERT_TRUE(node->rx_packed_queue_from_side(wire_format::pack_reliable_ack("sink", ty, 1000, 1).span(), side)
                            .is_ok());
            time->store(1002);
            ASSERT_TRUE(node->process_tx_queue().is_ok());
            ASSERT_EQ(frames_len(), 1u);
            ASSERT_EQ(hits->load(), 1u);
            ASSERT_EQ(node->state.lock()->reliable_tx.at({side, ty.as_u32()}).sent.size(),
                      config::runtime_reliable_max_pending());
        }
    }
}

TEST(ReliableTxWindowBackpressure, AttachingAContractPreservesAnExistingPacketOrPackedCohort) {
    test::ensure_common_test_schema();
    DataEndpoint ep = DataEndpoint::named("RADIO");
    DataType ty = DataType::named("GPS_DATA");
    uint64_t owner = Router::sender_hash("original_owner");
    MessageElement shape = MessageElement::Static(12, MessageDataType::UInt8, MessageClass::Data);
    const DataEndpoint eps[1] = {ep};
    const uint64_t owners[1] = {owner};
    Packet packet = Packet::new_with_wire_contract(ty, eps, "publisher", 1000, 1, filled(12, 0), shape,
                                                   SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(owners)))
                        .value();
    uint64_t id = packet.packet_id();
    auto r = Router::make(RouterConfig::make({}));
    for (bool packed : {false, true}) {
        RouterItem item = packed ? RouterItem::from_packed(
                                       shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet)))
                                 : RouterItem::from_packet(packet);
        const uint64_t new_owner[1] = {Router::sender_hash("new_owner")};
        RouterItem attached = r->attach_wire_contract_to_item(std::move(item), new_owner).value();
        const router::SharedBytes* bytes = attached.as_packed();
        ASSERT_NE(bytes, nullptr) << "expected canonical wire";
        auto env = wire_format::peek_routing_envelope(bytes->span()).value();
        ASSERT_EQ(env.target_senders(), std::vector<uint64_t>{owner});
        ASSERT_EQ(wire_format::packet_id_from_wire(bytes->span()).value(), id);
        ASSERT_EQ(env.wire_shape, std::optional<MessageElement>(shape));
    }
}

}  // namespace
