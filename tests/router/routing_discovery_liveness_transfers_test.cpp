// Port of upstream src/tests/discovery_liveness/transfers_and_pressure.rs:
// chunk loss, schema liveness, transfer expiry and snapshot memory pressure.
#include "../unit/side_transport_test_support.hpp"
#include "routing_discovery_liveness_support.hpp"

namespace sedsnet::routing_test::liveness {
namespace {

/// Upstream `Router::test_hold_schema_owner` (cfg(test) in reliable_tx.rs),
/// rebuilt from the public pieces it calls: send a real schema packet
/// reliably on `side` and return the retained (seq, bytes) of its original.
Result<std::pair<uint32_t, router::SharedBytes>> hold_schema_owner(const Router& router, RouterSideId side, uint64_t at) {
    SEDS_TRY_ASSIGN(Packet packet, discovery::build_discovery_schema(router.sender_arc().view(), at));
    {
        SEDS_TRY_ASSIGN(router::SideTxAdmission admission, router.admit_side_tx(side));
        bool admitted = false;
        SEDS_TRY(router.send_reliable_to_admitted_side_with_service(admission, RouterItem::from_packet(std::move(packet)),
                                                                    false, admitted, router::EgressService{}));
    }
    std::pair<uint32_t, router::SharedBytes> retained;
    {
        auto state = router.state.lock();
        auto stream = state->reliable_tx.find(std::make_pair(side, DataType::DISCOVERY_SCHEMA.as_u32()));
        if (stream == state->reliable_tx.end()) return Err(TelemetryError::HandlerError("fixture schema stream absent"));
        const uint32_t* seq = nullptr;
        if (!stream->second.sent_order.empty()) seq = &stream->second.sent_order[stream->second.sent_order.len() - 1];
        if (seq == nullptr) return Err(TelemetryError::HandlerError("fixture schema owner absent"));
        auto sent = stream->second.sent.find(*seq);
        if (sent == stream->second.sent.end()) return Err(TelemetryError::HandlerError("fixture schema history absent"));
        retained = std::make_pair(*seq, sent->second.bytes);
    }
    SEDS_TRY_ASSIGN(const wire_format::TelemetryFrameInfo frame,
                    wire_format::peek_frame_info_unchecked(std::span<const uint8_t>(retained.second)));
    if (frame.envelope.ty != DataType::DISCOVERY_SCHEMA || frame.envelope.timestamp_ms != at ||
        !(frame.reliable && frame.reliable->seq == retained.first && frame.reliable->seq > 0 &&
          frame.reliable->flags == 0)) {
        return Err(TelemetryError::HandlerError("fixture schema is not sequenced original"));
    }
    return retained;
}

bool schema_owner_retained(const Router& rf, RouterSideId side, const std::pair<uint32_t, router::SharedBytes>& held) {
    auto st = rf.state.lock();
    auto stream = st->reliable_tx.find(std::make_pair(side, DataType::DISCOVERY_SCHEMA.as_u32()));
    if (stream == st->reliable_tx.end()) return false;
    auto sent = stream->second.sent.find(held.first);
    if (sent == stream->second.sent.end()) return false;
    return to_vec(sent->second.bytes) == to_vec(held.second);
}

TEST(RoutingDiscoveryLivenessTransfers, LostChunkCannotPoisonLaterFramesFromSameRouter) {
    ensure_common_test_schema();
    auto rf = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), fixed(0));
    auto fc = Router::new_with_clock(RouterConfig::make({}).with_sender("FC"), fixed(0));
    const RouterSideId side = fc->add_side_packed_with_options("CAN", ok_frame, RouterSideOptions{});
    // Real frames: a reassembled FULL body is CRC-checked as it enters.
    const auto body_a = canonical_frame_with_payload(160, 1);
    const auto body_b = canonical_frame_with_payload(160, 2);
    const auto first = test::wrap_side_transport_frame(side_transport::SIDE_TRANSPORT_KIND_FULL, body_a);
    const auto second = test::wrap_side_transport_frame(side_transport::SIDE_TRANSPORT_KIND_FULL, body_b);
    // CRC including the appended CRC has a constant residue: it is NOT an ID.
    EXPECT_EQ(side_transport::crc32_bytes(first), side_transport::crc32_bytes(second));
    const auto a = collect_frames(rf->split_side_transport_frame(0, shared_bytes::convert<router::SharedBytes>(first), 128).value());
    const auto b = collect_frames(rf->split_side_transport_frame(0, shared_bytes::convert<router::SharedBytes>(second), 128).value());
    EXPECT_NE(std::vector<uint8_t>(a[0].begin() + 1, a[0].begin() + 3), std::vector<uint8_t>(b[0].begin() + 1, b[0].begin() + 3))
        << "different packets need different transfer IDs";
    auto decoded = fc->decode_side_transport_frame(side, a[0]);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_FALSE(decoded.value().has_value());
    // Drop A's tail; all of B must still be decodable.
    std::optional<router::SharedBytes> result;
    for (const auto& frame : b) result = fc->decode_side_transport_frame(side, frame).value();
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(to_vec(*result), to_vec(body_b));
}

