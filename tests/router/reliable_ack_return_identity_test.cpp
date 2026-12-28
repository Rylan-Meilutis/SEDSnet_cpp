// Port of upstream src/tests/ack_return_identity.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../unit/side_transport_test_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;
using sedsnet::test::test_compact_frame;
using sedsnet::test::wrap_side_transport_frame;

struct Frames {
    std::mutex m;
    std::vector<std::vector<uint8_t>> v;
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> g(m);
        return v;
    }
    void clear() {
        std::lock_guard<std::mutex> g(m);
        v.clear();
    }
    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> g(m);
        v.emplace_back(b.begin(), b.end());
    }
};

auto ok_sink = [](std::span<const uint8_t>) { return Ok(); };

std::unique_ptr<Clock> fixed(uint64_t t) {
    return make_fn_clock([t] { return t; });
}

/// Upstream's `#[cfg(test)] Router::note_reliable_return_route`: acquire and
/// immediately retire the admission lease.
bool note_reliable_return_route(const Router& router, RouterSideId side, uint64_t packet_id) {
    auto guard = router.begin_reliable_local_admission(side, packet_id);
    return guard.is_ok() && guard.value().has_value();
}

/// Upstream's `#[cfg(test)] Router::queue_end_to_end_reliable_ack`.
Result<void> queue_end_to_end_reliable_ack(const Router& router, const Packet& pkt, bool called_from_queue) {
    return router.queue_end_to_end_reliable_ack_for_packet_id(pkt.packet_id(), pkt.sender(), called_from_queue);
}

bool same_bytes(std::span<const uint8_t> a, std::span<const uint8_t> b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

bool payload_is(std::span<const uint8_t> payload, uint64_t id) {
    if (payload.size() != 8) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (payload[i] != static_cast<uint8_t>(id >> (8 * i))) return false;
    }
    return true;
}

std::vector<SharedBytes> collect(side_transport::SideTransportFrames frames) {
    std::vector<SharedBytes> out;
    while (auto f = frames.next()) out.push_back(std::move(*f));
    return out;
}

SharedBytes to_router_bytes(const sedsnet::SharedSlice<uint8_t>& raw) { return shared_bytes::convert<SharedBytes>(raw); }

DataType register_u8(std::string_view name, std::string_view description, DataEndpoint ep, ReliableMode mode,
                     uint8_t priority, size_t count = 1) {
    auto ty = config::register_data_type_with_description(
        name, description, MessageElement::Static(count, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), mode, priority);
    if (ty.is_err()) std::abort();
    return ty.value();
}

