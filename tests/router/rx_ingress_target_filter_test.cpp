// Port of upstream src/tests/ingress_target_filter.rs (router/ingress.rs
// `targets_only_ingress`, known packed discovery and side ingress).
#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "router.hpp"
#include "../unit/test_support.hpp"

namespace sedsnet::router {
namespace {

struct Fixture {
    std::shared_ptr<Router> node;
    RouterSideId a = 0;
    RouterSideId b = 0;
    std::shared_ptr<std::atomic<uint64_t>> time;
};

void route(const Router& node, RouterSideId side, const std::string& name) {
    const uint64_t now = node.clock->now_ms();
    auto st = node.state.lock();
    DiscoverySideState& entry = st->discovery_routes.get_mut()[side];
    DiscoverySenderState peer;
    peer.last_seen_ms = now;
    peer.advertised_address = packet::sender_address_u32(name);
    entry.announcers[name] = std::make_unique<DiscoverySenderState>(std::move(peer));
    Router::recompute_discovery_side_state(entry);
}

Fixture fixture() {
    test::ensure_common_test_schema();
    auto time = std::make_shared<std::atomic<uint64_t>>(1000);
    auto read = time;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("bridge-under-test"),
                                       make_fn_clock([read]() { return read->load(std::memory_order_relaxed); }));
    const RouterSideId a = node->add_side_packed("shared-can", [](std::span<const uint8_t>) { return Ok(); });
    const RouterSideId b = node->add_side_packed("uplink", [](std::span<const uint8_t>) { return Ok(); });
    node->clear_queues();
    route(*node, a, "DAQ");
    route(*node, a, "VB");
    return Fixture{node, a, b, time};
}

sedsnet::SharedSlice<uint8_t> wire(const std::vector<std::string>& targets, std::optional<wire_format::ReliableHeader> reliable) {
    const DataType ty = *DataType::try_named("BATTERY_STATUS");
    const DataEndpoint ep = *DataEndpoint::try_named("SD_CARD");
    const std::vector<uint8_t> payload(8, 0);
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "VB", 1000,
                               sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)));
    EXPECT_TRUE(packet.is_ok());
    std::vector<uint64_t> hashes;
    for (const auto& s : targets) hashes.push_back(Router::sender_hash(s));
    auto bytes = wire_format::pack_packet_with_wire_contract(*packet, reliable, message_meta(ty).element, hashes);
    EXPECT_TRUE(bytes.is_ok());
    return *bytes;
}

TEST(RxIngressTargetFilter, OverheardFrozenHolderKeepsLivenessWithoutCopyOrRxQueueSlot) {
    auto f = fixture();
    const auto bytes = wire({"DAQ"}, std::nullopt);
    f.time->store(2000, std::memory_order_relaxed);
    auto decoded = f.node->decode_side_transport_frame(f.a, bytes.span());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_FALSE(decoded->has_value());
    ASSERT_TRUE(f.node->rx_packed_queue_from_side(bytes.span(), f.a).is_ok());
    auto st = f.node->state.lock();
    EXPECT_EQ(st->received_queue.len(), 0u);
    EXPECT_EQ(st->discovery_routes.find(f.a)->announcers.at("VB")->last_seen_ms, 2000u);
    EXPECT_TRUE(st->reliable_return_routes.empty());
}

TEST(RxIngressTargetFilter, UnknownMixedLocalOrAlternateHoldersKeepNormalReceive) {
    auto f = fixture();
    for (const std::vector<std::string>& targets : {std::vector<std::string>{"unknown"},
                                                    std::vector<std::string>{"DAQ", "unknown"},
                                                    std::vector<std::string>{"bridge-under-test"}}) {
        auto decoded = f.node->decode_side_transport_frame(f.a, wire(targets, std::nullopt).span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded->has_value());
    }
    route(*f.node, f.b, "DAQ");
    auto decoded = f.node->decode_side_transport_frame(f.a, wire({"DAQ"}, std::nullopt).span());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_TRUE(decoded->has_value());
}

TEST(RxIngressTargetFilter, StaleRoutesManagedValuesAndExplicitPolicyKeepNormalReceive) {
    auto f = fixture();
    const auto bytes = wire({"DAQ"}, std::nullopt);
    f.time->store(1000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1, std::memory_order_relaxed);
    {
        auto decoded = f.node->decode_side_transport_frame(f.a, bytes.span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded->has_value());
    }
    route(*f.node, f.a, "DAQ");
    const DataType ty = *DataType::try_named("BATTERY_STATUS");
    f.node->state.lock()->local_services->managed_variable_types.insert(ty.as_u32());
    {
        auto decoded = f.node->decode_side_transport_frame(f.a, bytes.span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded->has_value());
    }
    f.node->state.lock()->local_services->managed_variable_types.clear();
    f.node->state.lock()->route_overrides.get_mut()[std::make_pair(std::optional<RouterSideId>(f.a), f.b)] = true;
    {
        auto decoded = f.node->decode_side_transport_frame(f.a, bytes.span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded->has_value());
    }
}

