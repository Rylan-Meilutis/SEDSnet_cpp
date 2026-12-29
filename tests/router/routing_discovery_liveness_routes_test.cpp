// Port of upstream src/tests/discovery_liveness/routes_and_liveness.rs:
// route retention, reserved headroom and peer liveness renewal.
#include "routing_discovery_liveness_support.hpp"

namespace sedsnet::routing_test::liveness {
namespace {

TEST(RoutingDiscoveryLivenessRoutes, NewPeerAndSchemaCannotEvictExistingRoutes) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(1));
    const RouterSideId side = node->add_side_packet("CAN", ok_packet);
    const auto ad = address_ad("AB", 42, 42, {DataEndpoint::named("RADIO")});
    auto packet = discovery::build_discovery_address("AB", 1, ad).value();
    EXPECT_TRUE(node->learn_discovery_packet(packet, side, true).is_ok());
    router::DiscoverySideState before;
    {
        auto st = node->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 64;
        before = route_of(*st, side);
    }
    auto new_peer = ad;
    new_peer.hostname = "VB";
    new_peer.address = 43;
    new_peer.requested_address = 43;
    new_peer.owner_hash = 43;
    packet = discovery::build_discovery_address("VB", 2, new_peer).value();
    EXPECT_TRUE(node->learn_discovery_packet(packet, side, true).is_err());
    EXPECT_EQ(route_of(*node->state.lock(), side), before);
    const size_t schema_before = config::schema_bytes_used();
    config::OwnedRuntimeSchemaSnapshot schema;
    schema.endpoints.push_back(config::OwnedEndpointDefinition{DataEndpoint(8888), "PROTECTED_ROUTE_PRESSURE_ENDPOINT",
                                                               std::string(4096, 'x'), false});
    packet = discovery::build_discovery_schema_from_owned_snapshot("NEW_BOARD", 3, schema).value();
    EXPECT_TRUE(node->learn_discovery_packet(packet, side, true).is_err());
    EXPECT_EQ(config::schema_bytes_used(), schema_before) << "a refused schema must leave the registry unchanged";
    auto st = node->state.lock();
    EXPECT_EQ(route_of(*st, side), before);
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

TEST(RoutingDiscoveryLivenessRoutes, SchemaReclaimsQueuedDataBeforeRefusingUpdate) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(1));
    const RouterSideId side = node->add_side_packet("CAN", ok_packet);
    {
        auto st = node->state.lock();
        EXPECT_TRUE(st->push_transmit(disposable_to_side(side, zero_packed(2048), 254)).is_ok());
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    config::OwnedRuntimeSchemaSnapshot schema;
    schema.endpoints.push_back(
        config::OwnedEndpointDefinition{DataEndpoint(8890), "SCHEMA_RECLAIM_router", std::string(512, 'x'), false});
    auto packet = discovery::build_discovery_schema_from_owned_snapshot("NEW_BOARD", 3, schema).value();
    EXPECT_TRUE(node->learn_discovery_packet(packet, side, true).is_ok());
    {
        auto st = node->state.lock();
        EXPECT_TRUE(st->transmit_queue.is_empty()) << "queued data must give way to the new schema";
        EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
        EXPECT_EQ(DataEndpoint::try_from_u32(8890), std::optional<DataEndpoint>(DataEndpoint(8890)));
    }
    EXPECT_TRUE(config::remove_endpoint(DataEndpoint(8890)).is_ok());
}