Packet make_packet(DataType ty, std::span<const DataEndpoint> eps, std::string_view sender, uint64_t ts,
                   sedsnet::SharedSlice<uint8_t> payload) {
    auto p = Packet::make(ty, eps, sender, ts, std::move(payload));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

Packet announce(std::string_view who, uint64_t at, std::span<const DataEndpoint> eps) {
    auto p = discovery::build_discovery_announce(who, at, eps);
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

RouterSideOptions small_p2p(size_t max_frame) {
    return RouterSideOptions().with_small_packet_transport(max_frame).with_point_to_point();
}

TEST(ReliableAckReturnIdentity, CompletedProxyRetryReplaysReceiptWithoutReopeningChildCohort) {
    sedsnet::test::ensure_common_test_schema();
    DataEndpoint endpoint = DataEndpoint::named("RADIO");
    DataType ty = register_u8("PROXY_COMPLETION_RETRY", "", endpoint, ReliableMode::Ordered, 16);
    const std::pair<bool, bool> cases[] = {{false, false}, {true, false}, {false, true}, {true, true}};
    for (auto [relay, expire_incomplete] : cases) {
        RouterConfig cfg = relay ? RouterConfig::relay() : RouterConfig::make({});
        auto node = Router::new_with_clock(cfg.with_sender("BRIDGE"), fixed(1000));
        RouterSideId ingress = node->add_side_packed("upstream", ok_sink);
        RouterSideId downstream = node->add_side_packed("children", ok_sink);
        node->clear_queues();
        uint64_t publisher = Router::sender_hash("PUBLISHER");
        uint64_t bridge = Router::sender_hash("BRIDGE");
        uint64_t owners[2] = {Router::sender_hash("READER_A"), Router::sender_hash("READER_B")};
        const uint64_t contract[1] = {bridge};
        const uint8_t seven[1] = {7};
        auto packet = Packet::new_with_wire_contract(ty, std::span<const DataEndpoint>(&endpoint, 1), "PUBLISHER", 1, 1,
                                                     bytes_of(seven), std::nullopt,
                                                     SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(contract)));
        ASSERT_TRUE(packet.is_ok());
        RouterItem item = RouterItem::from_packed(to_router_bytes(wire_format::pack_packet(packet.value())));
        uint64_t id = Router::get_hash(item);
        (void)note_reliable_return_route(*node, ingress, id);
        std::map<uint64_t, RouterSideId> dests{{owners[0], downstream}, {owners[1], downstream}};
        ASSERT_TRUE(node->register_end_to_end_reliable_tx(item, dests).is_ok());
        node->state.lock()->reliable_return_routes.at(id).upstream_contract = std::make_pair(id, publisher);
        auto receipt = [&](uint64_t owner) {
            const uint64_t targets[2] = {owner, bridge};
            auto p = Packet::new_with_wire_contract(DataType::RELIABLE_ACK,
                                                    message_meta(DataType::RELIABLE_ACK).endpoints_ref(),
                                                    "E2EACK:READER", 2, 3, le_u64(id), std::nullopt,
                                                    SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(targets)));
            if (p.is_err()) std::abort();
            return std::move(p).value();
        };
        auto handled = [&](uint64_t owner) {
            auto r = node->handle_internal_reliable_packet(receipt(owner), downstream, true);
            return r.is_ok() && r.value();
        };
        EXPECT_TRUE(handled(owners[0]));
        EXPECT_EQ(node->state.lock()->end_to_end_reliable_tx.at(id)->pending_destinations.size(), 1u);
        EXPECT_EQ(node->state.lock()->transmit_queue.len(), 0u) << "one child receipt must not complete a cohort";
        EXPECT_FALSE(node->state.lock()->reliable_return_routes.at(id).delivery_completed);
        if (expire_incomplete) {
            node->state.lock()->end_to_end_reliable_tx.erase(id);
            EXPECT_TRUE(handled(owners[1]));
            EXPECT_FALSE(node->state.lock()->reliable_return_routes.at(id).delivery_completed)
                << "an expired incomplete cohort is not evidence of delivery";
            EXPECT_EQ(node->state.lock()->transmit_queue.len(), 0u);
            continue;
        }
        EXPECT_TRUE(handled(owners[1]));
        EXPECT_EQ(node->state.lock()->end_to_end_reliable_tx.count(id), 0u);
        // Lose the aggregate receipt and churn the ordinary RX dedupe cache.
        node->clear_queues();
        node->state.lock()->recent_rx.clear();
        EXPECT_TRUE(note_reliable_return_route(*node, ingress, id));
        auto cleared = node->clear_intermediate_hop_targets(item, true);
        ASSERT_TRUE(cleared.is_ok());
        EXPECT_FALSE(cleared.value().has_value())
            << "a completed proxy retry must replay its aggregate receipt instead of reopening downstream delivery "
               "(relay="
            << relay << ")";
        EXPECT_EQ(node->state.lock()->end_to_end_reliable_tx.count(id), 0u);
        EXPECT_EQ(node->state.lock()->transmit_queue.len(), 1u);
        // Late duplicate child receipts stay consumed by the retained alias.
        EXPECT_TRUE(handled(owners[1]));
        EXPECT_EQ(node->state.lock()->transmit_queue.len(), 1u);
    }
}

TEST(ReliableAckReturnIdentity, ZeroTemplateCapacityDoesNotRetainTimestampEntries) {
    sedsnet::test::ensure_common_test_schema();
    DataType ty = register_u8("ROUTER_ZERO_TEMPLATE_CAPACITY", "", DataEndpoint::named("RADIO"), ReliableMode::None, 1);
    auto tx = Router::make(RouterConfig());
    auto rx = Router::make(RouterConfig());
    RouterSideOptions opts = small_p2p(0);
    opts.max_side_transport_templates = 0;
    RouterSideId a = tx->add_side_packed_with_options("wire", ok_sink, opts);
    RouterSideId b = rx->add_side_packed_with_options("wire", ok_sink, opts);
    DataEndpoint radio = DataEndpoint::named("RADIO");
    for (uint64_t index = 0; index < 32; ++index) {
        Packet packet = make_packet(ty, std::span<const DataEndpoint>(&radio, 1), "PEER" + std::to_string(index), index,
                                    filled(1, 0));
        sedsnet::SharedSlice<uint8_t> raw = wire_format::pack_packet(packet);
        auto frames = tx->encode_side_transport_frames(a, opts, to_router_bytes(raw));
        ASSERT_TRUE(frames.is_ok());
        auto list = collect(std::move(frames).value());
        auto decoded = rx->decode_side_transport_frame(b, list[0].span());
        ASSERT_TRUE(decoded.is_ok() && decoded.value().has_value());
        EXPECT_TRUE(same_bytes(decoded.value()->span(), raw.span()));
    }
    {
        auto st = tx->state.lock();
        EXPECT_TRUE(st->side_transport.at(a)->tx_template_ids.empty());
        EXPECT_TRUE(st->side_transport.at(a)->tx_last_timestamps.empty())
            << "disabled compression must not leak one timestamp entry per header";
    }
    auto st = rx->state.lock();
    EXPECT_EQ(st->side_transport.at(b)->rx_template_count(), 0u);
    EXPECT_TRUE(st->side_transport.at(b)->rx_last_timestamps.empty())
        << "zero-capacity RX must not retain timestamps without templates";
}

