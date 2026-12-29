// Port of upstream src/tests/relay_restart_transport/memory_pressure.rs:
// relay route and discovery retention under memory pressure
// (relay_restart_transport.rs is a #[cfg(test)] relay_legacy_contracts.rs
// submodule).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../unit/side_transport_test_support.hpp"
#include "memory_admission.hpp"
#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::DiscoverySenderState;
using router::DiscoverySideState;
using side_transport::SIDE_TRANSPORT_KIND_FULL;

std::unique_ptr<router::Clock> fixed_clock(uint64_t t) {
    return router::make_fn_clock([t] { return t; });
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}
relay::PacketHandlerFn ok_packet() {
    return [](const Packet&) -> Result<void> { return Ok(); };
}

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

/// The two live announcers `AB` and `VB` reaching `endpoint`.
DiscoverySideState two_live_routes(DataEndpoint endpoint) {
    DiscoverySideState route;
    route.reachable = {endpoint};
    for (const char* name : {"AB", "VB"}) {
        auto sender = std::make_unique<DiscoverySenderState>();
        sender->last_seen_ms = 1;
        sender->reachable = {endpoint};
        sender->advertised_reachable = {endpoint};
        route.announcers.insert_or_assign(name, std::move(sender));
    }
    return route;
}

discovery::AddressAdvertisement requested_address(const std::string& name, uint32_t address, uint64_t owner_hash) {
    discovery::AddressAdvertisement ad;
    ad.hostname = name;
    ad.address = address;
    ad.requested_address = address;
    ad.mode = discovery::ADDRESS_MODE_REQUESTED;
    ad.state = discovery::ADDRESS_STATE_REQUEST;
    ad.birth_ms = 1;
    ad.owner_hash = owner_hash;
    ad.reachable_endpoints = {DataEndpoint::named("RADIO")};
    ad.link_capabilities = RelaySideOptions{}.link_capabilities();
    return ad;
}

Packet address_packet(std::string_view sender, uint64_t ts, const discovery::AddressAdvertisement& ad) {
    auto p = discovery::build_discovery_address(sender, ts, ad);
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

Packet announce(std::string_view sender, uint64_t ts) {
    auto p = discovery::build_discovery_announce(sender, ts, std::span<const DataEndpoint>());
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

}  // namespace

TEST(RelayRestartMemoryPressure, WrappedAcksUseReservedHeadroomDuringMemoryPressure) {
    Relay rx(fixed_clock(0));
    const auto opts = RelaySideOptions{}.with_small_packet_transport(0).with_point_to_point();
    const auto b = rx.add_side_packed_with_options("wire", ok_tx(), opts);
    const DataEndpoint discovery_ep[] = {DataEndpoint::DISCOVERY};
    auto packet = Packet::make(DataType::RELIABLE_ACK, discovery_ep, "GS", 100, filled(8, 0));
    ASSERT_TRUE(packet.is_ok());
    const auto raw = wire_format::pack_packet(packet.value());
    // Current senders use canonical ACKs; older peers can still wrap them.
    std::vector<uint8_t> body{1};
    body.insert(body.end(), raw.span().begin(), raw.span().end());
    const auto full = test::wrap_side_transport_frame(SIDE_TRANSPORT_KIND_FULL, body);
    auto tmpl = side_transport::extract_side_header_template(raw.span());
    ASSERT_TRUE(tmpl.is_ok());
    const auto compact = test::test_compact_frame(raw.span(), 1, tmpl.value().timestamp);
    auto ordinary_packet = Packet::make(DataType::DISCOVERY_SCHEMA, discovery_ep, "GS", 101, filled(32, 1));
    ASSERT_TRUE(ordinary_packet.is_ok());
    const auto ordinary = wire_format::pack_packet(ordinary_packet.value());
    ProbeReset reset;
    memory_admission::set_probe([](size_t additional, size_t largest) { return additional <= 512 && largest <= 160; });
    EXPECT_TRUE(rx.core.decode_side_transport_frame(b, ordinary.span()).is_err())
        << "ordinary ingress must remain refused";
    for (std::span<const uint8_t> wire : {raw.span(), std::span<const uint8_t>(full), std::span<const uint8_t>(compact)}) {
        auto decoded = rx.core.decode_side_transport_frame(b, wire);
        ASSERT_TRUE(decoded.is_ok());
        ASSERT_TRUE(decoded.value().has_value());
        EXPECT_EQ(to_vec(decoded.value()->span()), to_vec(raw.span()));
        auto unpacked = wire_format::unpack_packet(decoded.value()->span());
        ASSERT_TRUE(unpacked.is_ok());
        EXPECT_EQ(unpacked.value().data_type(), DataType::RELIABLE_ACK);
    }
}

TEST(RelayRestartMemoryPressure, ShortBudgetStillDispatchesRetainedRelayTx) {
    ensure_common_test_schema();
    Relay relay(StepClock::new_box(0, 1));
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    const DataType ty = DataType::named("GPS_DATA");
    const auto side = relay.add_side_packed("output", [sent, ty](std::span<const uint8_t> wire) -> Result<void> {
        auto env = wire_format::peek_routing_envelope(wire);
        if (env.is_ok() && env.value().ty == ty) sent->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    auto packet = Packet::make(ty, eps, "GS", 1, filled(12, 0));
    ASSERT_TRUE(packet.is_ok());
    {
        auto st = relay.core.state.lock();
        ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, side, RouterItem::from_packet(std::move(packet).value()), 255, 0})
                        .is_ok());
    }
    ASSERT_TRUE(relay.process_all_queues_with_timeout(1).is_ok());
    EXPECT_EQ(sent->load(std::memory_order_relaxed), 1u) << "RX budget boundary must not starve retained TX";
}