TEST(RoutingDiscoveryLivenessRoutes, KeepaliveFitsReservedControlHeadroom) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(5000));
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId side = node->add_side_packet("UART", [sent](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE && pkt.payload().empty()) sent->fetch_add(1);
        return Ok();
    });
    node->state.lock()->discovery_side_throttle[side].set_has_sent_full(true);
    ProbeReset reset;
    memory_admission::set_probe([](size_t additional, size_t) { return additional <= 512; });
    EXPECT_TRUE(node->queue_discovery_announce(false, true).is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    EXPECT_EQ(sent->load(), 1u);
    EXPECT_TRUE(node->queue_discovery_announce(false, true).is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    EXPECT_EQ(sent->load(), 1u) << "keepalives were not rate limited";
}

std::atomic<size_t> g_refusals{0};

TEST(RoutingDiscoveryLivenessRoutes, DiscoverySnapshotReclaimsTelemetryButPreservesCommandsAndAcks) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(1));
    const RouterSideId side = node->add_side_packet("CAN", ok_packet);
    for (uint8_t priority : {1, 2, 200, 254, 255}) {
        EXPECT_TRUE(node->state.lock()->push_transmit(disposable_to_side(side, zero_packed(32), priority)).is_ok());
    }
    g_refusals.store(0);
    ProbeReset reset;
    memory_admission::set_probe([](size_t additional, size_t) { return additional < 2048 || g_refusals.fetch_add(1) >= 2; });
    EXPECT_TRUE(node->queue_discovery_announce(false, true).is_ok());
    auto st = node->state.lock();
    EXPECT_EQ(st->transmit_queue.lowest_priority([](const TxQueued& item) { return item.priority; }),
              std::optional<uint8_t>(200));
    for (uint8_t priority : {200, 254}) {
        size_t count = 0;
        for (const TxQueued& item : st->transmit_queue.iter()) count += item.priority == priority ? 1 : 0;
        EXPECT_EQ(count, 1u);
    }
    bool address = false;
    for (const TxQueued& item : st->transmit_queue.iter()) {
        const RouterTxItem::ToSide* to_side = item.item.as_to_side();
        if (to_side == nullptr) continue;
        const Packet* pkt = to_side->data.as_packet();
        if (pkt != nullptr && pkt->data_type() == DataType::DISCOVERY_ADDRESS) address = true;
    }
    EXPECT_TRUE(address) << "scratch refusal left a late-joining valve without a return-route baseline";
}

