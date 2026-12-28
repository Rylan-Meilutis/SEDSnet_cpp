// Port of upstream src/tests/best_effort_endpoint_fanout.rs (a c_api test
// module): actual publications must retain independent endpoint roles while
// selecting one path among redundant alternatives for the same role.
//
// Upstream publishes through `seds_router_log_typed(.., SEDS_EK_FLOAT)` on a
// `SedsRouter` wrapping the router. The C ABI's opaque handle cannot wrap a
// C++ `Router` here; on little-endian hosts that call is
// `seds_router_log_bytes_ex(.., None, false)`, i.e. `Router::log` of the
// float values' native bytes, which this port calls directly.
#include "routing_support.hpp"

#include <gtest/internal/gtest-port.h>

#include <cstdio>
#include <cstdlib>
#include <set>

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

struct Captured {
    size_t side;
    uint64_t packet_id;
    std::vector<uint8_t> payload;
};

struct Fixture {
    std::shared_ptr<Router> router;
    DataType ty;
    std::vector<DataEndpoint> endpoints;
    std::vector<RouterSideId> sides;
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<Captured>> capture = std::make_shared<std::vector<Captured>>();
    std::shared_ptr<std::vector<std::atomic<bool>>> blocked;
    ManualClock now;

    static Fixture make(const std::string& name, const std::vector<std::vector<size_t>>& coverage, ReliableMode reliable) {
        std::vector<std::string> names;
        for (int i = 0; i < 3; ++i) names.push_back(name + "_ROLE_" + std::to_string(i));
        return Fixture(name, names, coverage, reliable, std::nullopt);
    }

    Fixture(const std::string& name, const std::vector<std::string>& names,
            const std::vector<std::vector<size_t>>& coverage, ReliableMode reliable,
            std::optional<DataType> existing_type_id) {
        for (const std::string& ep_name : names) {
            if (auto existing = config::endpoint_definition_by_name(ep_name)) {
                EXPECT_FALSE(existing->link_local_only);
                endpoints.push_back(existing->id);
            } else {
                endpoints.push_back(config::register_endpoint(ep_name, false).value());
            }
        }
        ty = config::register_data_type_id_with_description(
                 existing_type_id.value_or(DataType::identity(name)), name, "",
                 MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), endpoints, reliable, 255)
                 .value();
        now.set(1000);
        router = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), now.boxed());
        blocked = std::make_shared<std::vector<std::atomic<bool>>>(coverage.size());
        for (size_t index = 0; index < coverage.size(); ++index) {
            auto sink = capture;
            auto m = mu;
            auto busy = blocked;
            const DataType t = ty;
            const RouterSideId side = router->add_side_packed(
                name + "_side_" + std::to_string(index),
                [sink, m, busy, t, index](std::span<const uint8_t> bytes) -> Result<void> {
                    auto frame = wire_format::peek_frame_info(bytes);
                    if (frame.is_ok() && frame.value().envelope.ty == t) {
                        if ((*busy)[index].load()) return Err(TelemetryError::Io("side tx busy"));
                        SEDS_TRY_ASSIGN(Packet packet, wire_format::unpack_packet(bytes));
                        std::lock_guard<std::mutex> lock(*m);
                        sink->push_back(Captured{index, packet.packet_id(), to_vec(packet.payload())});
                    }
                    return Ok();
                });
            std::vector<DataEndpoint> roles;
            for (size_t role : coverage[index]) roles.push_back(endpoints[role]);
            EXPECT_TRUE(router
                            ->rx_from_side(discovery::build_discovery_announce(
                                               name + "_peer_" + std::to_string(index), 1, roles)
                                               .value(),
                                           side)
                            .is_ok());
            sides.push_back(side);
        }
        EXPECT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
        clear();
    }

    void clear() const {
        std::lock_guard<std::mutex> lock(*mu);
        capture->clear();
    }

    std::vector<Captured> captured() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *capture;
    }

    void publish(float value) {
        now.advance(1);
        const float values[3] = {value, -78.0f, 150.0f};
        EXPECT_TRUE(router->log<float>(ty, std::span<const float>(values, 3)).is_ok());
    }

    std::vector<size_t> counts() const {
        const auto rows = captured();
        std::vector<size_t> out(sides.size(), 0);
        for (const Captured& row : rows) out[row.side] += 1;
        return out;
    }
};

