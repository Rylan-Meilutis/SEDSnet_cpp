// Port of upstream src/tests/returning_owner.rs.
//
// R2-C (combined round): after an RRLS takeover the primary station came back,
// announced itself and sent its Abort, yet RF addressed every
// BOARD_STATE_STATUS to the RRLS alone for 5.4 s. Two GROUND_STATION hosts
// share RF's one radio side; a host re-heard after its route aged must be an
// owner of the next frame queued.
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

using SharedClock = std::shared_ptr<std::atomic<uint64_t>>;

struct Sent {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
    void clear() {
        std::lock_guard<std::mutex> g(m);
        frames.clear();
    }
};

std::pair<DataType, DataEndpoint> status_type() {
    sedsnet::test::ensure_common_test_schema();
    auto ep = config::register_endpoint("RETURNING_OWNER_STATION", false);
    EXPECT_TRUE(ep.is_ok());
    DataEndpoint e = ep.value();
    auto ty = config::register_data_type_with_description(
        "RETURNING_OWNER_STATUS", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&e, 1), ReliableMode::Unordered, 16);
    EXPECT_TRUE(ty.is_ok());
    return {ty.value(), e};
}

struct Fixture {
    std::shared_ptr<Router> rf;
    RouterSideId radio;
    DataType ty;
    DataEndpoint ep;
    SharedClock clock;
    std::shared_ptr<Sent> sent;
};

/// `fixture` / `station_fixture`: a router named `name` with one captured
/// radio side.
Fixture make_fixture(std::string_view name) {
    auto [ty, ep] = status_type();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto rf = Router::new_with_clock(RouterConfig::make({}).with_sender(name), manual_clock(clock));
    auto sent = std::make_shared<Sent>();
    RouterSideId radio = rf->add_side_packed("radio", [sent](std::span<const uint8_t> bytes) {
        std::lock_guard<std::mutex> g(sent->m);
        sent->frames.emplace_back(bytes.begin(), bytes.end());
        return Ok();
    });
    return Fixture{rf, radio, ty, ep, clock, sent};
}

void announce(const Router& rf, RouterSideId radio, std::string_view who, DataEndpoint ep, uint64_t at) {
    auto packet = discovery::build_discovery_announce(who, at, std::span<const DataEndpoint>(&ep, 1));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(rf.rx_from_side(packet.value(), radio).is_ok());
    ASSERT_TRUE(rf.process_all_queues_with_timeout(0).is_ok());
}

Packet status_packet(DataType ty, DataEndpoint ep, std::string_view sender, uint64_t at) {
    const uint8_t one[1] = {1};
    auto p = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, at, bytes_of(one));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

std::vector<uint64_t> owners_of(const Router& rf, uint64_t id) {
    auto st = rf.state.lock();
    std::vector<uint64_t> out;
    auto it = st->end_to_end_reliable_tx.find(id);
    if (it != st->end_to_end_reliable_tx.end()) {
        for (const auto& [owner, side] : it->second->pending_destinations) out.push_back(owner);
    }
    return out;
}

std::vector<uint64_t> queue_status(const Router& rf, DataType ty, DataEndpoint ep, uint64_t at) {
    Packet packet = status_packet(ty, ep, "RF", at);
    uint64_t id = packet.packet_id();
    EXPECT_TRUE(rf.tx_packed_queue(wire_format::pack_packet(packet)).is_ok());
    (void)rf.process_all_queues_with_timeout(0);
    return owners_of(rf, id);
}

bool contains(const std::vector<uint64_t>& v, uint64_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }

size_t topology_requests(Sent& sent) {
    std::lock_guard<std::mutex> g(sent.m);
    size_t n = 0;
    for (const auto& b : sent.frames) {
        auto f = wire_format::peek_frame_info(b);
        if (f.is_ok() && f.value().envelope.ty == DataType::DISCOVERY_TOPOLOGY_REQUEST) ++n;
    }
    return n;
}

discovery::TopologyBoardNode board(std::string_view id, std::vector<DataEndpoint> eps,
                                   std::vector<std::string> peers) {
    discovery::TopologyBoardNode b;
    b.sender_id = std::string(id);
    b.reachable_endpoints = std::move(eps);
    b.connections = std::move(peers);
    return b;
}