TEST(RoutingDiscoveryLivenessRoutes, StableNetworkSendsLivenessWithoutPeriodicRouteOrSchemaRefresh) {
    ensure_common_test_schema();
    ManualClock now;
    PacketLog output;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("STABLE"), now.boxed());
    const RouterSideId stable = node->add_side_packet("stable", output.handler());
    discovery::TopologyBoardNode board;
    board.sender_id = "PEER";
    board.reachable_endpoints = {DataEndpoint::named("RADIO")};
    board.connections = {"STABLE"};
    auto baseline =
        discovery::build_discovery_topology("PEER", 0, std::span<const discovery::TopologyBoardNode>(&board, 1)).value();
    auto schema = discovery::build_discovery_schema("PEER", 0).value();
    EXPECT_TRUE(node->rx_from_side(baseline, stable).is_ok());
    EXPECT_TRUE(node->rx_from_side(schema, stable).is_ok());

    EXPECT_TRUE(node->announce_discovery().is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    output.clear();
    for (uint64_t ms = 1'000; ms <= 300'000; ms += 1'000) {
        now.set(ms);
        if (ms % 10'000 == 0) {
            auto alive = discovery::build_discovery_announce("PEER", ms, {}).value();
            EXPECT_TRUE(node->rx_from_side(alive, stable).is_ok());
        }
        EXPECT_TRUE(node->poll_discovery().is_ok());
        EXPECT_TRUE(node->process_tx_queue().is_ok());
    }
    {
        const auto frames = output.snapshot();
        EXPECT_TRUE(frames.size() >= 14 && frames.size() <= 20) << "expected bounded liveness only: " << frames.size();
        bool all_pings = true;
        for (const auto& pkt : frames) {
            all_pings = all_pings && pkt.data_type() == DataType::DISCOVERY_ANNOUNCE && pkt.payload().empty();
        }
        EXPECT_TRUE(all_pings) << "unchanged routes must not be broadcast again, even after 120 seconds";
    }
    const RouterSideId new_side = node->add_side_packet("new_link", ok_packet);
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    auto newcomer = discovery::build_discovery_announce("NEW", 300'000, radio).value();
    EXPECT_TRUE(node->rx_from_side(newcomer, new_side).is_ok());
    EXPECT_TRUE(node->poll_discovery().is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    bool topology = false;
    for (const auto& pkt : output.snapshot()) topology = topology || pkt.data_type() == DataType::DISCOVERY_TOPOLOGY;
    EXPECT_TRUE(topology) << "adding a link must still advertise changed topology";
}

TEST(RoutingDiscoveryLivenessRoutes, OrdinaryNativeAndPackedTrafficRenewOnlyTheMatchingPeer) {
    ensure_common_test_schema();
    ManualClock now;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), now.boxed());
    const RouterSideId side = node->add_side_packet("CAN", ok_packet);
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    for (const char* name : {"LIVE", "SILENT"}) {
        auto pkt = discovery::build_discovery_announce(name, 0, radio).value();
        EXPECT_TRUE(node->learn_discovery_packet(pkt, side, true).is_ok());
    }
    const DataType ty = DataType::named("GPS_DATA");
    for (uint64_t i = 1; i <= 18; ++i) {
        now.set(i * 10'000);
        std::vector<uint8_t> zeros(12, 0);
        auto packet = Packet::make(ty, radio, "LIVE", i * 10'000,
                                   sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(zeros)))
                          .value();
        if (i % 2 == 0) {
            EXPECT_TRUE(node->rx_from_side(packet, side).is_ok());
        } else {
            EXPECT_TRUE(node->rx_packed_from_side(wire_format::pack_packet(packet), side).is_ok());
        }
        EXPECT_TRUE(node->poll_discovery().is_ok());
        auto st = node->state.lock();
        const router::DiscoverySideState* route = st->discovery_routes.find(side);
        ASSERT_NE(route, nullptr) << "active ingress retained";
        EXPECT_EQ(announcer(*route, "LIVE").last_seen_ms, i * 10'000);
        if (i >= 4) {
            EXPECT_EQ(route->announcers.count("SILENT"), 0u) << "one peer's traffic cannot renew another peer";
        }
    }
    now.set(211'000);
    EXPECT_TRUE(node->poll_discovery().is_ok());
    auto st = node->state.lock();
    const router::DiscoverySideState* route = st->discovery_routes.find(side);
    EXPECT_FALSE(route != nullptr && route->announcers.count("LIVE") != 0) << "actual silence must expire the route";
}

TEST(RoutingDiscoveryLivenessRoutes, DelayedLivenessSendDoesNotCauseAnImmediateRefreshBurst) {
    ensure_common_test_schema();
    ManualClock now;
    auto count = std::make_shared<std::atomic<uint64_t>>(0);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("LATE"), now.boxed());
    node->add_side_packet("busy", [count](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE) count->fetch_add(1);
        return Ok();
    });
    EXPECT_TRUE(node->announce_discovery().is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    now.set(20'000);
    EXPECT_TRUE(node->poll_discovery().is_ok());
    now.set(30'000);
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    EXPECT_EQ(count->load(), 1u);
    now.set(35'000);
    EXPECT_TRUE(node->poll_discovery().is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    EXPECT_EQ(count->load(), 1u) << "queued timestamp is not the successful transmission time";
    now.set(45'000);
    EXPECT_TRUE(node->poll_discovery().is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    EXPECT_EQ(count->load(), 2u);
}

TEST(RoutingDiscoveryLivenessRoutes, CompactFramesRefreshLivePeerAtIngressWithoutDispatch) {
    ensure_common_test_schema();
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    const DataType ty = config::register_data_type_with_description(
                            "COMPACT_LIVENESS_ROUTER_TEST", "compact ingress test",
                            MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), radio,
                            ReliableMode::None, 0)
                            .value();
    struct RemoveTestType {
        DataType ty;
        ~RemoveTestType() { (void)config::remove_data_type(ty); }
    } remove_type{ty};
    ManualClock now;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), now.boxed());
    auto source = Router::new_with_clock(RouterConfig::make({}).with_sender("LIVE"), fixed(0));
    RouterSideOptions opts;
    opts.header_template_enabled = true;
    opts.point_to_point = true;
    opts.max_frame_bytes = 0;
    const RouterSideId side = node->add_side_packed_with_options("CAN", ok_frame, opts);
    const RouterSideId tx = source->add_side_packed_with_options("CAN", ok_frame, opts);
    auto announcement = discovery::build_discovery_announce("LIVE", 0, radio).value();
    EXPECT_TRUE(node->learn_discovery_packet(announcement, side, true).is_ok());
    size_t compact = 0;
    std::optional<std::vector<uint8_t>> last_compact;
    for (uint64_t i = 1; i <= 600; ++i) {
        now.set(i * 100);
        const uint8_t zero[] = {0};
        auto pkt = Packet::make(ty, radio, "LIVE", i * 100, sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(zero, 1)))
                       .value();
        auto raw = shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(pkt));
        auto frames = source->encode_side_transport_frames(tx, opts, std::move(raw));
        ASSERT_TRUE(frames.is_ok());
        for (const auto& frame : collect_frames(std::move(frames).value())) {
            auto wrapper = side_transport::parse_side_transport_wrapper(frame);
            ASSERT_TRUE(wrapper.is_ok());
            ASSERT_TRUE(wrapper.value().has_value()) << "header templates enabled";
            if (wrapper.value()->first == side_transport::SIDE_TRANSPORT_KIND_COMPACT) {
                compact += 1;
                last_compact = frame;
            }
            EXPECT_TRUE(node->decode_side_transport_frame(side, frame).is_ok());
        }
        EXPECT_EQ(announcer(route_of(*node->state.lock(), side), "LIVE").last_seen_ms, i * 100)
            << "compact data must count even if forwarding bypasses the normal RX dispatcher";
    }
    EXPECT_GT(compact, 500u) << "fixture must exercise actual compact frames: " << compact;
    ASSERT_TRUE(last_compact.has_value()) << "compact fixture";
    const std::vector<uint8_t> last = *last_compact;
    now.set(61'000);
    std::vector<uint8_t> corrupt = last;
    corrupt.back() ^= 1;
    EXPECT_TRUE(node->decode_side_transport_frame(side, corrupt).is_err());
    EXPECT_EQ(announcer(route_of(*node->state.lock(), side), "LIVE").last_seen_ms, 60'000u) << "bad CRC is not liveness";
    ProbeReset reset;
    memory_admission::set_probe([](size_t, size_t) { return false; });
    EXPECT_TRUE(node->decode_side_transport_frame(side, last).is_err());
    EXPECT_EQ(announcer(route_of(*node->state.lock(), side), "LIVE").last_seen_ms, 61'000u)
        << "allocation refusal must not turn a live known peer into a stale route";
}

std::atomic<uint64_t> g_probe_calls{0};

TEST(RoutingDiscoveryLivenessRoutes, StableNoopPollDoesNotReserveScratchOrShedData) {
    ensure_common_test_schema();
    ManualClock now;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("QUIET"), now.boxed());
    node->add_side_packet("quiet", ok_packet);
    EXPECT_TRUE(node->announce_discovery().is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    ProbeReset reset;
    g_probe_calls.store(0);
    memory_admission::set_probe([](size_t, size_t) {
        g_probe_calls.fetch_add(1);
        return false;
    });
    for (uint64_t ms = 1'000; ms < 10'000; ++ms) {
        now.set(ms);
        auto polled = node->poll_discovery();
        EXPECT_TRUE(polled.is_ok());
        EXPECT_FALSE(polled.value_or(true)) << "no metadata is due before liveness deadline";
    }
    EXPECT_EQ(g_probe_calls.load(), 0u) << "a no-op must not reserve snapshot memory or evict queued traffic";
}

}  // namespace
}  // namespace sedsnet::routing_test::liveness