TEST(RoutingDiscoveryLivenessTransfers, IncompleteSideTransfersStayBoundedUnderRepeatedLoss) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), fixed(0));
    const RouterSideId side = router->add_side_packed_with_options("CAN", ok_frame, RouterSideOptions{});
    for (uint32_t i = 0; i < 1000; ++i) {
        std::vector<uint8_t> data(180, 0);
        for (int k = 0; k < 4; ++k) data[k] = static_cast<uint8_t>(i >> (8 * k));
        const auto frame = test::wrap_side_transport_frame(side_transport::SIDE_TRANSPORT_KIND_FULL, data);
        const auto chunks =
            collect_frames(router->split_side_transport_frame(side, shared_bytes::convert<router::SharedBytes>(frame), 128).value());
        auto decoded = router->decode_side_transport_frame(side, chunks[0]);
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_FALSE(decoded.value().has_value());
        EXPECT_LE(router->state.lock()->side_transport.at(side)->rx_chunks.size(), 4u);
    }
}

TEST(RoutingDiscoveryLivenessTransfers, UnacknowledgedSchemaDoesNotSilenceDiscoveryLiveness) {
    ensure_common_test_schema();
    ManualClock now;
    FrameLog emitted;
    auto rf = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), now.boxed());
    const RouterSideId side = rf->add_side_packed_with_options("CAN", emitted.handler(), reliable_side());
    EXPECT_TRUE(rf->announce_discovery().is_ok());
    EXPECT_TRUE(rf->process_tx_queue().is_ok());
    auto held = hold_schema_owner(*rf, side, 0);
    ASSERT_TRUE(held.is_ok());
    const auto held_schema = held.value();
    // Deliberately withhold the hop ACK for a transmitted schema baseline.
    {
        auto st = rf->state.lock();
        bool pending = false;
        for (const auto& [key, tx] : st->reliable_tx) {
            if (key.first == side && key.second == DataType::DISCOVERY_SCHEMA.as_u32() && !tx.sent.empty()) pending = true;
        }
        EXPECT_TRUE(pending);
    }
    EXPECT_TRUE(schema_owner_retained(*rf, side, held_schema));
    emitted.clear();
    auto fc = Router::new_with_clock(RouterConfig::make({}).with_sender("FC"), now.boxed());
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const DataType sensor_type = config::register_data_type_with_description(
                                     "DISCOVERY_LIVENESS_SENSOR", "live sensor across RF",
                                     MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                     std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 1)
                                     .value();
    auto sensor_count = std::make_shared<std::atomic<uint64_t>>(0);
    const RouterSideId ingress = fc->add_side_packet("CAN", [sensor_count, sensor_type](const Packet& packet) -> Result<void> {
        if (packet.data_type() == sensor_type) sensor_count->fetch_add(1);
        return Ok();
    });
    std::vector<discovery::TopologyBoardNode> boards(2);
    boards[0].sender_id = "RF";
    boards[0].connections = {"GS"};
    boards[1].sender_id = "GS";
    boards[1].reachable_endpoints = {endpoint};
    boards[1].connections = {"RF"};
    EXPECT_TRUE(fc->rx_from_side(discovery::build_discovery_topology("RF", 0, boards).value(), ingress).is_ok());
    auto gs_reachable = [&]() {
        for (const auto& route : fc->export_topology().routes) {
            if (std::find(route.reachable_endpoints.begin(), route.reachable_endpoints.end(), endpoint) !=
                route.reachable_endpoints.end()) {
                return true;
            }
        }
        return false;
    };
    size_t delivered = 0;
    for (uint64_t ms = 1'000; ms <= 60'000; ms += 1'000) {
        now.set(ms);
        EXPECT_TRUE(rf->poll_discovery().is_ok());
        // Drain newly queued advertisements without running timeout/retry
        // maintenance: keep the original pending ACK outstanding throughout.
        // (`pop_transmit_queue_locked` is the cfg(test) wrapper of
        // `pop_transmit_queue_skipping` with fresh busy sides.)
        while (true) {
            std::optional<router::TxWork> queued;
            {
                auto st = rf->state.lock();
                router::PassBusySides busy;
                queued = Router::pop_transmit_queue_skipping(*st, rf->clock->now_ms(), false, busy);
            }
            if (!queued) break;
            EXPECT_TRUE(rf->dispatch_queued_item(std::move(*queued)).is_ok());
        }
        const auto frames = emitted.snapshot();
        for (size_t k = delivered; k < frames.size(); ++k) {
            const Packet packet = wire_format::unpack_packet(frames[k]).value();
            EXPECT_TRUE(fc->rx_from_side(packet, ingress).is_ok());
        }
        delivered = frames.size();
        // PB continues to announce on the same CAN segment but is not a
        // GroundStation subscriber. Its liveness must not hide loss of RF.
        EXPECT_TRUE(fc->rx_from_side(discovery::build_discovery_announce("PB", ms, {}).value(), ingress).is_ok());
        EXPECT_TRUE(gs_reachable()) << "FC must retain GS reachability while RF keepalives continue at " << ms << " ms";
        const uint64_t before = sensor_count->load();
        const uint8_t one[] = {1};
        EXPECT_TRUE(fc->log<uint8_t>(sensor_type, std::span<const uint8_t>(one, 1)).is_ok());
        EXPECT_EQ(sensor_count->load(), before + 1)
            << "FC must actually transmit each sensor packet, not just return success at " << ms << " ms";
    }
    EXPECT_TRUE(schema_owner_retained(*rf, side, held_schema));
    const auto frames = emitted.snapshot();
    std::vector<DataType> types;
    for (const auto& p : frames) types.push_back(wire_format::peek_envelope(p).value().ty);
    size_t pings = 0;
    for (DataType ty : types) pings += ty == DataType::DISCOVERY_ANNOUNCE ? 1 : 0;
    EXPECT_GE(pings, 3u) << "a lost schema ACK must not suppress bounded keepalives for an entire route TTL";
    EXPECT_LE(pings, 5u) << "keepalives must not run at the firmware polling rate";
    for (DataType ty : types) {
        EXPECT_NE(ty, DataType::DISCOVERY_TOPOLOGY) << "do not retransmit full topology just to refresh liveness";
    }
    const uint64_t expired = 60'000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1;
    now.set(expired);
    EXPECT_TRUE(fc->rx_from_side(discovery::build_discovery_announce("PB", expired, {}).value(), ingress).is_ok());
    EXPECT_FALSE(gs_reachable()) << "a genuinely silent RF must still expire even with PB present";
}