TEST(ReliableAckReturnIdentity, ReliableControlSurvivesAMissingCompactDictionary) {
    sedsnet::test::ensure_common_test_schema();
    DataType status = register_u8("ROUTER_RELIABLE_HEADER_RECOVERY", "ordered status header recovery",
                                  DataEndpoint::named("RADIO"), ReliableMode::Ordered, 200, 2);
    for (DataType ty :
         {DataType::RELIABLE_ACK, DataType::RELIABLE_PARTIAL_ACK, DataType::RELIABLE_PACKET_REQUEST, status}) {
        auto tx = Router::make(RouterConfig());
        auto rx = Router::make(RouterConfig());
        RouterSideOptions opts = small_p2p(0);
        RouterSideId a = tx->add_side_packed_with_options("wire", ok_sink, opts);
        RouterSideId b = rx->add_side_packed_with_options("wire", ok_sink, opts);
        Packet packet =
            make_packet(ty, message_meta(ty).endpoints_ref(), "GS", 100, filled(get_needed_message_size(ty), 0));
        sedsnet::SharedSlice<uint8_t> raw = wire_format::pack_packet(packet);
        ASSERT_TRUE(tx->encode_side_transport_frames(a, opts, to_router_bytes(raw)).is_ok());
        // Lose the initial header (or restart the receiver), then send control.
        auto frames = tx->encode_side_transport_frames(a, opts, to_router_bytes(raw));
        ASSERT_TRUE(frames.is_ok());
        auto list = collect(std::move(frames).value());
        auto decoded = rx->decode_side_transport_frame(b, list[0].span());
        ASSERT_TRUE(decoded.is_ok() && decoded.value().has_value());
        EXPECT_TRUE(same_bytes(decoded.value()->span(), raw.span()))
            << "reliability control cannot depend on a possibly lost template";
        EXPECT_TRUE(tx->state.lock()->side_transport.at(a)->tx_template_ids.empty())
            << "self-describing reliable frames must not retain unused TX templates";
        EXPECT_EQ(rx->state.lock()->side_transport.at(b)->rx_template_count(), 0u)
            << "self-describing reliable frames must not consume the RX dictionary";
    }
}

void check_restarting_peer_header(bool schema_request) {
    sedsnet::test::ensure_common_test_schema();
    DataType ty = DataType::try_named("ROUTER_RESTART_BEST_EFFORT")
                      .value_or(DataType{});
    if (!DataType::try_named("ROUTER_RESTART_BEST_EFFORT")) {
        ty = register_u8("ROUTER_RESTART_BEST_EFFORT", "", DataEndpoint::named("RADIO"), ReliableMode::None, 1, 12);
    }
    auto tx = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(100));
    RouterSideOptions opts = small_p2p(0);
    RouterSideId side = tx->add_side_packed_with_options("uart", ok_sink, opts);
    RouterSideId unrelated = tx->add_side_packed_with_options("radio", ok_sink, opts);
    DataEndpoint endpoint = DataEndpoint::named("RADIO");
    ASSERT_TRUE(tx->rx_from_side(announce("GS", 1, std::span<const DataEndpoint>(&endpoint, 1)), side).is_ok());
    Packet packet = make_packet(ty, std::span<const DataEndpoint>(&endpoint, 1), "AB", 50, filled(12, 0));
    auto encode = [&](RouterSideId s) {
        auto frames = tx->encode_side_transport_frames(s, opts, to_router_bytes(wire_format::pack_packet(packet)));
        EXPECT_TRUE(frames.is_ok());
        return collect(std::move(frames).value());
    };
    // The peer knew this template before its process restarted.
    auto initial = encode(side);
    {
        auto d = tx->decode_side_transport_frame(side, initial[0].span());
        ASSERT_TRUE(d.is_ok() && d.value().has_value());
    }
    (void)encode(unrelated);
    auto restarted = Router::make(RouterConfig());
    RouterSideId rx_side = restarted->add_side_packed_with_options("uart", ok_sink, opts);
    auto request = schema_request ? discovery::build_discovery_schema_request("GS", 2)
                                  : discovery::build_discovery_topology_request("GS", 2);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(tx->rx_from_side(request.value(), side).is_ok());
    auto frames = encode(side);
    {
        auto d = restarted->decode_side_transport_frame(rx_side, frames[0].span());
        ASSERT_TRUE(d.is_ok());
        EXPECT_TRUE(d.value().has_value())
            << "a peer requesting discovery must receive a self-describing application header immediately";
    }
    EXPECT_EQ(tx->state.lock()->side_transport.at(side)->rx_template_count(), 1u)
        << "incoming dictionaries must survive a transmit refresh";
    auto unrelated_frames = encode(unrelated);
    auto empty = Router::make(RouterConfig());
    RouterSideId empty_side = empty->add_side_packed_with_options("wire", ok_sink, opts);
    auto d = empty->decode_side_transport_frame(empty_side, unrelated_frames[0].span());
    ASSERT_TRUE(d.is_ok());
    EXPECT_FALSE(d.value().has_value()) << "unrelated links must keep their existing compact dictionary";
}

