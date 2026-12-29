// Port of upstream src/tests/tests2.rs: basic smoke tests for simple router
// and relay send/receive paths. (pack_roundtrip_gps,
// header_string_matches_expectation and packet_to_string_formats_floats are
// in tests/unit/packet_test.cpp.)
#include <array>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "routing_relay_support.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::build_discovery_announce;
using discovery::build_discovery_topology;
using discovery::TopologyBoardNode;
using router::EndpointHandler;

/// Upstream `SeenType`: `Arc<Mutex<Option<(DataType, Vec<f32>)>>>`.
struct Seen {
    std::mutex mu;
    std::optional<std::pair<DataType, std::vector<float>>> value;
};
using SeenType = std::shared_ptr<Seen>;

/// Upstream `get_sd_card_handler` (src/tests/mod.rs): an `SD_CARD` handler
/// that checks `GPS_DATA` is f32-sized, decodes the payload as little-endian
/// f32 and records `(type, values)`.
EndpointHandler get_sd_card_handler(SeenType seen) {
    return EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [seen](const Packet& pkt) -> Result<void> {
        // sanity: element sizing must be 4 bytes (f32) for GPS_DATA
        const size_t elems = std::max<size_t>(config::get_message_meta(pkt.data_type()).element.into(), 1);
        const size_t per_elem = get_needed_message_size(pkt.data_type()) / elems;
        EXPECT_EQ(pkt.data_type(), DataType::named("GPS_DATA"));
        EXPECT_EQ(per_elem, 4u) << "GPS_DATA expected f32 elements";

        // decode f32 little-endian
        const auto payload = pkt.payload();
        std::vector<float> vals;
        vals.reserve(payload.size() / 4);
        for (size_t i = 0; i + 4 <= payload.size(); i += 4) {
            float v = 0;
            std::memcpy(&v, payload.data() + i, 4);  // little-endian host (all supported test hosts)
            vals.push_back(v);
        }
        std::lock_guard<std::mutex> lock(seen->mu);
        seen->value = std::make_pair(pkt.data_type(), std::move(vals));
        return Ok();
    });
}

Packet gps(std::array<float, 3> vals, uint64_t ts) {
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    return Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, std::span<const DataEndpoint>(&radio, 1), ts)
        .value();
}

Packet announce_radio(std::string_view sender, uint64_t ts) {
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    return build_discovery_announce(sender, ts, std::span<const DataEndpoint>(&radio, 1)).value();
}

size_t gps_count(const PacketLog& log) { return count_packets_of_type(log.snapshot(), DataType::named("GPS_DATA")); }

/// End-to-end test: `Router::log` -> TX callback (pack/unpack) -> local
/// handler decoding f32 payload.
TEST(RoutingTests2, RouterSendsAndReceives) {
    ensure_common_test_schema();

    // capture spaces
    auto tx_mu = std::make_shared<std::mutex>();
    auto tx_seen = std::make_shared<std::optional<Packet>>();
    SeenType sd_seen_decoded = std::make_shared<Seen>();

    // transmitter: record the unpacked packet we "sent"
    auto transmit = [tx_mu, tx_seen](std::span<const uint8_t> bytes) -> Result<void> {
        SEDS_TRY_ASSIGN(Packet pkt, wire_format::unpack_packet(bytes));
        std::lock_guard<std::mutex> lock(*tx_mu);
        *tx_seen = std::move(pkt);
        return Ok();
    };

    // local SD handler: decode payload to f32s and record (ty, values)
    auto router = Router::new_with_clock(RouterConfig::make({get_sd_card_handler(sd_seen_decoded)}),
                                         StepClock::new_default_box());
    router->add_side_packed("tx", transmit);

    // send GPS_DATA (3 * f32) using Router::log (uses default endpoints from schema)
    const std::array<float, 3> data{1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(router->log<float>(DataType::named("GPS_DATA"), data).is_ok());

    // remote transmitter saw the same type & bytes
    std::optional<Packet> tx_pkt;
    {
        std::lock_guard<std::mutex> lock(*tx_mu);
        tx_pkt = *tx_seen;
    }
    ASSERT_TRUE(tx_pkt.has_value()) << "no tx packet recorded";
    EXPECT_EQ(tx_pkt->data_type(), DataType::named("GPS_DATA"));
    EXPECT_EQ(tx_pkt->payload().size(), 3u * 4u);
    // compare bytes exactly to what log() would have produced
    std::vector<uint8_t> expected(data.size() * 4);
    std::memcpy(expected.data(), data.data(), expected.size());  // little-endian host
    EXPECT_EQ(to_vec(tx_pkt->payload()), expected);

    // local SD handler decoded to f32s and recorded (type, values)
    std::optional<std::pair<DataType, std::vector<float>>> seen;
    {
        std::lock_guard<std::mutex> lock(sd_seen_decoded->mu);
        seen = sd_seen_decoded->value;
    }
    ASSERT_TRUE(seen.has_value()) << "no sd packet recorded";
    EXPECT_EQ(seen->first, DataType::named("GPS_DATA"));
    EXPECT_EQ(seen->second, std::vector<float>(data.begin(), data.end()));
}

TEST(RoutingTests2, RouterLoadBalancingSmokeExercisesPublicRuntimeControls) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;

    auto router = Router::new_with_clock(RouterConfig{}, StepClock::new_default_box());
    const RouterSideId side_a = router->add_side_packet("A", seen_a.handler());
    const RouterSideId side_b = router->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_A", 0), side_a).is_ok());
    ASSERT_TRUE(router->rx_from_side(announce_radio("REMOTE_B", 1), side_b).is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_a, 1).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, side_b, 1).is_ok());

    const Packet pkt = gps({1.0f, 2.0f, 3.0f}, 1);
    const Packet pkt_failover = gps({4.0f, 5.0f, 6.0f}, 2);
    ASSERT_TRUE(router->tx(pkt).is_ok());

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_a, 0).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, side_b, 1).is_ok());
    ASSERT_TRUE(router->tx(pkt_failover).is_ok());

    ASSERT_TRUE(router->clear_route_weight(std::nullopt, side_a).is_ok());
    ASSERT_TRUE(router->clear_route_priority(std::nullopt, side_b).is_ok());
    ASSERT_TRUE(router->clear_source_route_mode(std::nullopt).is_ok());

    const size_t total = seen_a.snapshot().size() + seen_b.snapshot().size();
    EXPECT_EQ(total, 2u);
}

