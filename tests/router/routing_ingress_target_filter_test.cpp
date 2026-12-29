// Port of upstream src/tests/ingress_target_filter.rs: overheard frames whose
// frozen owners all sit behind their ingress side are consumed for liveness
// only; anything else keeps the normal receive path.
#include "routing_support.hpp"

#include "message_meta.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

using router::DiscoverySenderState;

struct Fixture {
    std::shared_ptr<Router> node;
    RouterSideId a = 0;
    RouterSideId b = 0;
    ManualClock time;
};

void route(const Router& node, RouterSideId side, const std::string& name) {
    const uint64_t now = node.clock->now_ms();
    auto st = node.state.lock();
    auto& entry = st->discovery_routes.get_mut()[side];
    auto sender = std::make_unique<DiscoverySenderState>();
    sender->last_seen_ms = now;
    sender->advertised_address = packet::sender_address_u32(name);
    entry.announcers.insert_or_assign(name, std::move(sender));
    Router::recompute_discovery_side_state(entry);
}

Fixture fixture() {
    ensure_common_test_schema();
    Fixture f;
    f.time.set(1000);
    f.node = Router::new_with_clock(RouterConfig::make({}).with_sender("bridge-under-test"), f.time.boxed());
    auto ok = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    f.a = f.node->add_side_packed("shared-can", ok);
    f.b = f.node->add_side_packed("uplink", ok);
    f.node->clear_queues();
    route(*f.node, f.a, "DAQ");
    route(*f.node, f.a, "VB");
    return f;
}

sedsnet::SharedSlice<uint8_t> wire(const std::vector<std::string>& targets, std::optional<wire_format::ReliableHeader> reliable) {
    const DataType ty = *DataType::try_named("BATTERY_STATUS");
    const DataEndpoint ep = *DataEndpoint::try_named("SD_CARD");
    const uint8_t payload[8] = {};
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "VB", 1000,
                               sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload, 8)))
                      .value();
    std::vector<uint64_t> hashes;
    for (const auto& s : targets) hashes.push_back(Router::sender_hash(s));
    return wire_format::pack_packet_with_wire_contract(packet, reliable, message_meta(ty).element, hashes).value();
}

bool decoded_some(const Router& node, RouterSideId side, std::span<const uint8_t> bytes) {
    auto r = node.decode_side_transport_frame(side, bytes);
    EXPECT_TRUE(r.is_ok());
    return r.is_ok() && r.value().has_value();
}

TEST(RoutingIngressTargetFilter, OverheardFrozenHolderKeepsLivenessWithoutCopyOrRxQueueSlot) {
    Fixture f = fixture();
    const auto bytes = wire({"DAQ"}, std::nullopt);
    f.time.set(2000);
    EXPECT_FALSE(decoded_some(*f.node, f.a, bytes));
    ASSERT_TRUE(f.node->rx_packed_queue_from_side(bytes, f.a).is_ok());
    auto st = f.node->state.lock();
    EXPECT_EQ(st->received_queue.len(), 0u);
    EXPECT_EQ(st->discovery_routes.find(f.a)->announcers.find("VB")->second->last_seen_ms, 2000u);
    EXPECT_TRUE(st->reliable_return_routes.empty());
}

TEST(RoutingIngressTargetFilter, UnknownMixedLocalOrAlternateHoldersKeepNormalReceive) {
    Fixture f = fixture();
    for (const std::vector<std::string>& targets : {std::vector<std::string>{"unknown"},
                                                    std::vector<std::string>{"DAQ", "unknown"},
                                                    std::vector<std::string>{"bridge-under-test"}}) {
        EXPECT_TRUE(decoded_some(*f.node, f.a, wire(targets, std::nullopt)));
    }
    route(*f.node, f.b, "DAQ");
    EXPECT_TRUE(decoded_some(*f.node, f.a, wire({"DAQ"}, std::nullopt)));
}

TEST(RoutingIngressTargetFilter, StaleRoutesManagedValuesAndExplicitPolicyKeepNormalReceive) {
    Fixture f = fixture();
    const auto bytes = wire({"DAQ"}, std::nullopt);
    f.time.set(1000 + discovery::DISCOVERY_ROUTE_TTL_MS + 1);
    EXPECT_TRUE(decoded_some(*f.node, f.a, bytes));
    route(*f.node, f.a, "DAQ");
    const DataType ty = *DataType::try_named("BATTERY_STATUS");
    (void)f.node->state.lock()->local_services->managed_variable_types.insert(ty.as_u32());
    EXPECT_TRUE(decoded_some(*f.node, f.a, bytes));
    f.node->state.lock()->local_services->managed_variable_types.clear();
    f.node->state.lock()->route_overrides.get_mut().insert_or_assign(
        std::make_pair(std::optional<RouterSideId>(f.a), f.b), true);
    EXPECT_TRUE(decoded_some(*f.node, f.a, bytes));
}