TEST(ReliableAckReturnIdentity, RestartingPeerDiscoveryRequestRefreshesNextApplicationHeader) {
    for (bool schema_request : {false, true}) check_restarting_peer_header(schema_request);
}

TEST(ReliableAckReturnIdentity, ReliableMissingRouteIsAnErrorAndSamePacketCanRetryAfterDiscovery) {
    sedsnet::test::ensure_common_test_schema();
    DataEndpoint destination = DataEndpoint::named("RADIO");
    DataType ty = register_u8("NO_ROUTE_RETRY_TEST", "reliable route recovery", destination, ReliableMode::Ordered, 200);
    auto received = std::make_shared<std::atomic<uint32_t>>(0);
    auto router = Router::make(RouterConfig());
    RouterSideId side = router->add_side_packet("can", [received](const Packet&) {
        received->fetch_add(1);
        return Ok();
    });
    DataEndpoint sd = DataEndpoint::named("SD_CARD");
    ASSERT_TRUE(router->rx_from_side(announce("PEER", 1, std::span<const DataEndpoint>(&sd, 1)), side).is_ok());
    const uint8_t one[1] = {1};
    Packet packet = make_packet(ty, std::span<const DataEndpoint>(&destination, 1), "VB", 42, bytes_of(one));
    EXPECT_TRUE(router->tx(packet).is_err()) << "a missing remote route must not masquerade as successful delivery";
    EXPECT_EQ(received->load(), 0u);
    ASSERT_TRUE(
        router->rx_from_side(announce("PEER", 2, std::span<const DataEndpoint>(&destination, 1)), side).is_ok());
    ASSERT_TRUE(router->tx(packet).is_ok());
    EXPECT_EQ(received->load(), 1u) << "failed submission must not poison duplicate tracking";
}

TEST(ReliableAckReturnIdentity, DiscoveryRefreshSurvivesAMissedTransportTemplate) {
    sedsnet::test::ensure_common_test_schema();
    auto tx = Router::make(RouterConfig());
    auto rx = Router::make(RouterConfig());
    RouterSideOptions opts = small_p2p(512);
    RouterSideId tx_side = tx->add_side_packed_with_options("can", ok_sink, opts);
    RouterSideId rx_side = rx->add_side_packed_with_options("can", ok_sink, opts);
    for (uint64_t timestamp : {uint64_t{1000}, uint64_t{6000}}) {
        Packet packet = announce("GB", timestamp, {});
        auto frames = tx->encode_side_transport_frames(tx_side, opts, to_router_bytes(wire_format::pack_packet(packet)));
        ASSERT_TRUE(frames.is_ok());
        auto list = collect(std::move(frames).value());
        if (timestamp == 1000) continue;
        auto decoded = rx->decode_side_transport_frame(rx_side, list[0].span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded.value().has_value()) << "discovery must bootstrap without a dictionary";
    }
}

