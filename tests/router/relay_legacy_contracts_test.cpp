// Port of upstream src/tests/relay_legacy_contracts.rs: existing Relay
// contracts, exercised against the shared routing engine (the tests defined
// in the file itself; its submodules have their own relay_*_test.cpp).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "memory_admission.hpp"
#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using discovery::TopologyBoardNode;
using router::DiscoverySenderState;
using router::DiscoverySideState;
using router::Router;

std::unique_ptr<router::Clock> fixed_clock(uint64_t t) {
    return router::make_fn_clock([t] { return t; });
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

bool contains(const std::vector<DataEndpoint>& v, DataEndpoint ep) { return std::find(v.begin(), v.end(), ep) != v.end(); }

}  // namespace

// ---- mod compact_summary_tests (#[cfg(test)]) ----

TEST(RelayLegacyContracts, CompactLossAndReorderingPreservePacketIdentity) {
    ensure_common_test_schema();
    Relay tx(fixed_clock(0));
    Relay rx(fixed_clock(0));
    const auto opts = RelaySideOptions{}.with_small_packet_transport(0);
    const auto a = tx.add_side_packed_with_options("wire", ok_tx(), opts);
    const auto b = rx.add_side_packed_with_options("wire", ok_tx(), opts);
    std::vector<std::pair<sedsnet::SharedSlice<uint8_t>, router::SharedBytes>> encoded;
    for (uint64_t timestamp : {10000, 10010, 10020, 10030}) {
        const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
        auto pkt = Packet::make(DataType::named("GPS_DATA"), eps, "VB", timestamp, filled(12, 0));
        ASSERT_TRUE(pkt.is_ok());
        const auto raw = wire_format::pack_packet(pkt.value());
        auto frames = tx.core.encode_side_transport_frames(a, opts, shared_bytes::convert<router::SharedBytes>(raw));
        ASSERT_TRUE(frames.is_ok());
        ASSERT_EQ(frames.value().len(), 1u);
        auto first = frames.value().next();
        ASSERT_TRUE(first.has_value());
        encoded.emplace_back(raw, std::move(*first));
    }
    // Establish template, lose frame 1, reorder and duplicate later frames.
    for (size_t index : {0, 3, 2, 3}) {
        const auto& [raw, frame] = encoded[index];
        auto received = rx.core.decode_side_transport_frame(b, frame.span());
        ASSERT_TRUE(received.is_ok());
        ASSERT_TRUE(received.value().has_value());
        EXPECT_EQ(to_vec(received.value()->span()), to_vec(raw.span()));
    }
}

TEST(RelayLegacyContracts, RelayPreservesCompactRoutesWithoutInventingEndpointOwnership) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    Relay relay(fixed_clock(0));
    DiscoverySenderState sender;
    sender.advertised_reachable = {endpoint};
    sender.advertised_reachable_timesync_sources = {"clock-behind-bridge"};
    sender.topology_boards = std::make_shared<std::vector<TopologyBoardNode>>(
        std::vector<TopologyBoardNode>{TopologyBoardNode{"bridge", {}, {}, {}}});
    Router::refresh_sender_topology_state(sender);
    DiscoverySideState route;
    route.announcers.insert_or_assign("bridge", std::make_unique<DiscoverySenderState>(std::move(sender)));
    Router::recompute_discovery_side_state(route);
    auto state = relay.core.state.lock();
    state->discovery_routes.get_mut().insert_or_assign(0, std::move(route));
    EXPECT_TRUE(contains(relay.core.advertised_discovery_endpoints_for_link_locked(*state, 0, true, 1), endpoint));
    EXPECT_FALSE(contains(relay.core.advertised_discovery_endpoints_for_link_locked(*state, 0, true, 0), endpoint));
    EXPECT_FALSE(contains(relay.core.advertised_discovery_endpoints_for_link_locked(
                              *state, discovery::DISCOVERY_ROUTE_TTL_MS + 1, true, 1),
                          endpoint));
    EXPECT_EQ(relay.core.advertised_discovery_timesync_sources_for_link_locked(*state, 0, 1),
              std::vector<std::string>{"clock-behind-bridge"});
    EXPECT_TRUE(relay.core.advertised_discovery_timesync_sources_for_link_locked(*state, 0, 0).empty());
    EXPECT_TRUE(relay.core
                    .advertised_discovery_timesync_sources_for_link_locked(
                        *state, discovery::DISCOVERY_ROUTE_TTL_MS + 1, 1)
                    .empty());
    const auto topology = relay.core.advertised_discovery_topology_for_link_locked(*state, 0, true, 1);
    auto bridge = std::find_if(topology.begin(), topology.end(),
                               [](const TopologyBoardNode& node) { return node.sender_id == "bridge"; });
    ASSERT_NE(bridge, topology.end());
    EXPECT_TRUE(bridge->reachable_endpoints.empty());
}

