// Port of upstream src/tests/multipath_scheduling.rs: earliest-expected-
// delivery path scheduling among redundant discovered paths:
// bandwidth/latency-aware splitting, urgent duplication, ordered stickiness,
// liveness failover and the link-estimate diagnostics.
#include "routing_support.hpp"

#include "message_meta.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

using router::FrameHint;
using router::RouteSelectionOrigin;
using router::RouterItem;

struct Row {
    size_t path;
    DataType ty;
    uint64_t seq;
};

struct Registered {
    DataType ty;
    DataEndpoint ep;
    DataType peer_ty;
    DataEndpoint peer_ep;
};

Registered register_types(const std::string& tag, ReliableMode mode, size_t bytes) {
    ensure_common_test_schema();
    const DataEndpoint ep = config::register_endpoint("MPS_EP_" + tag, false).value();
    const DataType ty = config::register_data_type_with_description(
                            "MPS_TY_" + tag, "multipath scheduling test stream",
                            MessageElement::Static(bytes, MessageDataType::UInt8, MessageClass::Data),
                            std::span<const DataEndpoint>(&ep, 1), mode, 100)
                            .value();
    const DataEndpoint peer_ep = config::register_endpoint("MPS_PEER_EP_" + tag, false).value();
    const DataType peer_ty = config::register_data_type_with_description(
                                 "MPS_PEER_TY_" + tag, "multipath scheduling peer chatter",
                                 MessageElement::Static(8, MessageDataType::UInt8, MessageClass::Data),
                                 std::span<const DataEndpoint>(&peer_ep, 1), ReliableMode::None, 100)
                                 .value();
    return {ty, ep, peer_ty, peer_ep};
}

struct Fixture {
    std::shared_ptr<Router> router;
    ManualClock now;
    std::vector<RouterSideId> sides;
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<Row>> capture = std::make_shared<std::vector<Row>>();
    std::shared_ptr<std::vector<std::atomic<bool>>> busy;
    DataType ty;
    DataEndpoint ep;
    DataType peer_ty;
    DataEndpoint peer_ep;
    uint64_t seq = 0;

    /// One router whose `links` sides all reach the peer board `PEER` that
    /// owns the test endpoint. `links`: (rate bytes/s, one-way latency us).
    Fixture(const std::string& tag, ReliableMode mode, size_t bytes, std::vector<std::pair<uint64_t, uint32_t>> links) {
        const Registered r = register_types(tag, mode, bytes);
        ty = r.ty;
        ep = r.ep;
        peer_ty = r.peer_ty;
        peer_ep = r.peer_ep;
        now.set(10'000);
        std::vector<router::EndpointHandler> handlers;
        handlers.push_back(router::EndpointHandler::new_packet_handler(
            peer_ep, [](const Packet&) -> Result<void> { return Ok(); }));
        router = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("MPS_LOCAL"), now.boxed());
        busy = std::make_shared<std::vector<std::atomic<bool>>>(links.size());
        for (size_t index = 0; index < links.size(); ++index) {
            auto m = mu;
            auto sink = capture;
            auto refuse = busy;
            const RouterSideId side = router->add_side_packed(
                "PATH" + std::to_string(index), [m, sink, refuse, index](std::span<const uint8_t> frame) -> Result<void> {
                    auto info = wire_format::peek_frame_info(frame);
                    if (info.is_ok() && !discovery::is_discovery_type(info.value().envelope.ty)) {
                        if ((*refuse)[index].load()) return Err(TelemetryError::Io("side tx busy"));
                        SEDS_TRY_ASSIGN(Packet pkt, wire_format::unpack_packet(frame));
                        uint64_t s = 0;
                        if (pkt.payload().size() >= 8) {
                            for (size_t i = 0; i < 8; ++i) s |= static_cast<uint64_t>(pkt.payload()[i]) << (8 * i);
                        }
                        std::lock_guard<std::mutex> lock(*m);
                        sink->push_back(Row{index, pkt.data_type(), s});
                    }
                    return Ok();
                });
            EXPECT_TRUE(router->set_side_link_estimate(side, links[index].first, links[index].second).is_ok());
            sides.push_back(side);
        }
        announce();
    }