TEST(ReliableAckReturnIdentity, CompactLossMustNotChangePacketIdentity) {
    sedsnet::test::ensure_common_test_schema();
    auto tx = Router::new_with_clock(RouterConfig::make({}).with_sender("VB"), fixed(0));
    auto rx = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), fixed(0));
    RouterSideOptions opts = small_p2p(0);
    RouterSideId a = tx->add_side_packed_with_options("wire", ok_sink, opts);
    RouterSideId b = rx->add_side_packed_with_options("wire", ok_sink, opts);
    DataEndpoint radio = DataEndpoint::named("RADIO");
    const uint64_t stamps[3] = {10000, 10010, 10020};
    for (size_t index = 0; index < 3; ++index) {
        uint64_t timestamp = stamps[index];
        Packet pkt = make_packet(DataType::named("GPS_DATA"), std::span<const DataEndpoint>(&radio, 1), "VB", timestamp,
                                 filled(12, 0));
        sedsnet::SharedSlice<uint8_t> raw = wire_format::pack_packet(pkt);
        auto frames = tx->encode_side_transport_frames(a, opts, to_router_bytes(raw));
        ASSERT_TRUE(frames.is_ok());
        auto list = collect(std::move(frames).value());
        ASSERT_EQ(list.size(), 1u);
        if (index == 1) continue;  // One valid datagram is lost in transit.
        auto received = rx->decode_side_transport_frame(b, list[0].span());
        ASSERT_TRUE(received.is_ok() && received.value().has_value());
        auto unpacked = wire_format::unpack_packet(received.value()->span());
        ASSERT_TRUE(unpacked.is_ok());
        EXPECT_EQ(unpacked.value().timestamp(), timestamp);
        EXPECT_TRUE(same_bytes(received.value()->span(), raw.span())) << "loss must not silently rewrite a later packet";
    }
}