TEST(RoutingTests2, RelayLoadBalancingSmokeExercisesPublicRuntimeControls) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;

    auto relay = new_relay(StepClock::new_default_box());
    const RelaySideId ingress = relay->add_side_packet("INGRESS", ignore_packets());
    const RelaySideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RelaySideId side_b = relay->add_side_packet("B", seen_b.handler());

    ASSERT_TRUE(relay->rx_from_side(side_a, announce_radio("REMOTE_A", 0)).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_b, announce_radio("REMOTE_B", 1)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();

    ASSERT_TRUE(relay->set_source_route_mode(ingress, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(relay->set_route_weight(ingress, side_a, 2).is_ok());
    ASSERT_TRUE(relay->set_route_weight(ingress, side_b, 1).is_ok());
    ASSERT_TRUE(relay->set_source_route_mode(ingress, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(relay->set_route_priority(ingress, side_a, 0).is_ok());
    ASSERT_TRUE(relay->set_route_priority(ingress, side_b, 1).is_ok());

    ASSERT_TRUE(relay->rx_from_side(ingress, gps({1.0f, 2.0f, 3.0f}, 2)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    ASSERT_TRUE(relay->clear_route_weight(ingress, side_a).is_ok());
    ASSERT_TRUE(relay->clear_route_priority(ingress, side_b).is_ok());
    ASSERT_TRUE(relay->clear_source_route_mode(ingress).is_ok());

    EXPECT_EQ(gps_count(seen_a) + gps_count(seen_b), 1u);
}

TEST(RoutingTests2, DiscoveryPrefersDirectTopologyPathOverReflectedRoute) {
    ensure_common_test_schema();
    PacketLog direct_seen;
    PacketLog reflected_seen;
    auto relay = new_relay(StepClock::new_default_box());
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const RelaySideId ingress = relay->add_side_packet("INGRESS", ignore_packets());
    const RelaySideId direct = relay->add_side_packet("DIRECT", direct_seen.handler());
    const RelaySideId reflected = relay->add_side_packet("REFLECTED", reflected_seen.handler());

    const auto node = [](std::string id, std::vector<DataEndpoint> eps, std::vector<std::string> connections) {
        return TopologyBoardNode{std::move(id), std::move(eps), {}, std::move(connections)};
    };
    struct Case {
        RelaySideId side;
        const char* announcer;
        std::vector<TopologyBoardNode> boards;
    };
    const std::vector<Case> cases = {
        {direct,
         "GATEWAY",
         {node("GATEWAY", {}, {"VALVE"}), node("VALVE", {endpoint}, {"GATEWAY"})}},
        {reflected,
         "RF",
         {node("RF", {}, {"GROUND"}), node("GROUND", {}, {"RF", "GATEWAY"}), node("GATEWAY", {}, {"GROUND", "VALVE"}),
          node("VALVE", {endpoint}, {"GATEWAY"})}},
    };
    for (const Case& c : cases) {
        ASSERT_TRUE(relay
                        ->rx_from_side(c.side, build_discovery_announce(c.announcer, 1,
                                                                        std::span<const DataEndpoint>(&endpoint, 1))
                                                   .value())
                        .is_ok());
        ASSERT_TRUE(relay->rx_from_side(c.side, build_discovery_topology(c.announcer, 2, c.boards).value()).is_ok());
    }
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    direct_seen.clear();
    reflected_seen.clear();

    ASSERT_TRUE(relay->rx_from_side(ingress, gps({1.0f, 2.0f, 3.0f}, 3)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());

    EXPECT_EQ(gps_count(direct_seen), 1u);
    EXPECT_EQ(gps_count(reflected_seen), 0u);
}

TEST(RoutingTests2, RelayExplicitFanoutOverridesAdaptiveDiscoverySelection) {
    ensure_common_test_schema();
    PacketLog seen_a;
    PacketLog seen_b;
    auto relay = new_relay(StepClock::new_default_box());
    const RelaySideId ingress = relay->add_side_packet("INGRESS", ignore_packets());
    const RelaySideId side_a = relay->add_side_packet("A", seen_a.handler());
    const RelaySideId side_b = relay->add_side_packet("B", seen_b.handler());
    ASSERT_TRUE(relay->rx_from_side(side_a, announce_radio("A", 1)).is_ok());
    ASSERT_TRUE(relay->rx_from_side(side_b, announce_radio("B", 1)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    seen_a.clear();
    seen_b.clear();
    ASSERT_TRUE(relay->set_source_route_mode(ingress, RouteSelectionMode::Fanout).is_ok());
    ASSERT_TRUE(relay->rx_from_side(ingress, gps({1.0f, 2.0f, 3.0f}, 2)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_EQ(gps_count(seen_a), 1u);
    EXPECT_EQ(gps_count(seen_b), 1u);
}

/// TX router enqueues packets, flushes to a `TestBus`, and an RX router
/// consumes them from its receive queue and delivers to a local handler.
TEST(RoutingTests2, QueuedRoundtripBetweenTwoRouters) {
    ensure_common_test_schema();
    // --- Set up a TX router that only sends (no local endpoints) ---
    FrameLog bus;
    auto tx_router = Router::new_with_clock(RouterConfig{}, StepClock::new_default_box());
    tx_router->add_side_packed("tx", bus.handler());

    // --- Set up an RX router with a local SD handler that decodes f32 payloads ---
    SeenType seen = std::make_shared<Seen>();
    auto rx_router = Router::new_with_clock(RouterConfig::make({get_sd_card_handler(seen)}),
                                            StepClock::new_default_box());
    // RX router does not transmit in this test
    rx_router->add_side_packed("tx", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });

    // --- 1) Sender enqueues a packet for TX ---
    const std::array<float, 3> data{1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(tx_router->log_queue<float>(DataType::named("GPS_DATA"), data).is_ok());

    // --- 2) Flush TX queue -> pushes wire frames into TestBus ---
    ASSERT_TRUE(tx_router->process_tx_queue().is_ok());

    // --- 3) Deliver captured frames into RX router's *received queue* ---
    std::vector<std::vector<uint8_t>> gps_frames;
    for (const auto& frame : bus.snapshot()) {
        if (packed_frame_type(frame) == DataType::named("GPS_DATA")) gps_frames.push_back(frame);
    }
    ASSERT_EQ(gps_frames.size(), 1u) << "expected exactly one GPS_DATA TX frame";
    for (const auto& frame : gps_frames) ASSERT_TRUE(rx_router->rx_packed_queue(frame).is_ok());

    // --- 4) Drain RX queue -> invokes local handlers ---
    ASSERT_TRUE(rx_router->process_rx_queue().is_ok());

    // --- Assertions: handler got the right data ---
    std::lock_guard<std::mutex> lock(seen->mu);
    ASSERT_TRUE(seen->value.has_value()) << "no packet delivered";
    EXPECT_EQ(seen->value->first, DataType::named("GPS_DATA"));
    EXPECT_EQ(seen->value->second, std::vector<float>(data.begin(), data.end()));
}

/// Demonstrate "self-delivery" by feeding packed frames from a router's own
/// TX back into its RX queue.
TEST(RoutingTests2, QueuedSelfDeliveryViaReceiveQueue) {
    ensure_common_test_schema();
    FrameLog bus;
    auto router = Router::new_with_clock(RouterConfig{}, StepClock::new_default_box());
    router->add_side_packed("tx", bus.handler());

    // Enqueue for transmit
    const std::array<float, 3> gps_a{10.0f, 10.25f, 10.5f};
    ASSERT_TRUE(router->log_queue<float>(DataType::named("GPS_DATA"), gps_a).is_ok());
    const std::array<float, 2> battery{10.0f, 10.25f};
    ASSERT_TRUE(router->log_queue<float>(DataType::named("BATTERY_STATUS"), battery).is_ok());
    const std::array<float, 3> gps_b{10.0f, 10.25f, 10.2f};
    ASSERT_TRUE(router->log_queue<float>(DataType::named("GPS_DATA"), gps_b).is_ok());
    // Flush -> frame appears on the "bus"
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    const auto frames = bus.snapshot();
    EXPECT_EQ(count_packed_frames_of_type(frames, DataType::named("GPS_DATA")), 2u);
    EXPECT_EQ(count_packed_frames_of_type(frames, DataType::named("BATTERY_STATUS")), 1u);

    // Feed back into *the same* router's received queue
    ASSERT_FALSE(frames.empty());
    ASSERT_TRUE(router->rx_packed_queue(frames[0]).is_ok());

    // Now draining the received queue should dispatch to any matching local
    // endpoints. (This router has no endpoints; this test just proves the
    // queue path is exercised.)
    ASSERT_TRUE(router->process_rx_queue().is_ok());
}

}  // namespace
}  // namespace sedsnet::routing_test