TEST(RoutingIngressTargetFilter, HopReliabilityAndCorruptFramesAreNotSilentlyConsumed) {
    Fixture f = fixture();
    wire_format::ReliableHeader header;
    header.seq = 1;
    header.ack = 0;
    header.flags = 0;
    EXPECT_TRUE(decoded_some(*f.node, f.a, wire({"DAQ"}, header)));
    std::vector<uint8_t> corrupt = to_vec(wire({"DAQ"}, std::nullopt));
    corrupt.back() ^= 1;
    EXPECT_TRUE(wire_format::peek_routing_frame_info(corrupt).is_err());
    // Canonical ingress rejects a bad CRC before anything reads the frame.
    // The optimization must not consume it as a valid overheard frame.
    auto r = f.node->decode_side_transport_frame(f.a, corrupt);
    ASSERT_TRUE(r.is_err());
    EXPECT_TRUE(r.error().is(TelemetryError::Kind::Unpack, "crc32 mismatch"));
}

TEST(RoutingIngressTargetFilter, RuntimeAddedSchemaAndUnsequencedReliableDataRemainDynamic) {
    Fixture f = fixture();
    const MessageElement element = MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data);
    const DataEndpoint ep = *DataEndpoint::try_named("SD_CARD");
    const DataType ty = config::register_data_type_with_description("INGRESS_RUNTIME_PRESSURE_PROBE",
                                                                    "runtime-only schema", element,
                                                                    std::span<const DataEndpoint>(&ep, 1),
                                                                    ReliableMode::Unordered, 1)
                            .value();
    const uint8_t payload[4] = {};
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "VB", 1000,
                               sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload, 4)))
                      .value();
    wire_format::ReliableHeader header;
    header.seq = 0;
    header.ack = 0;
    header.flags = wire_format::RELIABLE_FLAG_UNSEQUENCED;
    const uint64_t target = Router::sender_hash("DAQ");
    const auto bytes =
        wire_format::pack_packet_with_wire_contract(packet, header, element, std::span<const uint64_t>(&target, 1))
            .value();
    EXPECT_FALSE(decoded_some(*f.node, f.a, bytes));
    ASSERT_TRUE(config::remove_data_type(ty).is_ok());
    EXPECT_TRUE(decoded_some(*f.node, f.a, bytes));
}

TEST(RoutingIngressTargetFilter, KnownDiscoveryChecksCrcOnceAndPreservesLivenessAndRejection) {
    Fixture f = fixture();
    const RouterSideId side = f.a;
    discovery::TopologyBoardNode board;
    board.sender_id = "DAQ";
    board.reachable_endpoints = {DataEndpoint::named("SD_CARD")};
    const std::vector<discovery::TopologyBoardNode> boards{board};
    {
        auto state = f.node->state.lock();
        auto& route_state = state->discovery_routes.get_mut().at(side);
        route_state.announcers.find("DAQ")->second->topology_boards =
            std::make_shared<std::vector<discovery::TopologyBoardNode>>(boards);
        Router::recompute_discovery_side_state(route_state);
    }
    const Packet packet = discovery::build_discovery_topology("DAQ", 2000, boards).value();
    const auto bytes = wire_format::pack_packet(packet);
    f.time.set(2000);
    const size_t before = wire_format::crc_verification_count();
    EXPECT_FALSE(decoded_some(*f.node, side, bytes));
    EXPECT_EQ(wire_format::crc_verification_count() - before, 1u)
        << "known discovery must not hash the same frame again for liveness";
    EXPECT_EQ(f.node->state.lock()->discovery_routes.find(side)->announcers.find("DAQ")->second->last_seen_ms, 2000u);
    std::vector<uint8_t> corrupt = to_vec(bytes);
    corrupt.back() ^= 1;
    f.time.set(3000);
    EXPECT_TRUE(f.node->decode_side_transport_frame(side, corrupt).is_err());
    EXPECT_EQ(f.node->state.lock()->discovery_routes.find(side)->announcers.find("DAQ")->second->last_seen_ms, 2000u)
        << "corrupt discovery cannot keep a route alive";
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