void check_ack_return_identity(const std::string& original_sender) {
    sedsnet::test::ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS").with_reliable_enabled(true), fixed(0));
    auto sent = std::make_shared<Frames>();
    RouterSideId side = router->add_side_packed_with_options(
        "CAN", [sent](std::span<const uint8_t> bytes) {
            sent->push(bytes);
            return Ok();
        },
        RouterSideOptions());
    DataEndpoint endpoint = DataEndpoint::named("RADIO");
    ASSERT_TRUE(router->rx_from_side(announce("AB", 0, std::span<const DataEndpoint>(&endpoint, 1)), side).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    sent->clear();
    Packet packet = make_packet(DataType::named("GPS_DATA"), std::span<const DataEndpoint>(&endpoint, 1),
                                original_sender, 1, filled(12, 0));
    (void)note_reliable_return_route(*router, side, packet.packet_id());
    ASSERT_TRUE(queue_end_to_end_reliable_ack(*router, packet, true).is_ok());
    size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
    for (size_t index = 0; index < cap; ++index) {
        (void)note_reliable_return_route(*router, side, packet.packet_id() + static_cast<uint64_t>(index) + 1);
    }
    EXPECT_EQ(router->state.lock()->reliable_return_routes.count(packet.packet_id()), 0u);
    ASSERT_TRUE(router->process_all_queues().is_ok());
    std::vector<Packet> acks;
    for (const auto& bytes : sent->snapshot()) {
        auto p = wire_format::unpack_packet(bytes);
        if (p.is_ok() && Router::is_end_to_end_ack_packet(p.value())) acks.push_back(std::move(p).value());
    }
    ASSERT_EQ(acks.size(), 1u) << "ACK must return to AB even after its per-packet return route is evicted";
    EXPECT_EQ(Router::end_to_end_ack_sender_hash(acks[0]), std::optional<uint64_t>(Router::sender_hash("GS")));
    ASSERT_GE(acks[0].wire_target_senders().size(), 2u);
    EXPECT_EQ(acks[0].wire_target_senders()[1], Router::sender_hash("AB"));
}

TEST(ReliableAckReturnIdentity, GeneratedAckKeepsOriginalSenderAfterReturnCacheEviction) {
    check_ack_return_identity("AB");
}

TEST(ReliableAckReturnIdentity, CompactSenderAckReturnsAfterCacheEviction) {
    check_ack_return_identity("@addr:" + std::to_string(packet::sender_address_u32("AB")));
}

bool only_control(size_t additional, size_t largest) { return additional <= 512 && largest <= 160; }

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

TEST(ReliableAckReturnIdentity, WrappedAcksUseReservedHeadroomDuringMemoryPressure) {
    auto rx = Router::make(RouterConfig::make({}));
    RouterSideId b = rx->add_side_packed_with_options("wire", ok_sink, small_p2p(0));
    DataEndpoint disc = DataEndpoint::DISCOVERY;
    Packet packet = make_packet(DataType::RELIABLE_ACK, std::span<const DataEndpoint>(&disc, 1), "GS", 100, filled(8, 0));
    sedsnet::SharedSlice<uint8_t> raw = wire_format::pack_packet(packet);
    // Current senders use canonical ACKs; older peers can still wrap them.
    std::vector<uint8_t> body{1};
    body.insert(body.end(), raw.span().begin(), raw.span().end());
    SharedBytes full = wrap_side_transport_frame(side_transport::SIDE_TRANSPORT_KIND_FULL, body);
    auto tpl = side_transport::extract_side_header_template(raw.span());
    ASSERT_TRUE(tpl.is_ok());
    SharedBytes compact = test_compact_frame(raw.span(), 1, tpl.value().timestamp);
    Packet ordinary_pkt =
        make_packet(DataType::DISCOVERY_SCHEMA, std::span<const DataEndpoint>(&disc, 1), "GS", 101, filled(32, 1));
    sedsnet::SharedSlice<uint8_t> ordinary = wire_format::pack_packet(ordinary_pkt);
    ProbeReset reset;
    memory_admission::set_probe(&only_control);
    EXPECT_TRUE(rx->decode_side_transport_frame(b, ordinary.span()).is_err()) << "ordinary ingress must remain refused";
    for (std::span<const uint8_t> wire : {raw.span(), full.span(), compact.span()}) {
        auto decoded = rx->decode_side_transport_frame(b, wire);
        ASSERT_TRUE(decoded.is_ok() && decoded.value().has_value());
        EXPECT_TRUE(same_bytes(decoded.value()->span(), raw.span()));
        auto p = wire_format::unpack_packet(decoded.value()->span());
        ASSERT_TRUE(p.is_ok());
        EXPECT_EQ(p.value().data_type(), DataType::RELIABLE_ACK);
    }
}

TEST(ReliableAckReturnIdentity, LegacyAckRecoversAfterReturnCacheChurnOnTwoSideBridge) {
    sedsnet::test::ensure_common_test_schema();
    for (bool packed : {false, true}) {
        for (bool extra_side : {false, true}) {
            auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(0));
            auto forwarded = std::make_shared<Frames>();
            RouterSideId uart = router->add_side_packed("uart", [forwarded](std::span<const uint8_t> bytes) {
                forwarded->push(bytes);
                return Ok();
            });
            RouterSideId can = router->add_side_packed("can", ok_sink);
            if (extra_side) (void)router->add_side_packed("other", ok_sink);
            DataEndpoint radio = DataEndpoint::named("RADIO");
            ASSERT_TRUE(router->rx_from_side(announce("GS", 0, std::span<const DataEndpoint>(&radio, 1)), uart).is_ok());
            ASSERT_TRUE(router->process_all_queues().is_ok());
            forwarded->clear();
            const uint64_t packet_id = 1234;
            (void)note_reliable_return_route(*router, uart, packet_id);
            size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
            for (size_t index = 0; index < cap; ++index) {
                (void)note_reliable_return_route(*router, can, 10000 + static_cast<uint64_t>(index));
            }
            EXPECT_EQ(router->state.lock()->reliable_return_routes.count(packet_id), 0u);
            DataEndpoint disc = DataEndpoint::DISCOVERY;
            Packet ack =
                make_packet(DataType::RELIABLE_ACK, std::span<const DataEndpoint>(&disc, 1), "E2EACK:VB", 1, le_u64(packet_id));
            const uint64_t targets[1] = {Router::sender_hash("VB")};
            auto raw = wire_format::pack_packet_with_wire_contract(ack, std::nullopt, std::nullopt, targets);
            ASSERT_TRUE(raw.is_ok());
            if (packed) {
                ASSERT_TRUE(router->rx_packed_from_side(raw.value().span(), can).is_ok());
            } else {
                auto unpacked = wire_format::unpack_packet(raw.value().span());
                ASSERT_TRUE(unpacked.is_ok());
                ASSERT_TRUE(router->rx_from_side(unpacked.value(), can).is_ok());
            }
            ASSERT_TRUE(router->process_all_queues().is_ok());
            size_t count = 0;
            for (const auto& bytes : forwarded->snapshot()) {
                auto p = wire_format::unpack_packet(bytes);
                if (p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK) ++count;
            }
            EXPECT_EQ(count, extra_side ? 0u : 1u) << "recover only an unambiguous bridge path";
        }
    }
}