    void announce() {
        for (RouterSideId side : sides) {
            EXPECT_TRUE(router
                            ->rx_from_side(discovery::build_discovery_announce("MPS_PEER", 1, std::span<const DataEndpoint>(&ep, 1)).value(),
                                           side)
                            .is_ok());
        }
        EXPECT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
        clear();
    }

    void clear() {
        std::lock_guard<std::mutex> lock(*mu);
        capture->clear();
    }

    void advance(uint64_t ms) const { now.advance(ms); }

    void send(DataType t, size_t bytes) {
        seq += 1;
        std::vector<uint8_t> payload(bytes, 0);
        for (size_t i = 0; i < 8; ++i) payload[i] = static_cast<uint8_t>(seq >> (8 * i));
        auto pkt = Packet::make(t, std::span<const DataEndpoint>(&ep, 1), "MPS_LOCAL", now.get(),
                                sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)));
        ASSERT_TRUE(router->tx(std::move(pkt).value()).is_ok());
    }

    /// A frame from the peer on `path` (liveness evidence for that link).
    void peer_frame(size_t path) {
        auto pkt = Packet::make(peer_ty, std::span<const DataEndpoint>(&peer_ep, 1), "MPS_PEER", now.get(),
                                sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(8, 0)))
                       .value();
        (void)router->rx_packed_from_side(wire_format::pack_packet(pkt), sides[path]);
        (void)router->process_all_queues_with_timeout(0);
    }

    std::vector<std::pair<size_t, uint64_t>> paths() const {
        std::lock_guard<std::mutex> lock(*mu);
        std::vector<std::pair<size_t, uint64_t>> out;
        for (const Row& row : *capture) {
            if (row.ty == ty) out.emplace_back(row.path, row.seq);
        }
        return out;
    }

    diagnostics::AdaptiveLinkStats side_stats(size_t path) const {
        for (const auto& side : router->export_runtime_stats().sides) {
            if (side.side_id == sides[path]) return side.adaptive;
        }
        ADD_FAILURE() << "side not found";
        return {};
    }
};

using Paths = std::vector<std::pair<size_t, uint64_t>>;

/// The umbilical: low latency, modest rate. The radio: high latency, more rate.
const std::pair<uint64_t, uint32_t> UMBILICAL{11'520, 2'000};
const std::pair<uint64_t, uint32_t> RADIO{25'000, 75'000};

std::string health(const diagnostics::AdaptiveLinkStats& s) { return std::string(s.health); }

TEST(RoutingMultipathScheduling, FourFrameBurstSpillsOnlyTheFrameThatArrivesAsSoonOverTheSlowPath) {
    Fixture f("BURST4", ReliableMode::None, 240, {UMBILICAL, RADIO});
    for (int i = 0; i < 4; ++i) f.send(f.ty, 240);
    // ~250-byte frames: over the umbilical they land at about 24, 46, 68 and
    // 90 ms; over the radio the first would land at about 85 ms. Only the
    // fourth goes to the radio, so the first three are not held behind it.
    EXPECT_EQ(f.paths(), (Paths{{0, 1}, {0, 2}, {0, 3}, {1, 4}}));
}

TEST(RoutingMultipathScheduling, LightTrafficStaysOnTheLowLatencyPath) {
    Fixture f("LIGHT", ReliableMode::None, 40, {RADIO, UMBILICAL});
    for (int i = 0; i < 20; ++i) {
        f.send(f.ty, 40);
        f.advance(50);
    }
    for (const auto& [path, s] : f.paths()) EXPECT_EQ(path, 1u) << "seq " << s;
}