TEST(RelayRestartMemoryPressure, MalformedDiscoveryPreservesRetainedRelayRoutes) {
    ensure_common_test_schema();
    Relay relay(fixed_clock(1));
    const auto side = relay.add_side_packed("CAN", ok_tx());
    DiscoverySideState route;
    {
        auto sender = std::make_unique<DiscoverySenderState>();
        sender->last_seen_ms = 1;
        sender->advertised_reachable = {DataEndpoint::named("RADIO")};
        route.announcers.insert_or_assign("VB", std::move(sender));
    }
    relay.core.state.lock()->discovery_routes.get_mut().insert_or_assign(side, route);
    const DataEndpoint discovery_ep[] = {DataEndpoint::DISCOVERY};
    auto packet = Packet::make(DataType::DISCOVERY_TIMESYNC_SOURCES, discovery_ep, "VB", 1, filled(4, 0xff));
    ASSERT_TRUE(packet.is_ok());
    EXPECT_TRUE(learn_discovery_item(relay, side, RouterItem::from_packet(std::move(packet).value())).is_err());
    EXPECT_TRUE(relay.core.state.lock()->discovery_routes.get().at(side) == route);
}

TEST(RelayRestartMemoryPressure, DiscoveryGrowthDropsTelemetryBeforeLiveRoutes) {
    ensure_common_test_schema();
    Relay relay(fixed_clock(1));
    const auto side = relay.add_side_packed("CAN", ok_tx());
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const DiscoverySideState route = two_live_routes(endpoint);
    auto st = relay.core.state.lock();
    st->discovery_routes.get_mut().insert_or_assign(side, route);
    ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, side,
                                         RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(filled(512, 0))),
                                         1, 0})
                    .is_ok());
    ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, side,
                                         RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(filled(32, 0))),
                                         255, 0})
                    .is_ok());
    st->memory.max_queue_budget = st->shared_queue_bytes_used();
    // Simulate new discovery metadata arriving while the shared queue is full.
    st->discovery_routes.get_mut().at(side).reachable_timesync_sources.push_back(std::string(128, 'x'));
    const DiscoverySideState expected = st->discovery_routes.get().at(side);
    st->fit_discovery_budget();
    const auto* kept = st->discovery_routes.find(side);
    EXPECT_TRUE(kept != nullptr && *kept == expected) << "a telemetry backlog erased AB and VB routes";
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
    EXPECT_EQ(st->transmit_queue.len(), 1u);
    EXPECT_EQ(st->transmit_queue.lowest_priority([](const TxQueued& item) { return item.priority; }),
              std::optional<uint8_t>(255))
        << "discard low-priority telemetry before control";
}

TEST(RelayRestartMemoryPressure, IncomingRelayPacketCannotEvictTheOnlyLiveRoute) {
    ensure_common_test_schema();
    Relay relay(fixed_clock(1));
    const auto side = relay.add_side_packed("CAN", ok_tx());
    const DiscoverySideState route = two_live_routes(DataEndpoint::named("RADIO"));
    auto st = relay.core.state.lock();
    st->discovery_routes.get_mut().insert_or_assign(side, route);
    st->memory.max_queue_budget = st->shared_queue_bytes_used() + 64;
    EXPECT_TRUE(st->make_shared_queue_room(128, 0, nullptr).is_err());
    const auto* kept = st->discovery_routes.find(side);
    EXPECT_TRUE(kept != nullptr && *kept == route);
}

