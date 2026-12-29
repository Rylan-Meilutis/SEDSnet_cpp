// Port of upstream src/tests/schema_receive_progress.rs: exact captured
// receiver progress must not request a redundant active catalog. The capture
// fixture (src/tests/fixtures/schema-progress-20261027.json upstream) is
// copied unmodified to tests/router/data/.
#include <cstdio>
#include <cstdlib>

#include "../unit/side_transport_test_support.hpp"
#include "json_value.hpp"
#include "routing_schema_support.hpp"

// `#[cfg(all(test, feature = "std"))]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::routing_test {
namespace {

using std::memory_order_relaxed;

struct Receiver {
    RouterPtr router;
    RouterSideId side;
    std::shared_ptr<std::atomic<uint64_t>> clock;
    PacketLog sent;
};

Receiver receiver() {
    ensure_common_test_schema();
    auto clock = shared_time(0);
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("GS"), atomic_clock(clock));
    PacketLog sent;
    const RouterSideId side = router->add_side_packet("radio", sent.handler());
    return Receiver{router, side, clock, sent};
}

void missing(const Router& router, RouterSideId side, std::string_view name, uint32_t address, uint64_t now,
             uint64_t due) {
    auto st = router.state.lock();
    insert_announcer(*st, side, std::string(name), full_topology_peer(address, now));
    st->discovery_side_throttle[side].next_schema_request_ms = due;
}