TEST(RxIngressTargetFilter, HopReliabilityAndCorruptFramesAreNotSilentlyConsumed) {
    auto f = fixture();
    const auto bytes = wire({"DAQ"}, wire_format::ReliableHeader{0, 1, 0});
    {
        auto decoded = f.node->decode_side_transport_frame(f.a, bytes.span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded->has_value());
    }
    const auto clean = wire({"DAQ"}, std::nullopt);
    std::vector<uint8_t> corrupt(clean.span().begin(), clean.span().end());
    corrupt.back() ^= 1;
    EXPECT_TRUE(wire_format::peek_routing_frame_info(corrupt).is_err());
    // Canonical ingress rejects a bad CRC before anything reads the frame.
    // The optimization must not consume it as a valid overheard frame.
    auto decoded = f.node->decode_side_transport_frame(f.a, corrupt);
    ASSERT_TRUE(decoded.is_err());
    EXPECT_TRUE(decoded.error().is(TelemetryError::Kind::Unpack, "crc32 mismatch"));
}

TEST(RxIngressTargetFilter, RuntimeAddedSchemaAndUnsequencedReliableDataRemainDynamic) {
    auto f = fixture();
    const MessageElement element = MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data);
    const DataEndpoint ep = *DataEndpoint::try_named("SD_CARD");
    auto ty = config::register_data_type_with_description("INGRESS_RUNTIME_PRESSURE_PROBE", "runtime-only schema",
                                                          element, std::span<const DataEndpoint>(&ep, 1),
                                                          ReliableMode::Unordered, 1);
    ASSERT_TRUE(ty.is_ok());
    const std::vector<uint8_t> payload(4, 0);
    auto packet = Packet::make(*ty, std::span<const DataEndpoint>(&ep, 1), "VB", 1000,
                               sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)));
    ASSERT_TRUE(packet.is_ok());
    const uint64_t target = Router::sender_hash("DAQ");
    auto bytes = wire_format::pack_packet_with_wire_contract(
        *packet, wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 0}, element,
        std::span<const uint64_t>(&target, 1));
    ASSERT_TRUE(bytes.is_ok());
    {
        auto decoded = f.node->decode_side_transport_frame(f.a, bytes->span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_FALSE(decoded->has_value());
    }
    ASSERT_TRUE(config::remove_data_type(*ty).is_ok());
    {
        auto decoded = f.node->decode_side_transport_frame(f.a, bytes->span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded->has_value());
    }
}

TEST(RxIngressTargetFilter, KnownDiscoveryChecksCrcOnceAndPreservesLivenessAndRejection) {
    auto f = fixture();
    const RouterSideId side = f.a;
    std::vector<discovery::TopologyBoardNode> boards{
        discovery::TopologyBoardNode{"DAQ", {DataEndpoint::named("SD_CARD")}, {}, {}}};
    {
        auto state = f.node->state.lock();
        DiscoverySideState& route = state->discovery_routes.get_mut().at(side);
        route.announcers.at("DAQ")->topology_boards =
            std::make_shared<std::vector<discovery::TopologyBoardNode>>(boards);
        Router::recompute_discovery_side_state(route);
    }
    auto packet = discovery::build_discovery_topology("DAQ", 2000, boards);
    ASSERT_TRUE(packet.is_ok());
    const auto bytes = wire_format::pack_packet(*packet);
    f.time->store(2000, std::memory_order_relaxed);
    const size_t before = wire_format::crc_verification_count();
    {
        auto decoded = f.node->decode_side_transport_frame(side, bytes.span());
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_FALSE(decoded->has_value());
    }
    EXPECT_EQ(wire_format::crc_verification_count() - before, 1u)
        << "known discovery must not hash the same frame again for liveness";
    EXPECT_EQ(f.node->state.lock()->discovery_routes.find(side)->announcers.at("DAQ")->last_seen_ms, 2000u);
    std::vector<uint8_t> corrupt(bytes.span().begin(), bytes.span().end());
    corrupt.back() ^= 1;
    f.time->store(3000, std::memory_order_relaxed);
    EXPECT_TRUE(f.node->decode_side_transport_frame(side, corrupt).is_err());
    EXPECT_EQ(f.node->state.lock()->discovery_routes.find(side)->announcers.at("DAQ")->last_seen_ms, 2000u)
        << "corrupt discovery cannot keep a route alive";
}

}  // namespace
}  // namespace sedsnet::router