TEST(ReliableAckReturnIdentity, ReliableDataRetrySurvivesReturnRouteCacheChurn) {
    sedsnet::test::ensure_common_test_schema();
    for (bool packed : {false, true}) {
        auto now = std::make_shared<std::atomic<uint64_t>>(10'000);
        auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), manual_clock(now));
        auto forwarded = std::make_shared<Frames>();
        RouterSideId uart = router->add_side_packed("uart", [forwarded](std::span<const uint8_t> bytes) {
            forwarded->push(bytes);
            return Ok();
        });
        RouterSideId can = router->add_side_packed("can", ok_sink);
        DataEndpoint ep = DataEndpoint::named("RADIO");
        ASSERT_TRUE(router->rx_from_side(announce("GS", 0, std::span<const DataEndpoint>(&ep, 1)), uart).is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
        // Upstream registers this name once per loop iteration.
        auto ty_opt = DataType::try_named("RETURN_CACHE_RETRY_DATA");
        DataType ty = ty_opt ? *ty_opt : register_u8("RETURN_CACHE_RETRY_DATA", "", ep, ReliableMode::Ordered, 200);
        const uint8_t one[1] = {1};
        Packet packet = make_packet(ty, std::span<const DataEndpoint>(&ep, 1), "VB", 1, bytes_of(one));
        const uint64_t targets[1] = {Router::sender_hash("GS")};
        auto raw = wire_format::pack_packet_with_wire_contract(packet, std::nullopt, std::nullopt, targets);
        ASSERT_TRUE(raw.is_ok());
        auto deliver = [&]() {
            if (packed) {
                ASSERT_TRUE(router->rx_packed_from_side(raw.value().span(), can).is_ok());
            } else {
                auto unpacked = wire_format::unpack_packet(raw.value().span());
                ASSERT_TRUE(unpacked.is_ok());
                ASSERT_TRUE(router->rx_from_side(unpacked.value(), can).is_ok());
            }
            ASSERT_TRUE(router->process_all_queues().is_ok());
        };
        auto count = [&]() {
            size_t n = 0;
            for (const auto& b : forwarded->snapshot()) {
                auto p = wire_format::unpack_packet(b);
                if (p.is_ok() && p.value().data_type() == ty) ++n;
            }
            return n;
        };
        deliver();
        EXPECT_EQ(count(), 1u);
        now->fetch_add(config::runtime_reliable_retransmit_ms());
        size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
        for (size_t index = 0; index < cap; ++index) {
            (void)note_reliable_return_route(*router, can, 10000 + static_cast<uint64_t>(index));
        }
        deliver();
        EXPECT_EQ(count(), 2u) << "cache churn must not restart the retry delay";
        deliver();
        EXPECT_EQ(count(), 2u) << "immediate echoes remain suppressed";
    }
}

void queued_radio_receipt_survives_echo(bool churn) {
    sedsnet::test::ensure_common_test_schema();
    DataEndpoint ep = DataEndpoint::named("RADIO");
    auto ty_opt = DataType::try_named("RADIO_QUEUED_ACK_ECHO");
    DataType ty = ty_opt ? *ty_opt : register_u8("RADIO_QUEUED_ACK_ECHO", "", ep, ReliableMode::Ordered, 16);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), manual_clock(now));
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    auto ready = std::make_shared<std::atomic<bool>>(false);
    auto radio_frames = std::make_shared<Frames>();
    RouterSideId radio = router->add_side_packed("radio", [ready, radio_frames](std::span<const uint8_t> wire) -> Result<void> {
        if (!ready->load()) return Err(TelemetryError::Io("side tx busy"));
        radio_frames->push(wire);
        return Ok();
    });
    auto can_frames = std::make_shared<Frames>();
    RouterSideId can = router->add_side_packed("can", [can_frames](std::span<const uint8_t> wire) {
        can_frames->push(wire);
        return Ok();
    });
    router->clear_queues();
    const uint8_t one[1] = {1};
    Packet packet = make_packet(ty, std::span<const DataEndpoint>(&ep, 1), "GS", 123, bytes_of(one));
    uint64_t id = packet.packet_id();
    const uint64_t contract[2] = {Router::sender_hash("RF"), Router::sender_hash("GB")};
    auto attached = router->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)), contract);
    ASSERT_TRUE(attached.is_ok());
    ASSERT_TRUE(attached.value().is_packed()) << "expected canonical wire";
    std::vector<uint8_t> wire(attached.value().as_packed()->span().begin(), attached.value().as_packed()->span().end());
    ASSERT_TRUE(router->rx_packed_queue_from_side(wire, radio).is_ok());
    ASSERT_TRUE(router->process_rx_queue().is_ok());
    // The application update has arrived, but the receipt awaits radio space.
    if (churn) {
        size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
        for (size_t index = 0; index < cap; ++index) {
            (void)note_reliable_return_route(*router, can, 10000 + static_cast<uint64_t>(index));
        }
        EXPECT_EQ(router->state.lock()->reliable_return_routes.count(id), 0u);
    }
    ASSERT_TRUE(router->rx_packed_queue_from_side(wire, can).is_ok());
    ASSERT_TRUE(router->process_rx_queue().is_ok());
    ready->store(true);
    now->store(1);
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    auto is_receipt = [&](const std::vector<uint8_t>& w) {
        auto p = wire_format::unpack_packet(w);
        return p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK && payload_is(p.value().payload(), id);
    };
    auto radio_snapshot = radio_frames->snapshot();
    EXPECT_TRUE(std::any_of(radio_snapshot.begin(), radio_snapshot.end(), is_receipt))
        << "receipt must reach the original radio source";
    if (!churn) {
        auto can_snapshot = can_frames->snapshot();
        EXPECT_FALSE(std::any_of(can_snapshot.begin(), can_snapshot.end(), is_receipt))
            << "a reflected data packet must not steal its ACK return path";
    }
    now->store(config::runtime_reliable_retransmit_ms() + 1);
    ASSERT_TRUE(router->rx_packed_from_side(wire, can).is_ok());
    EXPECT_EQ(router->state.lock()->reliable_return_routes.at(id).side, can)
        << "a timed retry may relearn another path even while the old side stays configured";
    ASSERT_TRUE(router->set_side_egress_enabled(can, false).is_ok());
    ASSERT_TRUE(router->rx_packed_from_side(wire, radio).is_ok());
    EXPECT_EQ(router->state.lock()->reliable_return_routes.at(id).side, radio)
        << "explicitly disabling the original path permits alternate ingress recovery";
}