TEST(RelayRestartMemoryPressure, KnownDiscoverySurvivesSnapshotMemoryPressure) {
    ensure_common_test_schema();
    ManualClock now;
    now.set(1);
    Relay node(RelayConfig{}.with_sender("GB"), now.boxed());
    PacketLog sent;
    const auto side = node.add_side_packet("CAN", sent.handler());
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const auto ad = requested_address("AB", 42, 42);
    ASSERT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(address_packet("AB", 1, ad))).is_ok());
    {
        auto st = node.core.state.lock();
        auto& peer = *st->discovery_routes.get_mut().at(side).announcers.at("AB");
        peer.has_full_topology = true;
        peer.has_schema = true;
        auto& throttle = st->discovery_side_throttle[side];
        throttle.set_has_sent_full(true);
        throttle.next_ping_ms = 0;
    }
    ProbeReset reset;
    memory_admission::set_probe([](size_t additional, size_t) { return additional < 2048; });
    for (uint64_t ms = 5'000; ms <= 300'000; ms += 5'000) {
        now.set(ms);
        // A restart request invalidates the TX baseline. A refused full reply
        // must not disable small liveness traffic for the rest of the run.
        if (ms == 150'000) {
            node.core.state.lock()->discovery_side_throttle[side].set_has_sent_full(false);
        }
        ASSERT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(address_packet("AB", ms, ad))).is_ok());
        ASSERT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(announce("AB", ms))).is_ok());
        ASSERT_TRUE(node.core.queue_discovery_announce(false, true).is_ok());
        ASSERT_TRUE(node.process_tx_queue().is_ok());
        auto st = node.core.state.lock();
        const auto& peer = *st->discovery_routes.get().at(side).announcers.at("AB");
        EXPECT_EQ(peer.last_seen_ms, ms);
        EXPECT_EQ(peer.advertised_reachable, std::vector<DataEndpoint>{endpoint});
    }
    {
        const auto packets = sent.snapshot();
        EXPECT_TRUE(!packets.empty() && packets.back().timestamp() >= 295'000)
            << "a refused restart baseline must not permanently stop keepalives";
        size_t pings = 0;
        bool all_announce = true;
        for (const auto& pkt : packets) {
            pings += pkt.data_type() == DataType::DISCOVERY_ANNOUNCE;
            all_announce = all_announce && pkt.data_type() == DataType::DISCOVERY_ANNOUNCE;
        }
        EXPECT_TRUE(pings >= 20 && pings <= 60)
            << "keepalives must be bounded but outlive the 30-second route TTL: " << pings;
        EXPECT_TRUE(all_announce);
    }
    const DiscoverySideState before = node.core.state.lock()->discovery_routes.get().at(side);
    EXPECT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(announce("UNKNOWN", 300'001))).is_err());
    auto changed = ad;
    changed.reachable_endpoints.push_back(DataEndpoint::named("SD_CARD"));
    EXPECT_TRUE(
        learn_discovery_item(node, side, RouterItem::from_packet(address_packet("AB", 300'001, changed))).is_err());
    EXPECT_TRUE(node.core.state.lock()->discovery_routes.get().at(side) == before)
        << "pressure liveness must not admit new peers or changed endpoint claims";
    now.set(300'000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1);
    auto st = node.core.state.lock();
    (void)router::Router::prune_discovery_routes_locked(*st, now.get());
    EXPECT_FALSE(st->discovery_routes.get().contains(side)) << "a silent peer must still expire";
}

TEST(RelayRestartMemoryPressure, CompactAddressBootstrapSurvivesFullSnapshotRefusal) {
    ensure_common_test_schema();
    Relay node(RelayConfig{}.with_sender("GB"), fixed_clock(1));
    const auto side = node.add_side_packet("CAN", ok_packet());
    ProbeReset reset;
    memory_admission::set_probe([](size_t additional, size_t) { return additional < 8192; });
    uint32_t i = 0;
    for (const char* name : {"AB", "VB", "DAQ"}) {
        const auto ad = requested_address(name, 42 + i, 42 + uint64_t{i});
        ASSERT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(address_packet(name, 1, ad))).is_ok());
        auto st = node.core.state.lock();
        EXPECT_TRUE(st->discovery_routes.get().at(side).announcers.contains(name));
        ++i;
    }
    EXPECT_EQ(node.core.state.lock()->discovery_routes.get().at(side).announcers.size(), 3u);
    EXPECT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(announce("UNKNOWN", 1))).is_err())
        << "full discovery admission remains guarded";
}

TEST(RelayRestartMemoryPressure, ChunkedSchemaResumesAfterTransportBackpressure) {
    ensure_common_test_schema();
    for (bool packed_input : {false, true}) {
        auto allowance = std::make_shared<std::atomic<size_t>>(0);
        FrameLog accepted;
        Relay node(RelayConfig{}.with_sender("GB"), fixed_clock(1));
        const auto side = node.add_side_packed_with_options(
            "bounded CAN",
            [allowance, accepted](std::span<const uint8_t> bytes) -> Result<void> {
                size_t left = allowance->load(std::memory_order_relaxed);
                do {
                    if (left == 0) return Err(TelemetryError::Io("CAN queue full"));
                } while (!allowance->compare_exchange_weak(left, left - 1, std::memory_order_relaxed));
                std::lock_guard<std::mutex> g(*accepted.mu);
                accepted.frames->emplace_back(bytes.begin(), bytes.end());
                return Ok();
            },
            RelaySideOptions{}.with_small_packet_transport(128).with_point_to_point());
        std::vector<uint8_t> payload(3600);
        for (size_t k = 0; k < payload.size(); ++k) payload[k] = static_cast<uint8_t>(k % 251);
        const DataEndpoint discovery_ep[] = {DataEndpoint::DISCOVERY};
        auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, discovery_ep, "GB", 100,
                                   sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)));
        ASSERT_TRUE(packet.is_ok());
        const auto raw = wire_format::pack_packet(packet.value());
        const uint8_t gb[] = {'G', 'B'};
        auto split = side_transport::SideTransportFrames::split(shared_bytes::convert<router::SharedBytes>(raw), 128,
                                                                std::span<const uint8_t>(gb, 2));
        ASSERT_TRUE(split.is_ok());
        const auto expected = collect_frames(std::move(split).value());
        const RouterItem item = packed_input ? RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(raw))
                                             : RouterItem::from_packet(packet.value());
        const router::RouterTxHandlerFn handler = node.core.state.lock()->sides.get()[side]->tx_handler;
        bool complete = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            allowance->store(1, std::memory_order_relaxed);
            auto result = node.core.call_side_tx_handler(side, handler, item, true);
            if (result.is_ok()) {
                complete = true;
                break;
            }
            ASSERT_EQ(result.error().kind(), TelemetryError::Kind::Io) << "unexpected chunk dispatch result";
        }
        EXPECT_TRUE(complete) << "partial acceptance must complete instead of replaying chunk zero forever";
        EXPECT_EQ(accepted.snapshot(), expected)
            << "every accepted chunk is sent once, in order, with one transfer identity";
    }
}