TEST(ReliableReturningOwner, AStationReheardAfterItsRouteAgedOwnsTheNextFrame) {
    Fixture f = make_fixture("RF");
    uint64_t gs = Router::sender_hash("GS");
    uint64_t rrls = Router::sender_hash("RRLS");
    announce(*f.rf, f.radio, "GS", f.ep, 1'000);
    announce(*f.rf, f.radio, "RRLS", f.ep, 1'000);
    auto both = queue_status(*f.rf, f.ty, f.ep, 1'100);
    EXPECT_TRUE(contains(both, gs) && contains(both, rrls)) << "both stations own a status";
    // The primary is cut for 45 s while the RRLS keeps announcing.
    for (uint64_t t = 6'000; t <= 46'000; t += 5'000) {
        f.clock->store(t);
        announce(*f.rf, f.radio, "RRLS", f.ep, t);
    }
    EXPECT_EQ(queue_status(*f.rf, f.ty, f.ep, 46'100), std::vector<uint64_t>{rrls})
        << "the silent primary's route aged out";
    // The primary returns and announces itself.
    f.clock->store(47'000);
    announce(*f.rf, f.radio, "GS", f.ep, 47'000);
    auto back = queue_status(*f.rf, f.ty, f.ep, 47'100);
    EXPECT_TRUE(contains(back, gs)) << "the returning primary owns the next status";
}

// The R2-C mechanism: a peer heard again that no topology describes with
// endpoints is asked for its topology at once (one request per side), and owns
// the next status once that arrives.
TEST(ReliableReturningOwner, AReturningPeerThatNoTopologyDescribesIsAskedForItsTopology) {
    Fixture f = make_fixture("RF");
    uint64_t gs = Router::sender_hash("GS");
    uint64_t rrls = Router::sender_hash("RRLS");
    auto topology = [&](std::string_view who, uint64_t at, std::vector<discovery::TopologyBoardNode> boards) {
        auto packet = discovery::build_discovery_topology(who, at, boards);
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(f.rf->rx_from_side(packet.value(), f.radio).is_ok());
        ASSERT_TRUE(f.rf->process_all_queues_with_timeout(0).is_ok());
    };
    // Cut: the RRLS describes itself and lists the primary with no endpoints.
    f.clock->store(50'000);
    topology("RRLS", 50'000, {board("RRLS", {f.ep}, {"GS", "RF"}), board("GS", {}, {"RRLS"})});
    EXPECT_EQ(queue_status(*f.rf, f.ty, f.ep, 50'100), std::vector<uint64_t>{rrls});
    // The primary returns with an empty keepalive announce.
    f.clock->store(56'000);
    auto keepalive = discovery::build_discovery_announce("GS", 56'000, {});
    ASSERT_TRUE(keepalive.is_ok());
    ASSERT_TRUE(f.rf->rx_from_side(keepalive.value(), f.radio).is_ok());
    ASSERT_TRUE(f.rf->process_all_queues_with_timeout(0).is_ok());
    f.sent->clear();
    std::optional<uint64_t> asked_at;
    for (uint64_t t = 56'000; t <= 62'000; t += 100) {
        f.clock->store(t);
        ASSERT_TRUE(f.rf->poll_discovery().is_ok());
        ASSERT_TRUE(f.rf->process_all_queues_with_timeout(0).is_ok());
        if (topology_requests(*f.sent) > 0) {
            asked_at = t;
            break;
        }
    }
    ASSERT_TRUE(asked_at.has_value()) << "the returning primary is asked for its topology";
    EXPECT_LE(*asked_at - 56'000, discovery::DISCOVERY_BASELINE_GRACE_MS) << "asked ms after it was heard";
    // Its topology arrives: it owns the next status; a frame already queued
    // keeps its owners.
    uint64_t earlier;
    {
        Packet packet = status_packet(f.ty, f.ep, "RF", *asked_at);
        earlier = packet.packet_id();
        ASSERT_TRUE(f.rf->tx_packed_queue(wire_format::pack_packet(packet)).is_ok());
        (void)f.rf->process_all_queues_with_timeout(0);
    }
    topology("GS", *asked_at + 50, {board("GS", {f.ep}, {"RF", "RRLS"})});
    auto next = queue_status(*f.rf, f.ty, f.ep, *asked_at + 100);
    EXPECT_TRUE(contains(next, gs) && contains(next, rrls)) << "the primary owns the next status";
    EXPECT_EQ(owners_of(*f.rf, earlier), std::vector<uint64_t>{rrls}) << "a frame already queued keeps its owners";
}

// A silent, departed owner still ages out as before.
TEST(ReliableReturningOwner, ADepartedOwnerStillAgesOut) {
    Fixture f = make_fixture("RF");
    uint64_t gs = Router::sender_hash("GS");
    uint64_t rrls = Router::sender_hash("RRLS");
    announce(*f.rf, f.radio, "GS", f.ep, 1'000);
    announce(*f.rf, f.radio, "RRLS", f.ep, 1'000);
    for (uint64_t t = 6'000; t <= 36'000; t += 5'000) {
        f.clock->store(t);
        announce(*f.rf, f.radio, "RRLS", f.ep, t);
        ASSERT_TRUE(f.rf->poll_discovery().is_ok());
    }
    auto owners = queue_status(*f.rf, f.ty, f.ep, 36'100);
    EXPECT_EQ(owners, std::vector<uint64_t>{rrls}) << "the silent GS aged out";
    EXPECT_FALSE(contains(owners, gs));
}

// R3-C: data from a sender that no fresh announcer or topology describes asks
// that side for topology within the baseline grace; while it stays undescribed
// the request repeats every DISCOVERY_TOPOLOGY_RETRY_MS (1 s), backing off.
TEST(ReliableReturningOwner, DataFromAnUndescribedSenderAsksForTopologyAndRetriesQuickly) {
    Fixture f = make_fixture("GS");
    // RF was known, then the cut aged it out.
    {
        auto packet = discovery::build_discovery_announce("RF", 1'000, std::span<const DataEndpoint>(&f.ep, 1));
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(f.rf->rx_from_side(packet.value(), f.radio).is_ok());
        ASSERT_TRUE(f.rf->process_all_queues_with_timeout(0).is_ok());
    }
    for (uint64_t t = 2'000; t <= 40'000; t += 1'000) {
        f.clock->store(t);
        ASSERT_TRUE(f.rf->poll_discovery().is_ok());
        ASSERT_TRUE(f.rf->process_all_queues_with_timeout(0).is_ok());
    }
    f.sent->clear();
    std::vector<uint64_t> asked;
    auto hear_rf = [&](uint64_t t) {
        f.clock->store(t);
        ASSERT_TRUE(f.rf->rx_from_side(status_packet(f.ty, f.ep, "RF", t), f.radio).is_ok());
        ASSERT_TRUE(f.rf->poll_discovery().is_ok());
        ASSERT_TRUE(f.rf->process_all_queues_with_timeout(0).is_ok());
    };
    // RF's data is heard again; no discovery packet from it yet.
    for (uint64_t t = 40'000; t <= 44'000; t += 100) {
        hear_rf(t);
        if (topology_requests(*f.sent) > asked.size()) asked.push_back(t);
    }
    ASSERT_FALSE(asked.empty()) << "data from the undescribed RF asks for topology";
    EXPECT_LE(asked[0] - 40'000, discovery::DISCOVERY_BASELINE_GRACE_MS + 100);
    ASSERT_GE(asked.size(), 2u);
    EXPECT_LE(asked[1] - asked[0], discovery::DISCOVERY_TOPOLOGY_RETRY_MS + 100)
        << "an unanswered request is repeated within 1 s";
    // Still undescribed: the retry backs off (1, 2, 4, then 5 s), never storms.
    for (uint64_t t = 44'100; t <= 80'000; t += 100) {
        hear_rf(t);
        if (topology_requests(*f.sent) > asked.size()) asked.push_back(t);
    }
    for (size_t i = 1; i < asked.size(); ++i) {
        EXPECT_GE(asked[i] - asked[i - 1] + 100, discovery::DISCOVERY_TOPOLOGY_RETRY_MS) << "backs off";
    }
    EXPECT_LE(asked.size(), 4u) << "no storm over 40 s";
    // RF's topology arrives: no further requests.
    std::vector<discovery::TopologyBoardNode> boards{board("RF", {f.ep}, {"GS"})};
    auto topo = discovery::build_discovery_topology("RF", 80'000, boards);
    ASSERT_TRUE(topo.is_ok());
    ASSERT_TRUE(f.rf->rx_from_side(topo.value(), f.radio).is_ok());
    ASSERT_TRUE(f.rf->process_all_queues_with_timeout(0).is_ok());
    f.sent->clear();
    for (uint64_t t = 80'100; t <= 86'000; t += 100) hear_rf(t);
    EXPECT_EQ(topology_requests(*f.sent), 0u) << "a described sender asks for nothing";
}

// Not ported: replay_r2c_rf_status_owners (#[ignore]d upstream; replays an
// external radio trace named by environment variables and only prints).

}  // namespace