using Counts = std::vector<size_t>;

TEST(RoutingBestEffortFanout, ActualGpsCAbiReachesCanRolesAndGroundStationOnce) {
    constexpr const char* CHILD = "SEDSNET_GPS_ROLE_FANOUT_CHILD";
    if (std::getenv(CHILD) == nullptr) {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        const std::vector<std::string> argv = ::testing::internal::GetArgvs();
        ASSERT_FALSE(argv.empty());
        const std::string command = std::string(CHILD) + "=1 '" + argv[0] + "' --gtest_filter='" +
                                    info->test_suite_name() + "." + info->name() + "' 2>&1";
        FILE* child = popen(command.c_str(), "r");
        ASSERT_NE(child, nullptr);
        std::string output;
        char line[1024];
        while (std::fgets(line, sizeof line, child) != nullptr) output += line;
        EXPECT_EQ(pclose(child), 0) << output;
        return;
    }
    const std::vector<std::string> names{"GROUND_STATION", "SD_CARD", "FLIGHT_CONTROLLER"};
    // build.py seeds its generic GPS test definition (Ordered, SD+RADIO).
    // This isolated child instead exercises the actual RF contract while
    // retaining seeded canonical IDs and all endpoint metadata unchanged.
    const auto existing_card = config::endpoint_definition_by_name("SD_CARD");
    std::optional<DataType> existing_type_id;
    if (auto definition = config::data_type_definition_by_name("GPS_DATA")) {
        ASSERT_TRUE(config::remove_data_type(definition->id).value());
        existing_type_id = definition->id;
    }
    Fixture fixture("GPS_DATA", names, {{1, 2}, {0}}, ReliableMode::None, existing_type_id);
    if (existing_type_id) EXPECT_EQ(fixture.ty, *existing_type_id);
    if (existing_card) {
        EXPECT_EQ(fixture.endpoints[1], existing_card->id);
        const auto retained = config::endpoint_definition(existing_card->id);
        ASSERT_TRUE(retained.has_value());
        EXPECT_EQ(retained->description, existing_card->description);
        EXPECT_EQ(retained->link_local_only, existing_card->link_local_only);
    }
    fixture.publish(43.0f);
    EXPECT_EQ(fixture.counts(), (Counts{1, 1}));
    const auto capture = fixture.captured();
    ASSERT_EQ(capture.size(), 2u);
    EXPECT_EQ(capture[0].packet_id, capture[1].packet_id);
    EXPECT_EQ(capture[0].payload, capture[1].payload);
}

TEST(RoutingBestEffortFanout, IdenticalEndpointCoverageKeepsOneAdaptivePathPerPublication) {
    Fixture fixture = Fixture::make("ROLE_FANOUT_REDUNDANT", {{0, 1, 2}, {0, 1, 2}}, ReliableMode::None);
    for (int value = 0; value < 8; ++value) fixture.publish(static_cast<float>(value));
    const Counts counts = fixture.counts();
    EXPECT_EQ(counts[0] + counts[1], 8u);
    std::set<uint64_t> unique;
    for (const Captured& row : fixture.captured()) unique.insert(row.packet_id);
    EXPECT_EQ(unique.size(), 8u);
}

TEST(RoutingBestEffortFanout, PartialOverlapReusesSelectedSideAndDeduplicatesPhysicalEgress) {
    Fixture fixture = Fixture::make("ROLE_FANOUT_PARTIAL", {{0, 1}, {1, 2}, {0, 1}}, ReliableMode::None);
    fixture.publish(43.0f);
    const Counts counts = fixture.counts();
    EXPECT_EQ(counts[0] + counts[2], 1u);
    EXPECT_EQ(counts[1], 1u);
}