TEST(RelayRestartMemoryPressure, NewPeerAndSchemaCannotEvictExistingRoutes) {
    ensure_common_test_schema();
    Relay node(RelayConfig{}.with_sender("GB"), fixed_clock(1));
    const auto side = node.add_side_packet("CAN", ok_packet());
    const auto ad = requested_address("AB", 42, 42);
    ASSERT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(address_packet("AB", 1, ad))).is_ok());
    DiscoverySideState before;
    {
        auto st = node.core.state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 64;
        before = st->discovery_routes.get().at(side);
    }
    auto new_peer = ad;
    new_peer.hostname = "VB";
    new_peer.address = 43;
    new_peer.requested_address = 43;
    new_peer.owner_hash = 43;
    EXPECT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(address_packet("VB", 2, new_peer))).is_err());
    EXPECT_TRUE(node.core.state.lock()->discovery_routes.get().at(side) == before);
    const size_t schema_before = config::schema_bytes_used();
    config::OwnedRuntimeSchemaSnapshot schema;
    schema.endpoints.push_back(config::OwnedEndpointDefinition{
        DataEndpoint(8888), "PROTECTED_ROUTE_PRESSURE_ENDPOINT", std::string(4096, 'x'), false});
    auto packet = discovery::build_discovery_schema_from_owned_snapshot("NEW_BOARD", 3, schema);
    ASSERT_TRUE(packet.is_ok());
    EXPECT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(std::move(packet).value())).is_err());
    EXPECT_EQ(config::schema_bytes_used(), schema_before) << "a refused schema must leave the registry unchanged";
    auto st = node.core.state.lock();
    EXPECT_TRUE(st->discovery_routes.get().at(side) == before);
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}