size_t requests(const Router& router, const PacketLog& sent) {
    EXPECT_TRUE(router.drain_queues_with_timeout(0).is_ok());
    return count_type(sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
}

const json::JsonValue* field(const json::JsonValue& object, std::string_view key) {
    for (const auto& [k, v] : object.object) {
        if (k == key) return &v;
    }
    return nullptr;
}

struct Frame {
    uint64_t at_us;
    std::vector<uint8_t> bytes;
};

/// `fixture()["frames"]`, decoded.
std::vector<Frame> fixture_frames() {
    static const std::vector<Frame> frames = [] {
        const std::string text = test::read_file(std::string(SEDSNET_TEST_FIXTURES) +
                                                 "/../router/data/schema-progress-20261027.json");
        json::JsonParser parser(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
        json::JsonValue root;
        if (!parser.parse_content(root)) std::abort();
        std::vector<Frame> out;
        const json::JsonValue* list = field(root, "frames");
        if (list == nullptr) std::abort();
        for (const json::JsonValue& v : list->array) {
            Frame f;
            f.at_us = field(v, "at_us")->u;
            for (const json::JsonValue& b : field(v, "bytes")->array) f.bytes.push_back(static_cast<uint8_t>(b.u));
            // Captured from a SEDSnet 6 station and re-encoded
            // (tools/wire_v6_to_v7.py).
            EXPECT_EQ(f.bytes.front(), side_transport::SIDE_TRANSPORT_KIND_CHUNK);
            out.push_back(std::move(f));
        }
        return out;
    }();
    return frames;
}

void captured_same_peer_progress_body() {
    Receiver r = receiver();
    const auto frames = fixture_frames();
    // Actual retained RF topology advertises an assigned numeric address; its
    // captured canonical schema uses the legacy hash accepted at completion.
    missing(*r.router, r.side, "RF", 3757742741u, 4620, 4620);
    for (const Frame& v : frames) {
        const uint64_t now = v.at_us / 1000;
        if (now > 4620) break;
        r.clock->store(now, memory_order_relaxed);
        auto decoded = r.router->decode_side_transport_frame(r.side, v.bytes);
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_FALSE(decoded.value().has_value());
    }
    r.clock->store(4620, memory_order_relaxed);
    ASSERT_TRUE(r.router->poll_discovery_announce().is_ok());
    EXPECT_EQ(requests(*r.router, r.sent), 0u) << "captured peer RF is actively sending this catalog; requesting "
                                                   "another creates a fresh pending response";
    EXPECT_FALSE(announcer(*r.router->state.lock(), r.side, "RF").has_schema)
        << "incomplete progress is not schema completion";
    for (const Frame& v : frames) {
        const uint64_t now = v.at_us / 1000;
        if (now <= 4620) continue;
        r.clock->store(now, memory_order_relaxed);
        auto decoded = r.router->decode_side_transport_frame(r.side, v.bytes);
        ASSERT_TRUE(decoded.is_ok());
        if (decoded.value()) {
            auto p = wire_format::unpack_packet(*decoded.value());
            ASSERT_TRUE(p.is_ok());
            EXPECT_EQ(p.value().data_type(), DataType::DISCOVERY_SCHEMA);
            ASSERT_TRUE(r.router->learn_discovery_packet(p.value(), r.side, true).is_ok());
        }
    }
    EXPECT_TRUE(announcer(*r.router->state.lock(), r.side, "RF").has_schema);
    r.clock->store(6000, memory_order_relaxed);
    ASSERT_TRUE(r.router->poll_discovery_announce().is_ok());
    EXPECT_EQ(requests(*r.router, r.sent), 0u);
}

TEST(RoutingSchemaReceiveProgress, CapturedSamePeerProgressDefersRedundantSchemaRequestUntilComplete) {
    // Upstream re-runs this test in a child process (SEDS_SCHEMA_PROGRESS_CAPTURE_CHILD)
    // so the captured catalog merges into a fresh registry, untouched by the
    // schema other tests in the binary registered; gtest's "threadsafe"
    // death-test style re-executes the binary for just this test.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            captured_same_peer_progress_body();
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(RoutingSchemaReceiveProgress, DuplicatesStallAndExpiryResumeTheOriginalDueRecovery) {
    Receiver r = receiver();
    const auto first = fixture_frames()[0].bytes;
    missing(*r.router, r.side, "RF", 3997908571u, 3001, 1500);
    r.clock->store(1000, memory_order_relaxed);
    ASSERT_TRUE(r.router->decode_side_transport_frame(r.side, first).is_ok());
    r.clock->store(1500, memory_order_relaxed);
    ASSERT_TRUE(r.router->poll_discovery_announce().is_ok());
    EXPECT_EQ(requests(*r.router, r.sent), 0u);
    EXPECT_EQ(r.router->state.lock()->discovery_side_throttle.at(r.side).next_schema_request_ms, 1500u)
        << "progress cannot push out the existing recovery deadline";
    r.clock->store(2000, memory_order_relaxed);
    ASSERT_TRUE(r.router->decode_side_transport_frame(r.side, first).is_ok());
    r.clock->store(3000, memory_order_relaxed);
    ASSERT_TRUE(r.router->poll_discovery_announce().is_ok());
    EXPECT_EQ(requests(*r.router, r.sent), 0u) << "exactly2s retains the existing assembly";
    r.clock->store(3001, memory_order_relaxed);
    ASSERT_TRUE(r.router->poll_discovery_announce().is_ok());
    EXPECT_EQ(requests(*r.router, r.sent), 1u)
        << "duplicate/replayed fragments cannot suppress the due request beyond2s useful inactivity";
    r.router->expire_side_chunks();
    EXPECT_TRUE(r.router->state.lock()->side_transport.at(r.side)->rx_chunks.empty());
}

TEST(RoutingSchemaReceiveProgress, UnrelatedPeerOrTransferCannotDeferSchemaRecovery) {
    for (bool other_peer : {false, true}) {
        Receiver r = receiver();
        const auto frames = fixture_frames();
        missing(*r.router, r.side, other_peer ? "PB" : "RF", other_peer ? 213986670u : 3997908571u, 1500, 1500);
        r.clock->store(1000, memory_order_relaxed);
        if (other_peer) {
            ASSERT_TRUE(r.router->decode_side_transport_frame(r.side, frames[0].bytes).is_ok());
        } else {
            const DataEndpoint ep = DataEndpoint::DISCOVERY;
            auto packet = Packet::make(DataType::DISCOVERY_TOPOLOGY, std::span<const DataEndpoint>(&ep, 1), "RF", 1000,
                                       arc_bytes(std::vector<uint8_t>(1000, 0)));
            ASSERT_TRUE(packet.is_ok());
            auto canonical = wire_format::pack_packet(packet.value());
            const std::string_view rf = "RF";
            auto split = side_transport::SideTransportFrames::split(
                router_bytes(canonical), 192, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(rf.data()), 2));
            ASSERT_TRUE(split.is_ok());
            auto first = split.value().next();
            ASSERT_TRUE(first.has_value());
            ASSERT_TRUE(r.router->decode_side_transport_frame(r.side, *first).is_ok());
        }
        r.clock->store(1500, memory_order_relaxed);
        ASSERT_TRUE(r.router->poll_discovery_announce().is_ok());
        EXPECT_EQ(requests(*r.router, r.sent), 1u)
            << "other-peer schema and unrelated large transfers must not defer this peer's request";
    }
}

TEST(RoutingSchemaReceiveProgress, RestartWithoutFirstChunkAndCorruptFragmentKeepRecovery) {
    for (bool corrupt : {false, true}) {
        Receiver r = receiver();
        const auto frames = fixture_frames();
        missing(*r.router, r.side, "RF", 3997908571u, 1500, 1500);
        r.clock->store(1000, memory_order_relaxed);
        if (corrupt) {
            auto first = frames[0].bytes;
            first[15] ^= 1;
            EXPECT_TRUE(r.router->decode_side_transport_frame(r.side, first).is_err());
        } else {
            ASSERT_TRUE(r.router->decode_side_transport_frame(r.side, frames[1].bytes).is_ok());
        }
        r.clock->store(1500, memory_order_relaxed);
        ASSERT_TRUE(r.router->poll_discovery_announce().is_ok());
        EXPECT_EQ(requests(*r.router, r.sent), 1u) << "no valid first header means no suppression of restart recovery";
    }
}

// Offline peer-identity audit (`#[ignore]` upstream). Without capture
// arguments it validates the bundled actual-codec peer fixture.
// Not ported: the external-capture branch (SEDS_SCHEMA_PEER_AUDIT_INPUT /
// _OUTPUT set): an offline diagnostic that decodes a capture file supplied
// at run time and writes a JSON report about it; it checks the capture's
// contents, not library behaviour, and no capture ships with upstream.
TEST(RoutingSchemaReceiveProgress, DISABLED_AuditCapturedCanSchemaPeers) {
    if (std::getenv("SEDS_SCHEMA_PEER_AUDIT_INPUT") == nullptr && std::getenv("SEDS_SCHEMA_PEER_AUDIT_OUTPUT") == nullptr) {
        captured_same_peer_progress_body();
        return;
    }
    GTEST_SKIP() << "external capture audit not ported";
}

TEST(RoutingSchemaReceiveProgress, ProgressiveCatalogClosedLoopAvoidsASecondFullResponse) {
    const auto frames = fixture_frames();
    std::vector<uint8_t> canonical;
    for (const Frame& v : frames) {
        auto parsed = test::test_parse_chunk_frame(v.bytes);
        ASSERT_TRUE(parsed.has_value());
        const auto payload = std::get<3>(*parsed);
        canonical.insert(canonical.end(), payload.begin(), payload.end());
    }
    auto initial = wire_format::unpack_packet(canonical);
    ASSERT_TRUE(initial.is_ok());
    auto clock = shared_time(0);
    auto producer = Router::new_with_clock(RouterConfig{}.with_sender("RF"), atomic_clock(clock));
    auto quota = std::make_shared<std::atomic<size_t>>(0);
    FrameLog emitted;
    auto emit = emitted.handler();
    const RouterSideId pside = producer->add_side_packed_with_options(
        "radio",
        [quota, emit](std::span<const uint8_t> bytes) -> Result<void> {
            if (!take_credit(*quota)) return Err(TelemetryError::Io("side tx busy"));
            return emit(bytes);
        },
        RouterSideOptions{}.with_small_packet_transport(192));
    ASSERT_TRUE(
        producer->state.lock()->push_transmit(to_side_queued(pside, RouterItem::from_packet(initial.value()), 253)).is_ok());
    auto receiver_router = Router::new_with_clock(RouterConfig{}.with_sender("GS"), atomic_clock(clock));
    auto request_count = std::make_shared<std::atomic<size_t>>(0);
    std::weak_ptr<Router> peer = producer;
    const RouterSideId side =
        receiver_router->add_side_packet("radio", [request_count, peer, pside](const Packet& packet) -> Result<void> {
            if (packet.data_type() == DataType::DISCOVERY_SCHEMA_REQUEST) {
                request_count->fetch_add(1, memory_order_relaxed);
                SEDS_TRY(peer.lock()->learn_discovery_packet(packet, pside, true));
            }
            return Ok();
        });
    missing(*receiver_router, side, "RF", 3757742741u, 6500, 1000);
    size_t catalogs = 0;
    size_t schema_wire_bytes = 0;
    for (uint64_t ms = 0; ms <= 6500; ms += 100) {
        clock->store(ms, memory_order_relaxed);
        quota->store(1, memory_order_relaxed);
        ASSERT_TRUE(producer->poll_schema_response_on_side(pside).is_ok());
        ASSERT_TRUE(producer->drain_queues_with_timeout(0).is_ok());
        for (const auto& bytes : emitted.take()) {
            if (!bytes.empty() && bytes.front() == 0x61) schema_wire_bytes += bytes.size();
            auto decoded = receiver_router->decode_side_transport_frame(side, bytes);
            ASSERT_TRUE(decoded.is_ok());
            if (decoded.value()) {
                auto packet = wire_format::unpack_packet(*decoded.value());
                ASSERT_TRUE(packet.is_ok());
                if (packet.value().data_type() == DataType::DISCOVERY_SCHEMA) {
                    ASSERT_TRUE(discovery::decode_discovery_schema(packet.value()).is_ok());
                    receiver_router->note_schema_received(side, packet.value().sender());
                    catalogs += 1;
                }
            }
        }
        ASSERT_TRUE(receiver_router->poll_discovery_announce().is_ok());
        ASSERT_TRUE(receiver_router->drain_queues_with_timeout(0).is_ok());
    }
    (void)schema_wire_bytes;
    EXPECT_EQ(request_count->load(memory_order_relaxed), 0u);
    EXPECT_EQ(catalogs, 1u) << "a retry during useful prefix progress must not schedule a second full catalog";
}

}  // namespace
}  // namespace sedsnet::routing_test
#endif  // SEDSNET_FEATURE_STD