// Upstream holds a `Weak` to the retained fragment as a witness of its
// release; `SharedBytes` here offers no weak reference, so the witness is the
// assembly's presence in `rx_chunks` (the only owner of the fragment).
TEST(RoutingDiscoveryLivenessTransfers, QueueServiceExpiresIncompleteTransfersWithoutNewFragments) {
    ensure_common_test_schema();
    ManualClock now;
    auto router = Router::new_with_clock(RouterConfig::make({}), now.boxed());
    const RouterSideId side = router->add_side_packed("CAN", ok_frame);
    std::vector<uint8_t> fragment(128, 42);
    {
        auto st = router->state.lock();
        side_transport::SideChunkAssembly assembly;
        assembly.last_seen_ms = 0;
        assembly.total = 2;
        assembly.received_count = 1;
        assembly.received.push_back(sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(fragment)));
        assembly.received.push_back(std::nullopt);
        st->side_transport.at(side)->rx_chunks.emplace(7, std::move(assembly));
        // `SideTransportState::refresh_rx_chunk_bytes` (cfg(test) upstream).
        auto& transport = *st->side_transport.at(side);
        transport.rx_chunk_bytes = 0;
        for (const auto& [id, chunk] : transport.rx_chunks) {
            (void)id;
            transport.rx_chunk_bytes += chunk.byte_cost();
        }
    }
    auto witness = [&]() { return router->state.lock()->side_transport.at(side)->rx_chunks.count(7) != 0; };
    now.set(2000);
    EXPECT_TRUE(router->dispatch_tx_queue_with_timeout(1).is_ok());
    EXPECT_TRUE(witness()) << "live transfer expired early";
    ProbeReset reset;
    memory_admission::set_probe([](size_t, size_t) { return false; });
    now.set(2001);
    EXPECT_TRUE(router->dispatch_tx_queue_with_timeout(1).is_ok());
    EXPECT_FALSE(witness()) << "abandoned transfer pinned its payload without new ingress";
    EXPECT_TRUE(router->state.lock()->side_transport.at(side)->rx_chunks.empty());
}