TEST(RoutingBestEffortFanout, TransientBackpressureRetriesOnlyUnacceptedRoleWithOriginalIdentity) {
    Fixture fixture = Fixture::make("ROLE_FANOUT_BUSY", {{1, 2}, {0}}, ReliableMode::None);
    (*fixture.blocked)[1].store(true);
    fixture.publish(43.0f);
    EXPECT_EQ(fixture.counts(), (Counts{1, 0}));
    (*fixture.blocked)[1].store(false);
    fixture.now.advance(1000);
    ASSERT_TRUE(fixture.router->process_all_queues_with_timeout(0).is_ok());
    EXPECT_EQ(fixture.counts(), (Counts{1, 1}));
    fixture.now.advance(1000);
    ASSERT_TRUE(fixture.router->process_all_queues_with_timeout(0).is_ok());
    EXPECT_EQ(fixture.counts(), (Counts{1, 1}));
    const auto capture = fixture.captured();
    ASSERT_EQ(capture.size(), 2u);
    EXPECT_EQ(capture[0].packet_id, capture[1].packet_id);
    EXPECT_EQ(capture[0].payload, capture[1].payload);
}

TEST(RoutingBestEffortFanout, ExplicitWeightedPolicyAndReliableBestOverlapRemainUnchanged) {
    Fixture explicit_policy = Fixture::make("ROLE_FANOUT_EXPLICIT", {{1, 2}, {0}}, ReliableMode::None);
    ASSERT_TRUE(explicit_policy.router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
    explicit_policy.publish(43.0f);
    const Counts counts = explicit_policy.counts();
    EXPECT_EQ(counts[0] + counts[1], 1u);
    Fixture reliable = Fixture::make("ROLE_FANOUT_RELIABLE", {{1, 2}, {0}}, ReliableMode::Ordered);
    reliable.publish(43.0f);
    EXPECT_EQ(reliable.counts(), (Counts{1, 0}));
}

TEST(RoutingBestEffortFanout, EachRoleUsesItsShortestPathWithoutReflectedRadioDuplicates) {
    using discovery::TopologyBoardNode;
    const std::string name = "ROLE_FANOUT_SHORTEST";
    Fixture fixture = Fixture::make(name, {{1, 2}, {0}, {0}}, ReliableMode::None);
    for (size_t index = 0; index < 3; ++index) {
        const std::string peer = name + "_peer_" + std::to_string(index);
        std::vector<TopologyBoardNode> boards;
        if (index < 2) {
            TopologyBoardNode node;
            node.sender_id = peer;
            node.reachable_endpoints = index == 0 ? std::vector<DataEndpoint>{fixture.endpoints[1], fixture.endpoints[2]}
                                                  : std::vector<DataEndpoint>{fixture.endpoints[0]};
            boards.push_back(node);
        } else {
            TopologyBoardNode a;
            a.sender_id = peer;
            a.connections = {"REFLECT_BRIDGE"};
            TopologyBoardNode b;
            b.sender_id = "REFLECT_BRIDGE";
            b.connections = {peer, "REFLECT_GS"};
            TopologyBoardNode c;
            c.sender_id = "REFLECT_GS";
            c.reachable_endpoints = {fixture.endpoints[0]};
            c.connections = {"REFLECT_BRIDGE"};
            boards = {a, b, c};
        }
        ASSERT_TRUE(fixture.router
                        ->rx_from_side(discovery::build_discovery_topology(peer, 2, boards).value(),
                                       fixture.sides[index])
                        .is_ok());
    }
    ASSERT_TRUE(fixture.router->process_all_queues_with_timeout(0).is_ok());
    fixture.clear();
    fixture.publish(43.0f);
    EXPECT_EQ(fixture.counts(), (Counts{1, 1, 0}));
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