TEST(ReliableAckReturnIdentity, CanEchoCannotRedirectAQueuedRadioReceipt) { queued_radio_receipt_survives_echo(false); }

TEST(ReliableAckReturnIdentity, QueuedRadioReceiptSurvivesReturnCacheEvictionAndEcho) {
    queued_radio_receipt_survives_echo(true);
}

TEST(ReliableAckReturnIdentity, FinalCommandRetryIsNotRedeliveredAfterTelemetryChurn) {
    sedsnet::test::ensure_common_test_schema();
    DataEndpoint endpoint = DataEndpoint::named("RADIO");
    DataType command = register_u8("FINAL_COMMAND_CHURN_REGRESSION", "", endpoint, ReliableMode::Ordered, 16);
    DataType telemetry = register_u8("FINAL_TELEMETRY_CHURN_REGRESSION", "", endpoint, ReliableMode::None, 16);
    const std::pair<bool, bool> cases[] = {{false, false}, {false, true}, {true, false}, {true, true}};
    for (auto [packed, queued] : cases) {
        auto executions = std::make_shared<std::atomic<size_t>>(0);
        std::vector<EndpointHandler> handlers;
        handlers.push_back(EndpointHandler::new_packet_handler(endpoint, [executions, command](const Packet& packet) {
            if (packet.data_type() == command) executions->fetch_add(1);
            return Ok();
        }));
        auto memory = config::RuntimeMemoryConfig::make(32768, 16, 512, 1.0);
        ASSERT_TRUE(memory.is_ok());
        auto config =
            RouterConfig::make(std::move(handlers)).with_sender("FC").with_reliable_enabled(true).with_memory_config(
                memory.value());
        ASSERT_TRUE(config.is_ok());
        auto router = Router::new_with_clock(std::move(config).value(), fixed(1000));
        RouterSideOptions opts;
        opts.reliable_enabled = false;
        RouterSideId side = router->add_side_packed_with_options("CAN", ok_sink, opts);
        const uint8_t ten[1] = {10};
        Packet first = make_packet(command, std::span<const DataEndpoint>(&endpoint, 1), "GS", 1, bytes_of(ten));
        auto receive = [&](const Packet& packet) -> Result<void> {
            if (packed && queued) return router->rx_packed_queue_from_side(wire_format::pack_packet(packet).span(), side);
            if (packed) return router->rx_packed_from_side(wire_format::pack_packet(packet).span(), side);
            if (queued) return router->rx_queue_from_side(packet, side);
            return router->rx_from_side(packet, side);
        };
        ASSERT_TRUE(receive(first).is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
        for (uint64_t timestamp = 2; timestamp < 66; ++timestamp) {
            ASSERT_TRUE(
                receive(make_packet(telemetry, std::span<const DataEndpoint>(&endpoint, 1), "RF", timestamp, filled(1, 0)))
                    .is_ok());
            ASSERT_TRUE(router->process_all_queues().is_ok());
        }
        ASSERT_TRUE(receive(first).is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
        EXPECT_EQ(executions->load(), 1u) << "a lost receipt and ordinary telemetry must not execute one command twice "
                                             "(packed="
                                          << packed << ", queued=" << queued << ")";
    }
}

}  // namespace