TEST(RoutingDiscoveryLivenessTransfers, DiscoveryGrowthDropsTelemetryBeforeLiveRoutes) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig::make({}), fixed(1));
    const RouterSideId side = router->add_side_packed("CAN", ok_frame);
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    router::DiscoverySideState route;
    route.reachable = {endpoint};
    for (const char* name : {"AB", "VB"}) {
        auto sender = std::make_unique<router::DiscoverySenderState>();
        sender->last_seen_ms = 1;
        sender->reachable = {endpoint};
        sender->advertised_reachable = {endpoint};
        route.announcers.emplace(name, std::move(sender));
    }
    auto st = router->state.lock();
    st->discovery_routes.get_mut().insert_or_assign(side, route);
    EXPECT_TRUE(st->push_transmit(disposable_to_side(side, zero_packed(512), 1)).is_ok());
    EXPECT_TRUE(st->push_transmit(disposable_to_side(side, zero_packed(32), 255)).is_ok());
    st->memory.max_queue_budget = st->shared_queue_bytes_used();
    // Simulate new discovery metadata arriving while the shared queue is full.
    st->discovery_routes.get_mut().at(side).reachable_timesync_sources.push_back(std::string(128, 'x'));
    const router::DiscoverySideState expected = route_of(*st, side);
    st->fit_discovery_budget();
    const router::DiscoverySideState* now_route = st->discovery_routes.find(side);
    ASSERT_NE(now_route, nullptr);
    EXPECT_EQ(*now_route, expected) << "a telemetry backlog erased AB and VB routes";
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
    EXPECT_EQ(st->transmit_queue.len(), 1u);
    EXPECT_EQ(st->transmit_queue.lowest_priority([](const TxQueued& item) { return item.priority; }),
              std::optional<uint8_t>(255))
        << "discard low-priority telemetry before control";
}