TEST(RoutingMultipathScheduling, SustainedLoadUsesBothPathsInProportionToExpectedDelivery) {
    Fixture f("SPLIT", ReliableMode::None, 240, {UMBILICAL, RADIO});
    // 250-byte frames every 10 ms (25 kB/s): more than either path alone.
    for (int i = 0; i < 200; ++i) {
        f.send(f.ty, 240);
        f.advance(10);
    }
    const Paths paths = f.paths();
    size_t radio = 0;
    for (const auto& p : paths) radio += p.first == 1 ? 1 : 0;
    const size_t umbilical = paths.size() - radio;
    EXPECT_EQ(paths.size(), 200u);
    // Capacity is 11.5k + 25k: the radio carries roughly two thirds, and
    // neither path's modelled backlog runs away.
    EXPECT_TRUE(radio > umbilical && umbilical > 40) << umbilical << " " << radio;
    EXPECT_LT(f.side_stats(0).backlog_us, 200'000u);
    EXPECT_LT(f.side_stats(1).backlog_us, 200'000u);
}

TEST(RoutingMultipathScheduling, UrgentFramesGoOnEveryLivePathFastestFirst) {
    Fixture f("URGENT", ReliableMode::None, 16, {RADIO, UMBILICAL});
    ASSERT_TRUE(set_type_scheduling_class(f.ty, -1));
    f.send(f.ty, 16);
    ASSERT_TRUE(set_type_scheduling_class(f.ty, 1));
    EXPECT_EQ(f.paths(), (Paths{{1, 1}, {0, 1}}));
}

TEST(RoutingMultipathScheduling, AQuietLinkGetsBackupCopiesThenOnlyProbesThenRecovers) {
    Fixture f("FAILOVER", ReliableMode::None, 40, {UMBILICAL, RADIO});
    // The peer talks on both links every 20 ms.
    for (int i = 0; i < 50; ++i) {
        f.peer_frame(0);
        f.peer_frame(1);
        f.advance(20);
    }
    f.send(f.ty, 40);
    EXPECT_EQ(f.paths(), (Paths{{0, 1}}));
    EXPECT_EQ(health(f.side_stats(0)), "healthy");
    // The umbilical goes quiet; the radio keeps talking.
    for (int i = 0; i < 20; ++i) {
        f.peer_frame(1);
        f.advance(20);
    }
    EXPECT_EQ(health(f.side_stats(0)), "suspect");
    f.clear();
    f.send(f.ty, 40);
    EXPECT_EQ(f.paths(), (Paths{{0, 2}, {1, 2}})) << "suspect: kept, plus a backup copy";
    for (int i = 0; i < 100; ++i) {
        f.peer_frame(1);
        f.advance(20);
    }
    EXPECT_EQ(health(f.side_stats(0)), "down");
    f.clear();
    f.send(f.ty, 40);  // probe copy due
    f.send(f.ty, 40);
    EXPECT_EQ(f.paths(), (Paths{{1, 3}, {0, 3}, {1, 4}})) << "down: radio, one probe copy";
    // The umbilical is heard again: a short hold with backup copies, then
    // traffic returns to it alone.
    f.peer_frame(0);
    EXPECT_EQ(health(f.side_stats(0)), "suspect");
    for (int i = 0; i < 30; ++i) {
        f.peer_frame(0);
        f.peer_frame(1);
        f.advance(20);
    }
    EXPECT_EQ(health(f.side_stats(0)), "healthy");
    f.clear();
    f.send(f.ty, 40);
    EXPECT_EQ(f.paths(), (Paths{{0, 5}}));
}

TEST(RoutingMultipathScheduling, FailoverModeSkipsADownSideBeforeItsLeaseExpires) {
    Fixture f("FAILMODE", ReliableMode::None, 40, {UMBILICAL, RADIO});
    ASSERT_TRUE(f.router->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(f.router->set_route_priority(std::nullopt, f.sides[0], 0).is_ok());
    ASSERT_TRUE(f.router->set_route_priority(std::nullopt, f.sides[1], 1).is_ok());
    for (int i = 0; i < 50; ++i) {
        f.peer_frame(0);
        f.peer_frame(1);
        f.advance(20);
    }
    f.send(f.ty, 40);
    for (int i = 0; i < 120; ++i) {
        f.peer_frame(1);
        f.advance(20);
    }
    f.send(f.ty, 40);
    EXPECT_EQ(f.paths(), (Paths{{0, 1}, {1, 2}}));
}

TEST(RoutingMultipathScheduling, OrderedStreamsKeepOnePathWhileFramesAreInFlight) {
    Fixture f("ORDERED", ReliableMode::Ordered, 240, {UMBILICAL, RADIO});
    auto frame = [&](DataType t) {
        std::vector<uint8_t> payload;
        for (uint32_t i = 0; i < 240; ++i) payload.push_back(static_cast<uint8_t>((i * 2'654'435'761u) >> 13));
        auto pkt = Packet::make(t, std::span<const DataEndpoint>(&f.ep, 1), "MPS_LOCAL", 1,
                                sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)))
                       .value();
        sedsnet::SharedSlice<uint8_t> packed = wire_format::pack_packet(pkt);
        EXPECT_TRUE(packed.len() >= 240 && packed.len() <= 290) << packed.len();
        return RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(std::move(packed)));
    };
    const RouterItem ordered_frame = frame(f.ty);
    const FrameHint hint = FrameHint::of(ordered_frame, f.ty);
    auto pick = [&]() {
        auto st = f.router->state.lock();
        auto picked = f.router->apply_route_selection_locked(*st, std::nullopt, f.sides, RouteSelectionOrigin::Discovered(hint));
        // The frame is handed over: the chosen side's backlog grows.
        const uint64_t t = f.now.get();
        Router::record_side_tx_sample_locked(*st, picked[0], 250, t, t);
        return picked;
    };
    // Unordered frames of this size would spill the fourth to the radio
    // (see the burst test); an Ordered type keeps its path while its frames
    // are in flight, because the receiver orders per link.
    for (int i = 0; i < 6; ++i) EXPECT_EQ(pick(), std::vector<RouterSideId>{f.sides[0]});
    // The same frames unordered: the fourth spills to the radio.
    const DataType plain_ty = register_types("ORDERED_PLAIN", ReliableMode::None, 240).ty;
    const RouterItem plain_frame = frame(plain_ty);
    const FrameHint unordered = FrameHint::of(plain_frame, plain_ty);
    {
        auto st = f.router->state.lock();
        auto picked =
            f.router->apply_route_selection_locked(*st, std::nullopt, f.sides, RouteSelectionOrigin::Discovered(unordered));
        EXPECT_EQ(picked, std::vector<RouterSideId>{f.sides[1]});
    }
    // Once the umbilical has drained, the stream may move; it stays where
    // expected delivery is best.
    f.advance(1'000);
    EXPECT_EQ(pick(), std::vector<RouterSideId>{f.sides[0]});
}

TEST(RoutingMultipathScheduling, RefusalsClockTheDrainRateOfAnUndeclaredLink) {
    // Path 0 is undeclared; path 1 declares 100 kB/s.
    Fixture f("REFUSE", ReliableMode::None, 240, {{0, 1'000}, {100'000, 1'000}});
    // Both drivers take 2 frames per 100 ms (~5 kB/s) and refuse the rest.
    for (int round = 0; round < 40; ++round) {
        for (int i = 0; i < 6; ++i) {
            (*f.busy)[0].store(i >= 2);
            (*f.busy)[1].store(i >= 2);
            f.send(f.ty, 240);
        }
        f.advance(100);
    }
    const auto learned = f.side_stats(0);
    EXPECT_EQ(learned.capacity_source, 2);
    EXPECT_TRUE(learned.estimated_capacity_bps >= 2'000 && learned.estimated_capacity_bps < 20'000)
        << "drained ~5 kB/s: " << learned.estimated_capacity_bps;
    // A refusal window can only under-read the drain rate: a declared rate
    // stays.
    EXPECT_EQ(f.side_stats(1).estimated_capacity_bps, 100'000u);
}

TEST(RoutingMultipathScheduling, LinkEstimatesAreDeclaredAndReported) {
    Fixture f("DECLARE", ReliableMode::None, 40, {UMBILICAL, RADIO});
    const auto radio = f.side_stats(1);
    EXPECT_EQ(radio.estimated_capacity_bps, 25'000u);
    EXPECT_EQ(radio.latency_us, 75'000u);
    EXPECT_EQ(radio.capacity_source, 3);
    EXPECT_EQ(health(radio), "healthy");
    auto bad = f.router->set_side_link_estimate(99, 1, 1);
    ASSERT_TRUE(bad.is_err());
    EXPECT_EQ(bad.error(), TelemetryError::BadArg());
    EXPECT_TRUE(f.router->export_destination_paths().empty());
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
