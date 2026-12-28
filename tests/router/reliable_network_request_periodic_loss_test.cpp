// Port of upstream src/tests/network_request_periodic_loss.rs: actual
// unreliable RFD/CAN-side periodic baseline repair; no hop-retry guarantee.
#include <gtest/gtest.h>

#include <array>
#include <deque>
#include <mutex>
#include <tuple>
#include <vector>

#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

std::mutex CASE;

struct Bus {
    std::mutex m;
    std::deque<std::pair<size_t, std::vector<uint8_t>>> q;
};

struct Evidence {
    std::mutex m;
    std::array<size_t, 2> requests{};
    std::array<size_t, 2> first_request_drops{};
    std::array<size_t, 2> withheld_publications{};
    std::array<size_t, 2> delivered_publications{};
    bool announce_delivered = false;
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> request_identities;
};

std::optional<size_t> baseline_class(DataType ty) {
    if (ty == DataType::DISCOVERY_TOPOLOGY) return 0;
    if (ty == DataType::DISCOVERY_SCHEMA) return 1;
    return std::nullopt;
}

std::optional<size_t> request_class(DataType ty) {
    if (ty == DataType::DISCOVERY_TOPOLOGY_REQUEST) return 0;
    if (ty == DataType::DISCOVERY_SCHEMA_REQUEST) return 1;
    return std::nullopt;
}

void drain(const std::vector<std::shared_ptr<Router>>& nodes, const std::vector<RouterSideId>& sides, Bus& bus) {
    // Same finite drain count as the existing bootstrap fixture. Clock reads
    // never advance the shared clock; each outer round advances it once.
    for (int round = 0; round < 8; ++round) {
        for (const auto& node : nodes) ASSERT_TRUE(node->process_all_queues().is_ok());
        std::deque<std::pair<size_t, std::vector<uint8_t>>> queued;
        {
            std::lock_guard<std::mutex> g(bus.m);
            queued.swap(bus.q);
        }
        for (auto& [destination, bytes] : queued) {
            ASSERT_TRUE(nodes[destination]->rx_packed_from_side(bytes, sides[destination]).is_ok());
        }
    }
}