TEST(RoutingDiscoveryLivenessTransfers, KnownDiscoverySurvivesSnapshotMemoryPressure) {
    ensure_common_test_schema();
    ManualClock now;
    now.set(1);
    PacketLog sent;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), now.boxed());
    const RouterSideId side = node->add_side_packet("CAN", sent.handler());
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const auto ad = address_ad("AB", 42, 42, {endpoint});
    auto baseline = discovery::build_discovery_address("AB", 1, ad).value();
    EXPECT_TRUE(node->learn_discovery_packet(baseline, side, true).is_ok());
    {
        auto st = node->state.lock();
        auto& peer = *st->discovery_routes.get_mut().at(side).announcers.find("AB")->second;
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
        if (ms == 150'000) node->state.lock()->discovery_side_throttle[side].set_has_sent_full(false);
        auto repeated = discovery::build_discovery_address("AB", ms, ad).value();
        EXPECT_TRUE(node->learn_discovery_packet(repeated, side, true).is_ok());
        auto ping = discovery::build_discovery_announce("AB", ms, {}).value();
        EXPECT_TRUE(node->learn_discovery_packet(ping, side, true).is_ok());
        EXPECT_TRUE(node->queue_discovery_announce(false, true).is_ok());
        EXPECT_TRUE(node->process_tx_queue().is_ok());
        auto st = node->state.lock();
        const auto& peer = announcer(route_of(*st, side), "AB");
        EXPECT_EQ(peer.last_seen_ms, ms);
        EXPECT_EQ(peer.advertised_reachable, std::vector<DataEndpoint>{endpoint});
    }
    {
        const auto packets = sent.snapshot();
        EXPECT_TRUE(!packets.empty() && packets.back().timestamp() >= 295'000)
            << "a refused restart baseline must not permanently stop keepalives";
        size_t pings = 0;
        bool all = true;
        for (const auto& pkt : packets) {
            const bool keepalive =
                pkt.data_type() == DataType::DISCOVERY_ANNOUNCE || pkt.data_type() == DataType::DISCOVERY_ADDRESS;
            pings += keepalive ? 1 : 0;
            all = all && keepalive;
        }
        EXPECT_TRUE(pings >= 20 && pings <= 60)
            << "keepalives must be bounded but outlive the 30-second route TTL: " << pings;
        EXPECT_TRUE(all);
    }
    const router::DiscoverySideState before = route_of(*node->state.lock(), side);
    auto unknown = discovery::build_discovery_announce("UNKNOWN", 300'001, {}).value();
    EXPECT_TRUE(node->learn_discovery_packet(unknown, side, true).is_err());
    auto changed = ad;
    changed.reachable_endpoints.push_back(DataEndpoint::named("SD_CARD"));
    auto update = discovery::build_discovery_address("AB", 300'001, changed).value();
    EXPECT_TRUE(node->learn_discovery_packet(update, side, true).is_err());
    EXPECT_EQ(route_of(*node->state.lock(), side), before)
        << "pressure liveness must not admit new peers or changed endpoint claims";
    now.set(300'000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1);
    auto st = node->state.lock();
    Router::prune_discovery_routes_locked(*st, now.get());
    EXPECT_EQ(st->discovery_routes.find(side), nullptr) << "a silent peer must still expire";
}

TEST(RoutingDiscoveryLivenessTransfers, CompactAddressAndTopologyBootstrapFitBoundedHeadroom) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(1));
    PacketLog sent;
    const RouterSideId side = node->add_side_packet("CAN", ok_packet);
    (void)node->add_side_packet("UART", sent.handler());
    ProbeReset reset;
    memory_admission::set_probe([](size_t additional, size_t) { return additional < 8192; });
    const char* names[] = {"AB", "VB", "DAQ"};
    for (uint32_t i = 0; i < 3; ++i) {
        const auto ad = address_ad(names[i], 42 + i, 42 + i, {DataEndpoint::named("RADIO")});
        auto packet = discovery::build_discovery_address(names[i], 1, ad).value();
        EXPECT_TRUE(node->learn_discovery_packet(packet, side, true).is_ok());
        auto st = node->state.lock();
        EXPECT_EQ(route_of(*st, side).announcers.count(names[i]), 1u);
    }
    EXPECT_EQ(route_of(*node->state.lock(), side).announcers.size(), 3u);
    EXPECT_TRUE(node->queue_discovery_announce(false, true).is_ok());
    EXPECT_TRUE(node->process_tx_queue().is_ok());
    {
        const auto packets = sent.snapshot();
        const Packet* summary = nullptr;
        const Packet* topology = nullptr;
        for (const auto& packet : packets) {
            if (summary == nullptr && packet.data_type() == DataType::DISCOVERY_ADDRESS) summary = &packet;
            if (topology == nullptr && packet.data_type() == DataType::DISCOVERY_TOPOLOGY) topology = &packet;
        }
        ASSERT_NE(summary, nullptr) << "compact reachability must reach GroundStation without a full snapshot";
        const auto decoded = discovery::decode_discovery_address(*summary).value();
        EXPECT_NE(std::find(decoded.reachable_endpoints.begin(), decoded.reachable_endpoints.end(),
                            DataEndpoint::named("RADIO")),
                  decoded.reachable_endpoints.end());
        ASSERT_NE(topology, nullptr) << "a schema-free topology must fit the bounded recovery headroom";
        const auto boards = discovery::decode_discovery_topology(*topology).value();
        for (const char* name : {"AB", "VB", "DAQ", "GB"}) {
            bool found = false;
            for (const auto& board : boards) found = found || board.sender_id == name;
            EXPECT_TRUE(found) << "missing " << name;
        }
    }
    auto unknown = discovery::build_discovery_announce("UNKNOWN", 1, {}).value();
    EXPECT_TRUE(node->learn_discovery_packet(unknown, side, true).is_err()) << "full discovery admission remains guarded";
}

#if SEDSNET_FEATURE_STD
// Upstream calls the cfg(all(test, std)) `Router::call_side_tx_handler`,
// which is `admit_side_tx` + `call_side_tx_handler_admitted_with_service`
// with a default service; that is what runs here.
TEST(RoutingDiscoveryLivenessTransfers, ChunkedSchemaResumesAfterTransportBackpressure) {
    ensure_common_test_schema();
    for (bool packed_input : {false, true}) {
        auto allowance = std::make_shared<std::atomic<size_t>>(0);
        FrameLog accepted;
        auto record = accepted.handler();
        auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"), fixed(1));
        const RouterSideId side = node->add_side_packed_with_options(
            "bounded CAN",
            [allowance, record](std::span<const uint8_t> bytes) -> Result<void> {
                size_t left = allowance->load();
                do {
                    if (left == 0) return Err(TelemetryError::Io("CAN queue full"));
                } while (!allowance->compare_exchange_weak(left, left - 1));
                return record(bytes);
            },
            RouterSideOptions{}.with_small_packet_transport(128).with_point_to_point());
        std::vector<uint8_t> payload(3600);
        for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>(i % 251);
        const DataEndpoint discovery_ep[] = {DataEndpoint::DISCOVERY};
        Packet packet = Packet::make(DataType::DISCOVERY_SCHEMA, discovery_ep, "GB", 100,
                                     sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)))
                            .value();
        const auto raw = wire_format::pack_packet(packet);
        const uint8_t gb[] = {'G', 'B'};
        const auto expected = collect_frames(
            side_transport::SideTransportFrames::split(shared_bytes::convert<router::SharedBytes>(raw), 128,
                                                       std::span<const uint8_t>(gb, 2))
                .value());
        const RouterItem item = packed_input ? RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(raw))
                                             : RouterItem::from_packet(packet);
        const router::RouterTxHandlerFn handler = node->state.lock()->sides.get()[side]->tx_handler;
        bool complete = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            allowance->store(1);
            Result<void> result = Ok();
            {
                auto admission = node->admit_side_tx(side);
                if (admission.is_err()) {
                    result = Err(admission.error());
                } else {
                    bool admitted = false;
                    result = node->call_side_tx_handler_admitted_with_service(admission.value(), handler, item, false,
                                                                              admitted, router::EgressService{});
                }
            }
            if (result.is_ok()) {
                complete = true;
                break;
            }
            ASSERT_EQ(result.error().kind(), TelemetryError::Kind::Io)
                << "unexpected chunk dispatch result: " << result.error().to_string();
        }
        EXPECT_TRUE(complete) << "partial acceptance must complete instead of replaying chunk zero forever";
        EXPECT_EQ(accepted.snapshot(), expected)
            << "every accepted chunk is sent once, in order, with one transfer identity";
    }
}
#endif

}  // namespace
}  // namespace sedsnet::routing_test::liveness