// ---- mod discovery_reclaim_tests (#[cfg(all(test, feature = "std"))]) ----

#if SEDSNET_FEATURE_STD
namespace {
std::atomic<size_t> REFUSALS{0};
bool scratch_after_reclaim(size_t additional, size_t) {
    return additional < 2048 || REFUSALS.fetch_add(1, std::memory_order_seq_cst) >= 2;
}
struct ResetProbe {
    ~ResetProbe() { memory_admission::set_probe(nullptr); }
};
}  // namespace

TEST(RelayLegacyContracts, RelayDiscoveryReclaimsTelemetryWithoutDiscardingControls) {
    ensure_common_test_schema();
    Relay relay(fixed_clock(1));
    const auto side = relay.add_side_packet("CAN", [](const Packet&) -> Result<void> { return Ok(); });
    for (uint8_t priority : {1, 2, 200, 254, 255}) {
        auto st = relay.core.state.lock();
        ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, side,
                                             RouterItem::from_packed(
                                                 shared_bytes::convert<router::SharedBytes>(filled(32, 0))),
                                             priority, 0})
                        .is_ok());
    }
    REFUSALS.store(0, std::memory_order_seq_cst);
    ResetProbe reset;
    memory_admission::set_probe(&scratch_after_reclaim);
    ASSERT_TRUE(relay.core.emit_discovery_snapshot_on_side(true, false, true, true, std::nullopt).is_ok());
    auto st = relay.core.state.lock();
    EXPECT_EQ(st->transmit_queue.lowest_priority([](const TxQueued& item) { return item.priority; }),
              std::optional<uint8_t>(200));
    for (uint8_t priority : {200, 254}) {
        size_t n = 0;
        for (const auto& item : st->transmit_queue.iter()) n += item.priority == priority;
        EXPECT_EQ(n, 1u);
    }
    bool any = false;
    for (const auto& item : st->transmit_queue.iter()) {
        const Packet* pkt = queued_data(item).as_packet();
        any = any || (pkt && pkt->data_type() == DataType::DISCOVERY_LINK_CAPABILITIES);
    }
    EXPECT_TRUE(any);
}
#endif  // SEDSNET_FEATURE_STD

// ---- #[cfg(test)] ----