TEST(ReliableNetworkRequestPeriodicLoss, ActualUnreliableRadioSidePeriodicBaselineReissuesLostRequests) {
    std::lock_guard<std::mutex> case_guard(CASE);
    sedsnet::test::ensure_common_test_schema();
    auto clock = std::make_shared<std::atomic<uint64_t>>(10'000);
    auto bus = std::make_shared<Bus>();
    auto evidence = std::make_shared<Evidence>();
    std::vector<std::shared_ptr<Router>> nodes;
    std::vector<RouterSideId> sides;
    const char* names[2] = {"PERIODIC_READER", "PERIODIC_WRITER"};
    for (size_t index = 0; index < 2; ++index) {
        auto node = Router::new_with_clock(RouterConfig::make({}).with_sender(names[index]), manual_clock(clock));
        RouterSideOptions opts;
        // Matches actual configured RFD/CAN sides: periodic baseline repair,
        // not a guarantee that hop Schema can survive unlimited loss.
        opts.reliable_enabled = false;
        opts.link_local_enabled = true;
        RouterSideId side = node->add_side_packed_with_options(
            "actual-baseline-link",
            [index, bus, evidence](std::span<const uint8_t> bytes) -> Result<void> {
                SEDS_TRY_ASSIGN(wire_format::TelemetryFrameInfo frame, wire_format::peek_frame_info(bytes));
                SEDS_TRY_ASSIGN(Packet packet, wire_format::unpack_packet(bytes));
                DataType ty = packet.data_type();
                bool drop = false;
                {
                    std::lock_guard<std::mutex> g(evidence->m);
                    Evidence& state = *evidence;
                    if (index == 0) {
                        if (auto cls = request_class(ty)) {
                            state.requests[*cls] += 1;
                            EXPECT_TRUE(frame.reliable.has_value()) << "request retains explicit UNSEQUENCED envelope";
                            if (frame.reliable) {
                                EXPECT_EQ(frame.reliable->flags, wire_format::RELIABLE_FLAG_UNSEQUENCED);
                                EXPECT_EQ(frame.reliable->seq, 0u) << "no Ordered sequence allocated for 11/12";
                            }
                            EXPECT_LT(state.request_identities.size(), 128u) << "bounded request evidence";
                            state.request_identities.emplace_back(ty.as_u32(), packet.packet_id(), packet.timestamp());
                            if (state.requests[*cls] == 1) {
                                state.first_request_drops[*cls] += 1;
                                drop = true;
                            }
                        }
                    } else if (auto cls = baseline_class(ty)) {
                        // Initial unsolicited baselines cannot erase the
                        // missing-baseline premise before the periodic worker has
                        // reissued this class after first loss.
                        if (state.requests[*cls] < 2) {
                            state.withheld_publications[*cls] += 1;
                            drop = true;
                        } else {
                            state.delivered_publications[*cls] += 1;
                        }
                    } else if (ty == DataType::DISCOVERY_ANNOUNCE || ty == DataType::DISCOVERY_ADDRESS) {
                        state.announce_delivered = true;
                    }
                }
                if (!drop) {
                    std::lock_guard<std::mutex> g(bus->m);
                    EXPECT_LT(bus->q.size(), 4096u) << "bounded transport fixture";
                    bus->q.emplace_back(1 - index, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                }
                return Ok();
            },
            opts);
        nodes.push_back(node);
        sides.push_back(side);
    }
    for (const auto& node : nodes) ASSERT_TRUE(node->announce_discovery().is_ok());
    drain(nodes, sides, *bus);
    auto peer_flags = [&]() {
        auto st = nodes[0]->state.lock();
        const DiscoverySideState* route = st->discovery_routes.find(sides[0]);
        EXPECT_NE(route, nullptr);
        auto it = route->announcers.find("PERIODIC_WRITER");
        EXPECT_NE(it, route->announcers.end());
        return std::make_pair(it->second->has_full_topology, it->second->has_schema);
    };
    {
        auto [topo, schema] = peer_flags();
        EXPECT_TRUE(!topo && !schema) << "real Announce must establish an actual missing baseline, not forced map state";
    }
    {
        std::lock_guard<std::mutex> g(evidence->m);
        EXPECT_TRUE(evidence->announce_delivered);
    }
    for (int i = 0; i < 30; ++i) {
        clock->fetch_add(1000);
        drain(nodes, sides, *bus);
    }
    {
        auto [topo, schema] = peer_flags();
        EXPECT_TRUE(topo) << "actual topology parser must complete the retained baseline";
        EXPECT_TRUE(schema) << "actual catalog parser must complete the retained baseline";
    }
    std::lock_guard<std::mutex> g(evidence->m);
    const Evidence& state = *evidence;
    EXPECT_EQ(state.first_request_drops, (std::array<size_t, 2>{1, 1}));
    for (size_t cls = 0; cls < 2; ++cls) {
        EXPECT_GE(state.requests[cls], 2u) << "actual periodic worker must reissue each lost request";
        EXPECT_GT(state.withheld_publications[cls], 0u) << "unsolicited baseline loss must be exercised";
        EXPECT_GT(state.delivered_publications[cls], 0u) << "actual reply/baseline must traverse transport";
        DataType ty = cls == 0 ? DataType::DISCOVERY_TOPOLOGY_REQUEST : DataType::DISCOVERY_SCHEMA_REQUEST;
        std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> attempts;
        for (const auto& id : state.request_identities) {
            if (std::get<0>(id) == ty.as_u32()) attempts.push_back(id);
        }
        ASSERT_GE(attempts.size(), 2u);
        EXPECT_NE(std::get<1>(attempts[0]), std::get<1>(attempts[1]))
            << "periodic repair is a new request, not an Ordered retry";
        EXPECT_GT(std::get<2>(attempts[1]), std::get<2>(attempts[0]))
            << "original UTC of the later actual request must advance";
    }
}

}  // namespace
