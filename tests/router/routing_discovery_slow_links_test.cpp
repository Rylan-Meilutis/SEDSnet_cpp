// Port of upstream src/tests/router_tests/discovery_tests/slow_links.rs:
// slow-link liveness, incremental summaries and adaptive capacity.
#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <vector>

#include "routing_relay_support.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;
using router::NetworkVariablePermissions;

void ensure_topology_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto radio = DataEndpoint::try_named("RADIO");
        if (!radio) radio = config::register_endpoint_with_description("RADIO", "test radio endpoint", false).value();
        auto sd_card = DataEndpoint::try_named("SD_CARD");
        if (!sd_card) sd_card = config::register_endpoint_with_description("SD_CARD", "test sd endpoint", false).value();
        if (!DataType::try_named("GPS_DATA")) {
            const std::array<DataEndpoint, 2> eps{*radio, *sd_card};
            (void)config::register_data_type_with_description(
                      "GPS_DATA", "test gps data type",
                      MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps,
                      ReliableMode::None, 1)
                .value();
        }
    });
}

Packet f32_packet(DataType ty, std::vector<float> values, std::vector<DataEndpoint> eps, uint64_t ts) {
    return Packet::from_f32_slice(ty, values, eps, ts).value();
}

EndpointHandler noop_handler(DataEndpoint ep) {
    return EndpointHandler::new_packet_handler(ep, [](const Packet&) -> Result<void> { return Ok(); });
}

bool any_of_type(const std::vector<Packet>& pkts, DataType ty) {
    return std::any_of(pkts.begin(), pkts.end(), [&](const Packet& pkt) { return pkt.data_type() == ty; });
}

const Packet* find_of_type(const std::vector<Packet>& pkts, DataType ty) {
    for (const Packet& pkt : pkts) {
        if (pkt.data_type() == ty) return &pkt;
    }
    return nullptr;
}

size_t wire_bytes(const std::vector<Packet>& pkts) {
    size_t total = 0;
    for (const Packet& pkt : pkts) total += wire_format::pack_packet(pkt).len();
    return total;
}

const diagnostics::RuntimeSideStats* side_named(const diagnostics::RuntimeStatsSnapshot& stats, std::string_view name) {
    for (const auto& side : stats.sides) {
        if (side.side_name == name) return &side;
    }
    return nullptr;
}

discovery::LinkCapabilities canonical_caps() {
    discovery::LinkCapabilities caps;
    caps.version = 1;
    caps.flags = 0;
    caps.profile = discovery::LINK_PROFILE_CANONICAL;
    return caps;
}

}  // namespace