TEST(RelayLegacyContracts, CowDiscoveryRejectedGrowthKeepsOriginalGraphAndRoutes) {
    ensure_common_test_schema();
    Relay node(RelayConfig{}.with_sender("GB"), fixed_clock(0));
    const auto side = node.add_side_packed("can", ok_tx());
    const TopologyBoardNode peer_board{"PEER", {}, {}, {}};
    auto baseline = discovery::build_discovery_topology("PEER", 0, std::span<const TopologyBoardNode>(&peer_board, 1));
    ASSERT_TRUE(baseline.is_ok());
    ASSERT_TRUE(node.rx_from_side(side, std::move(baseline).value()).is_ok());
    ASSERT_TRUE(node.process_all_queues().is_ok());
    node.clear_queues();
    const auto before = node.export_topology();
    std::shared_ptr<std::vector<TopologyBoardNode>> original;
    {
        auto st = node.core.state.lock();
        original = st->discovery_routes.get().at(side).announcers.at("PEER")->topology_boards;
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    const TopologyBoardNode grown{"PEER", {}, {"NEW_CLOCK"}, {"NEW_NEIGHBOR"}};
    auto update = discovery::build_discovery_topology_delta("PEER", 1, std::span<const TopologyBoardNode>(&grown, 1),
                                                            std::span<const std::string>());
    ASSERT_TRUE(update.is_ok());
    auto rx = node.rx_from_side(side, std::move(update).value());
    const bool failed = rx.is_err() || node.process_all_queues().is_err();
    EXPECT_TRUE(failed) << "growth must fail when no queue budget can be reclaimed";
    EXPECT_EQ(node.export_topology().routes, before.routes);
    auto st = node.core.state.lock();
    EXPECT_EQ(original.get(), st->discovery_routes.get().at(side).announcers.at("PEER")->topology_boards.get());
    EXPECT_TRUE((*original)[0].connections.empty());
    EXPECT_TRUE((*original)[0].reachable_timesync_sources.empty());
}

// ---- mod bounded_rx_priority_tests (#[cfg(all(test, feature = "std"))]) ----

#if SEDSNET_FEATURE_STD
TEST(RelayLegacyContracts, RetainedSlowReportCannotStarveBehindContinuousFastData) {
    auto ep_reg = config::register_endpoint("RouterRxItem_FAIR_EP_RouterInner", false);
    std::optional<DataEndpoint> ep_opt =
        ep_reg.is_ok() ? std::optional<DataEndpoint>(ep_reg.value()) : DataEndpoint::try_named("RouterRxItem_FAIR_EP_RouterInner");
    ASSERT_TRUE(ep_opt.has_value());
    const DataEndpoint ep = *ep_opt;
    auto ty_reg = config::register_data_type_with_description(
        "RouterRxItem_FAIR_DATA_RouterInner", "",
        MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), std::span<const DataEndpoint>(&ep, 1),
        ReliableMode::None, 0);
    ASSERT_TRUE(ty_reg.is_ok());
    const DataType ty = ty_reg.value();
    Relay node(fixed_clock(0));
    {
        auto st = node.core.state.lock();
        st->memory.max_queue_budget = 65536;
        st->received_queue = BoundedDeque<RouterRxItem>::make(32768, 16 * router::rust_size::ROUTER_RX_ITEM, 1.0);
        auto make = [&](const char* sender, uint64_t stamp, uint8_t priority) {
            auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, stamp, filled(4, 0));
            if (packet.is_err()) std::abort();
            return RouterRxItem{0, RouterItem::from_packet(std::move(packet).value()), priority};
        };
        ASSERT_TRUE(push_rx(*st, make("VALVE", 0, 0)).is_ok());
        bool delivered = false;
        for (uint64_t tick = 1; tick <= 32; ++tick) {
            for (uint64_t index = 0; index < 3; ++index) {
                ASSERT_TRUE(push_rx(*st, make("DAQ", tick * 3 + index, 16)).is_ok());
            }
            auto item = st->pop_received_fair();
            ASSERT_TRUE(item.has_value());
            const Packet* packet = item->data.as_packet();
            ASSERT_NE(packet, nullptr) << "expected packet";
            if (packet->sender() == "VALVE") {
                delivered = true;
                EXPECT_LE(tick, uint64_t{router::MAX_PRIORITY_BURST} + 1);
                break;
            }
        }
        EXPECT_TRUE(delivered)
            << "retention alone does not deliver low-rate reports under a continuous higher-priority source";
        st->received_queue.clear();
        st->rx_priority_burst = router::MAX_PRIORITY_BURST;
        ASSERT_TRUE(push_rx(*st, make("VALVE", 100, 0)).is_ok());
        ASSERT_TRUE(push_rx(*st, make("VALVE", 101, 0)).is_ok());
        ASSERT_TRUE(push_rx(*st, make("DAQ", 102, 16)).is_ok());
        ASSERT_TRUE(push_rx(*st, make("COMMAND", 103, 254)).is_ok());
        {
            auto item = st->pop_received_fair();
            ASSERT_TRUE(item.has_value());
            EXPECT_EQ(item->priority, 254) << "a fairness turn must never delay protected control";
        }
        std::optional<uint64_t> first_slow;
        for (uint8_t tick = 0; tick <= router::MAX_PRIORITY_BURST; ++tick) {
            ASSERT_TRUE(push_rx(*st, make("DAQ", 200 + uint64_t{tick}, 16)).is_ok());
            auto item = st->pop_received_fair();
            ASSERT_TRUE(item.has_value());
            if (const Packet* packet = item->data.as_packet(); packet && packet->sender() == "VALVE") {
                first_slow = packet->timestamp();
                break;
            }
        }
        EXPECT_EQ(first_slow, std::optional<uint64_t>(100)) << "fairness preserves same-priority FIFO order";
        st->rx_priority_burst = router::MAX_PRIORITY_BURST;
    }  // drop(st)
    node.clear_rx_queue();
    EXPECT_EQ(node.core.state.lock()->rx_priority_burst, 0);
}
#endif  // SEDSNET_FEATURE_STD