TEST(RoutingDiscoverySlowLinks, LinkProbeSamplesSeedAdaptiveCapacityWithoutSendingProbeFrames) {
    ensure_topology_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId fast = router->add_side_packet("ETHERNET", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterSideId slow = router->add_side_packet("LORA", [](const Packet&) -> Result<void> { return Ok(); });

    ASSERT_TRUE(router->note_side_link_probe_sample(fast, 10'000, 10).is_ok());
    ASSERT_TRUE(router->note_side_link_probe_sample(slow, 250, 5'000).is_ok());

    const auto stats = router->export_runtime_stats();
    const auto* fast_stats = side_named(stats, "ETHERNET");
    const auto* slow_stats = side_named(stats, "LORA");
    ASSERT_NE(fast_stats, nullptr);
    ASSERT_NE(slow_stats, nullptr);
    EXPECT_GT(fast_stats->adaptive.estimated_capacity_bps, slow_stats->adaptive.estimated_capacity_bps);
}

TEST(RoutingDiscoverySlowLinks, SlowLinksGetOnlyLivenessBetweenTopologyChanges) {
    ensure_topology_test_schema();
    ManualClock clock;
    clock.set(5'000);
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig::make({noop_handler(DataEndpoint::named("RADIO"))}),
                                         clock.boxed());
    const RouterSideId side = router->add_side_packet("LORA", seen.handler());

    ASSERT_TRUE(router->note_side_link_probe_sample(side, 250, 5'000).is_ok());
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_TRUE(any_of_type(seen.snapshot(), DataType::DISCOVERY_SCHEMA));

    seen.clear();
    clock.set(10'000);
    auto polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_FALSE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_TRUE(seen.snapshot().empty()) << "slow side should wait for the lightweight ping cadence";

    clock.set(5'000 + discovery::DISCOVERY_SLOW_LINK_PING_INTERVAL_MS);
    polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const auto pkts = seen.snapshot();
    ASSERT_EQ(pkts.size(), 1u);
    EXPECT_EQ(pkts[0].data_type(), DataType::DISCOVERY_ANNOUNCE);
    EXPECT_TRUE(discovery::decode_discovery_announce(pkts[0]).value().empty());
}

TEST(RoutingDiscoverySlowLinks, TopologyChangeSendsOnlyIncrementalRouteSummaryOnSlowLink) {
    ensure_topology_test_schema();
    ManualClock clock;
    clock.set(5'000);
    PacketLog seen;
    auto router = Router::new_with_clock(
        RouterConfig::make({noop_handler(DataEndpoint::named("RADIO"))}).with_sender("BRIDGE"), clock.boxed());
    const RouterSideId slow = router->add_side_packet("SLOW_UPLINK", seen.handler());
    const RouterSideId ingress = router->add_side_packet("LOCAL_BUS", [](const Packet&) -> Result<void> { return Ok(); });
    ASSERT_TRUE(router->note_side_link_probe_sample(slow, 250, 5'000).is_ok());

    // Consume the initial full advertisement. A topology change must update
    // routes immediately without repeating that full graph.
    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    const size_t initial_wire_bytes = wire_bytes(seen.snapshot());
    seen.clear();

    clock.set(10'000);
    {
        const std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD")};
        ASSERT_TRUE(
            router->rx_from_side(discovery::build_discovery_announce("REMOTE_SD", 10'000, eps).value(), ingress).is_ok());
    }

    auto polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    const auto packets = seen.snapshot();
    bool all_incremental = true;
    for (const Packet& pkt : packets) {
        if (pkt.data_type() == DataType::DISCOVERY_TOPOLOGY) {
            all_incremental = all_incremental && discovery::decode_discovery_topology_update(pkt).value().incremental;
        }
    }
    EXPECT_TRUE(all_incremental) << "a route addition must not resend the full topology graph";
    EXPECT_FALSE(any_of_type(packets, DataType::DISCOVERY_SCHEMA)) << "a route addition must not resend the schema";
    const size_t incremental_wire_bytes = wire_bytes(packets);
    EXPECT_LT(incremental_wire_bytes, initial_wire_bytes)
        << "incremental update (" << incremental_wire_bytes << " B) must be smaller than full discovery ("
        << initial_wire_bytes << " B)";
    const Packet* address = find_of_type(packets, DataType::DISCOVERY_ADDRESS);
    ASSERT_NE(address, nullptr) << "topology change must emit an immediate route summary";
    {
        const auto eps = discovery::decode_discovery_address(*address).value().reachable_endpoints;
        EXPECT_NE(std::find(eps.begin(), eps.end(), DataEndpoint::named("SD_CARD")), eps.end())
            << "the new transitive endpoint must be advertised immediately";
    }

    // Repeat the same idempotent delta a small, bounded number of times.
    // Losing one discovery control frame must not postpone convergence until
    // the 120-second full repair snapshot.
    uint64_t retry_at_ms = 10'250;
    uint64_t retry_interval_ms = 500;
    for (uint8_t retry = 1; retry < discovery::DISCOVERY_INCREMENTAL_RETRY_COUNT; ++retry) {
        seen.clear();
        clock.set(retry_at_ms);
        polled = router->poll_discovery();
        ASSERT_TRUE(polled.is_ok());
        EXPECT_TRUE(polled.value());
        ASSERT_TRUE(router->process_tx_queue().is_ok());
        const auto retry_packets = seen.snapshot();
        const Packet* topology = find_of_type(retry_packets, DataType::DISCOVERY_TOPOLOGY);
        ASSERT_NE(topology, nullptr) << "bounded retry must repeat the topology delta";
        const auto update = discovery::decode_discovery_topology_update(*topology).value();
        EXPECT_TRUE(update.incremental);
        EXPECT_TRUE(std::any_of(update.boards.begin(), update.boards.end(),
                                [](const auto& board) { return board.sender_id == "REMOTE_SD"; }));
        retry_at_ms += retry_interval_ms;
        retry_interval_ms *= 2;
    }

    seen.clear();
    clock.set(retry_at_ms);
    polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_TRUE(seen.snapshot().empty()) << "bounded delta retries must stop on a slow link";
}

TEST(RoutingDiscoverySlowLinks, EnablingNetworkVariableForcesFreshSlowLinkAdvertisement) {
    ensure_topology_test_schema();
    ManualClock clock;
    clock.set(5'000);
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("VARIABLE_NODE"), clock.boxed());
    const RouterSideId slow = router->add_side_packet("SLOW_UPLINK", seen.handler());
    ASSERT_TRUE(router->note_side_link_probe_sample(slow, 250, 5'000).is_ok());

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    seen.clear();

    clock.set(10'000);
    ASSERT_TRUE(
        router->enable_network_variable(DataType::named("GPS_DATA"), NetworkVariablePermissions::READ_ONLY).is_ok());
    auto polled = router->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    const auto packets = seen.snapshot();
    EXPECT_FALSE(any_of_type(packets, DataType::DISCOVERY_TOPOLOGY))
        << "network-variable registration must not restart full discovery";
    const Packet* address = find_of_type(packets, DataType::DISCOVERY_ADDRESS);
    ASSERT_NE(address, nullptr) << "network-variable registration must bypass slow full-summary deadline";
    const auto advertised = discovery::decode_discovery_address(*address).value();
    const auto& vars = advertised.reachable_network_variables;
    EXPECT_NE(std::find(vars.begin(), vars.end(), DataType::named("GPS_DATA")), vars.end());
}

TEST(RoutingDiscoverySlowLinks, NewlyDiscoveredVariableOwnerGetsOnlyTheCachedLatestValue) {
    ensure_topology_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    PacketLog owner_seen, unrelated_seen;
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("VARIABLE_WRITER"), zero_clock());
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    const RouterSideId owner_side = router->add_side_packet("owner", owner_seen.handler());
    router->add_side_packet("unrelated", unrelated_seen.handler());

    // With no discovered remote owner, updates remain local instead of being
    // broadcast to every side. Only the latest value matters.
    ASSERT_TRUE(router->set_network_variable(f32_packet(ty, {1.0f, 2.0f, 3.0f}, {endpoint}, 1)).is_ok());
    ASSERT_TRUE(router->set_network_variable(f32_packet(ty, {4.0f, 5.0f, 6.0f}, {endpoint}, 2)).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    EXPECT_FALSE(any_of_type(owner_seen.snapshot(), ty));
    EXPECT_FALSE(any_of_type(unrelated_seen.snapshot(), ty));

    discovery::AddressAdvertisement address;
    address.hostname = "VARIABLE_READER";
    address.address = 42;
    address.requested_address = 0;
    address.mode = discovery::ADDRESS_MODE_DYNAMIC;
    address.state = discovery::ADDRESS_STATE_APPROVED;
    address.birth_ms = 0;
    address.owner_hash = 42;
    address.reachable_network_variables = {ty};
    address.link_capabilities = canonical_caps();
    const Packet advertisement = discovery::build_discovery_address("VARIABLE_READER", 3, address).value();
    ASSERT_TRUE(router->rx_from_side(advertisement, owner_side).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());

    std::vector<std::vector<float>> owner_values;
    for (const Packet& pkt : owner_seen.snapshot()) {
        if (pkt.data_type() == ty) owner_values.push_back(pkt.data_as_f32().value());
    }
    EXPECT_EQ(owner_values, (std::vector<std::vector<float>>{{4.0f, 5.0f, 6.0f}}));
    EXPECT_FALSE(any_of_type(unrelated_seen.snapshot(), ty))
        << "owner discovery must not fan the cached value out to unrelated sides";

    // Repeating the same idempotent advertisement must not replay the value
    // again; only an actual ownership addition triggers it.
    ASSERT_TRUE(router->rx_from_side(advertisement, owner_side).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    EXPECT_EQ(count_packets_of_type(owner_seen.snapshot(), ty), 1u);
}

TEST(RoutingDiscoverySlowLinks, RelaySlowLinksGetOnlyLivenessBetweenTopologyChanges) {
    ManualClock clock;
    clock.set(5'000);
    PacketLog seen;
    auto relay = new_relay(clock.boxed());
    const RelaySideId side = relay->add_side_packet("LORA", seen.handler());

    ASSERT_TRUE(relay->note_side_link_probe_sample(side, 250, 5'000).is_ok());
    ASSERT_TRUE(relay->announce_discovery().is_ok());
    ASSERT_TRUE(relay->process_tx_queue().is_ok());
    EXPECT_TRUE(any_of_type(seen.snapshot(), DataType::DISCOVERY_SCHEMA));

    seen.clear();
    clock.set(5'000 + discovery::DISCOVERY_SLOW_LINK_PING_INTERVAL_MS);
    auto polled = relay->poll_discovery();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(relay->process_tx_queue().is_ok());

    const auto pkts = seen.snapshot();
    ASSERT_EQ(pkts.size(), 1u);
    EXPECT_EQ(pkts[0].data_type(), DataType::DISCOVERY_ANNOUNCE);
    EXPECT_TRUE(discovery::decode_discovery_announce(pkts[0]).value().empty());
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(RoutingDiscoverySlowLinks, TimesyncAnnouncesThrottleOnlyTheMeasuredSlowSide) {
    ManualClock clock;
    clock.set(5'000);
    PacketLog seen_fast, seen_slow;
    timesync::TimeSyncConfig ts_cfg;
    ts_cfg.role = timesync::TimeSyncRole::Source;
    ts_cfg.announce_interval_ms = 1'000;
    auto router = Router::new_with_clock(RouterConfig{}.with_timesync(ts_cfg), clock.boxed());
    const RouterSideId fast = router->add_side_packet("ETHERNET", seen_fast.handler());
    const RouterSideId slow = router->add_side_packet("LORA", seen_slow.handler());
    const std::string local_sender = router->sender().to_string();
    const std::array<std::string_view, 1> local_sources{local_sender};

    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Fanout).is_ok());
    ASSERT_TRUE(router
                    ->rx_from_side(discovery::build_discovery_timesync_sources("FAST_TS", 0, local_sources).value(),
                                   fast)
                    .is_ok());
    ASSERT_TRUE(router
                    ->rx_from_side(discovery::build_discovery_timesync_sources("SLOW_TS", 1, local_sources).value(),
                                   slow)
                    .is_ok());
    ASSERT_TRUE(router->process_rx_queue().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    seen_fast.clear();
    seen_slow.clear();
    ASSERT_TRUE(router->note_side_link_probe_sample(slow, 250, 5'000).is_ok());

    clock.set(6'000);
    auto polled = router->poll_timesync();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_EQ(count_packets_of_type(seen_fast.snapshot(), DataType::TIME_SYNC_ANNOUNCE), 1u);
    EXPECT_EQ(count_packets_of_type(seen_slow.snapshot(), DataType::TIME_SYNC_ANNOUNCE), 1u);

    seen_fast.clear();
    seen_slow.clear();
    clock.set(7'000);
    polled = router->poll_timesync();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_EQ(count_packets_of_type(seen_fast.snapshot(), DataType::TIME_SYNC_ANNOUNCE), 1u);
    EXPECT_EQ(count_packets_of_type(seen_slow.snapshot(), DataType::TIME_SYNC_ANNOUNCE), 0u);
    // A route check must not consume the same slow-link allowance twice. Once
    // allowed, subsequent announcements remain throttled for the full
    // configured interval, then one actual announcement is allowed again.
    seen_fast.clear();
    seen_slow.clear();
    const uint64_t ready = 6000 + discovery::TIMESYNC_SLOW_LINK_MIN_INTERVAL_MS;
    clock.set(ready);
    ASSERT_TRUE(router->note_side_link_probe_sample(slow, 250, 5000).is_ok());
    polled = router->poll_timesync();
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_EQ(count_packets_of_type(seen_fast.snapshot(), DataType::TIME_SYNC_ANNOUNCE), 1u);
    EXPECT_EQ(count_packets_of_type(seen_slow.snapshot(), DataType::TIME_SYNC_ANNOUNCE), 1u);
}
#endif

}  // namespace sedsnet::routing_test
