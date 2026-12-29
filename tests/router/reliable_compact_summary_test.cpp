// Port of upstream src/tests/compact_summary_tests.rs (included by
// src/router.rs as `compact_summary_tests`).
//
// The Relay facade's own `compact_summary_tests` module inside
// src/tests/relay_legacy_contracts.rs is a different set of tests.
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "diagnostics.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "routing_support.hpp"
#include "wire_format.hpp"

namespace sedsnet::routing_test {
namespace {

using router::DiscoverySenderState;
using router::DiscoverySideState;
using router::EndpointHandler;
using router::RouterItem;

/// `register_data_type_with_description(name, desc, Static(1, UInt8, Data),
/// &[ep], mode, priority).unwrap()`.
DataType register_u8_type(std::string_view name, std::string_view description, DataEndpoint ep, ReliableMode mode,
                          uint8_t priority) {
    auto ty = config::register_data_type_with_description(
        name, description, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), mode, priority);
    if (ty.is_err()) std::abort();
    return ty.value();
}

Packet u8_packet(DataType ty, DataEndpoint ep, std::string_view sender, uint64_t ts, uint8_t value) {
    const uint8_t payload[] = {value};
    auto pkt = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, ts,
                            SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// Upstream `#[cfg(test)] Router::process_end_to_end_reliable_timeouts`.
Result<void> process_end_to_end_reliable_timeouts(const Router& router) {
    const uint64_t now = router.clock->now_ms();
    return router.process_end_to_end_reliable_timeouts_at(now, router.retry_write_progress());
}

TEST(ReliableCompactSummary, OrderedPendingWindowIsBoundedAndExhaustionCancelsTheTail) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty =
        register_u8_type("ORDERED_WINDOW_REGRESSION", "bounded ordered window", ep, ReliableMode::Ordered, 200);
    ManualClock now;
    auto router = Router::new_with_clock(RouterConfig::make({}), now.boxed());
    const size_t capacity = std::max<size_t>(config::runtime_reliable_max_end_to_end_pending(), 1);
    for (size_t index = 0; index < capacity; ++index) {
        const RouterItem item =
            RouterItem::from_packet(u8_packet(ty, ep, "SOURCE", index + 1, static_cast<uint8_t>(index)));
        auto registered = router->register_end_to_end_reliable_tx(item, std::nullopt);
        ASSERT_TRUE(registered.is_ok()) << index;
        ASSERT_EQ(registered.value(), index == 0) << index;
    }
    const RouterItem rejected = RouterItem::from_packet(u8_packet(ty, ep, "SOURCE", capacity + 1, 0));
    EXPECT_TRUE(router->register_end_to_end_reliable_tx(rejected, std::nullopt).is_err());
    {
        auto state = router->state.lock();
        EXPECT_EQ(state->end_to_end_reliable_tx.size(), capacity);
        const uint64_t first = state->end_to_end_reliable_tx_order[0];
        state->end_to_end_reliable_tx.at(first)->retries = config::runtime_reliable_max_retries();
    }
    now.set(config::runtime_reliable_retransmit_ms());
    EXPECT_TRUE(process_end_to_end_reliable_timeouts(*router).is_err());
    EXPECT_TRUE(router->state.lock()->end_to_end_reliable_tx.empty());
    const auto exhausted = router->export_runtime_stats().reliable.exhausted;
    EXPECT_EQ(exhausted.end_to_end_ordered, 1u) << "only the head ran out of retries";
    EXPECT_EQ(exhausted.end_to_end_unordered, 0u) << "only the head ran out of retries";
}

/// An Unordered end-to-end delivery that runs out of retries is dropped
/// alone and with no error, but counted, and kept (the most recent
/// eight) for the application to log.
#if SEDSNET_FEATURE_STD
TEST(ReliableCompactSummary, UnorderedEndToEndExhaustionIsCountedAndKept) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty =
        register_u8_type("UNORDERED_EXHAUSTION_COUNT", "unordered exhaustion", ep, ReliableMode::Unordered, 200);
    ManualClock now;
    auto router = Router::new_with_clock(RouterConfig::make({}), now.boxed());
    std::vector<uint64_t> ids;
    for (uint8_t index = 0; index < 10; ++index) {
        Packet packet = u8_packet(ty, ep, "SOURCE", uint64_t{index} + 1, index);
        ids.push_back(packet.packet_id());
        ASSERT_TRUE(router->register_end_to_end_reliable_tx(RouterItem::from_packet(std::move(packet)), std::nullopt)
                        .is_ok());
    }
    // One left with retries to spare stays pending.
    const uint64_t spared = ids[9];
    {
        auto state = router->state.lock();
        for (auto& [id, sent] : state->end_to_end_reliable_tx) {
            sent->queued = false;
            if (id != spared) sent->retries = config::runtime_reliable_max_retries();
        }
    }
    now.set(config::runtime_reliable_retransmit_ms());
    ASSERT_TRUE(process_end_to_end_reliable_timeouts(*router).is_ok());
    EXPECT_EQ(router->state.lock()->end_to_end_reliable_tx.size(), 1u) << "an Unordered one is dropped alone";
    const auto exhausted = router->export_runtime_stats().reliable.exhausted;
    diagnostics::ReliableExhaustionCounts expected;
    expected.end_to_end_unordered = 9;
    EXPECT_EQ(exhausted, expected);
    const auto taken = router->take_exhausted_reliable();
    EXPECT_EQ(taken.size(), 8u) << "the most recent eight are kept";
    for (const auto& e : taken) {
        const bool known = std::find(ids.begin(), ids.begin() + 9, e.packet_id) != ids.begin() + 9;
        EXPECT_TRUE(e.end_to_end && !e.ordered && e.data_type == std::optional<DataType>(ty) && known)
            << "packet " << e.packet_id;
    }
    EXPECT_TRUE(router->take_exhausted_reliable().empty());
}
#endif

/// End-to-end duplicates: a sender re-sends a reliable frame for up to its
/// retry window (4.8 s at the GS). A copy that arrives after 64 other
/// packets (the 16-entry recent-RX ring long rolled over) must not reach
/// the application again, ordered or not; the receiver still ACKs it so
/// the sender stops; a new frame from the same sender is delivered.
TEST(ReliableCompactSummary, LateReliableDuplicatesAreNotDeliveredTwiceButAreAcked) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const std::pair<const char*, ReliableMode> cases[] = {
        {"LATE_DUP_ORDERED", ReliableMode::Ordered},
        {"LATE_DUP_UNORDERED", ReliableMode::Unordered},
    };
    for (const auto& [name, mode] : cases) {
        SCOPED_TRACE(name);
        const DataType ty = register_u8_type(name, "late duplicate", ep, mode, 200);
        auto delivered = std::make_shared<std::atomic<size_t>>(0);
        ManualClock now;
        now.set(10'000);
        // The FC firmware's ring (MAX_RECENT_RX_IDS = 16).
        auto memory = config::RuntimeMemoryConfig::make(config::MAX_QUEUE_BUDGET, 16, config::STARTING_QUEUE_SIZE,
                                                        config::QUEUE_GROW_STEP);
        ASSERT_TRUE(memory.is_ok());
        auto cfg = RouterConfig::make({EndpointHandler::new_packet_handler(ep,
                                                                           [delivered, ty](const Packet& pkt) -> Result<void> {
                                                                               if (pkt.data_type() == ty) delivered->fetch_add(1);
                                                                               return Ok();
                                                                           })})
                       .with_sender("FC")
                       .with_memory_config(memory.value());
        ASSERT_TRUE(cfg.is_ok());
        auto router = Router::new_with_clock(std::move(cfg).value(), now.boxed());
        auto acks = std::make_shared<std::atomic<size_t>>(0);
        const RouterSideId side = router->add_side_packed("RADIO", [acks](std::span<const uint8_t> bytes) -> Result<void> {
            auto pkt = wire_format::unpack_packet(bytes);
            if (pkt.is_ok() && pkt.value().data_type() == DataType::RELIABLE_ACK) acks->fetch_add(1);
            return Ok();
        });
        const Packet deploy = u8_packet(ty, ep, "GS", 1'767'225'600'000, 7);
        ASSERT_TRUE(router->rx_from_side(deploy, side).is_ok());
        (void)router->process_all_queues();
        EXPECT_EQ(delivered->load(), 1u) << name;
        // 64 other reliable packets (like the repro's FLIGHT_BUZZER writes)
        // roll the recent-RX ring over many times.
        std::optional<DataType> other = DataType::try_named("LATE_DUP_FILL");
        if (!other) other = register_u8_type("LATE_DUP_FILL", "telemetry", ep, ReliableMode::Unordered, 10);
        for (uint64_t i = 0; i < 64; ++i) {
            now.advance(20);
            const Packet pkt = u8_packet(*other, ep, "GS", 1'767'225'600'100 + i, static_cast<uint8_t>(i));
            ASSERT_TRUE(router->rx_from_side(pkt, side).is_ok());
            (void)router->process_all_queues();
        }
        // The sender's re-send, 1.3 s later, inside its retry window.
        const size_t acks_before = acks->load();
        ASSERT_TRUE(router->rx_from_side(deploy, side).is_ok());
        (void)router->process_all_queues();
        EXPECT_EQ(delivered->load(), 1u) << name << ": the late duplicate was delivered again";
        EXPECT_GT(acks->load(), acks_before) << name << ": the duplicate is still acknowledged";
        // A new frame from the same sender is delivered.
        const Packet next = u8_packet(ty, ep, "GS", 1'767'225'601'500, 8);
        ASSERT_TRUE(router->rx_from_side(next, side).is_ok());
        (void)router->process_all_queues();
        EXPECT_EQ(delivered->load(), 2u) << name << ": a new frame is delivered";
    }
}

/// A newer status superseding older pending ones (the boards' Abort
/// push): completing the older sends works the same whether the type is
/// Ordered or Unordered. Ordered releases the newer send at once;
/// Unordered leaves the newer send pending and untouched. Either way the
/// completed sends are gone and never retransmitted.
TEST(ReliableCompactSummary, CompletingOlderSendsSupersedesThemForOrderedAndUnorderedTypes) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const std::pair<const char*, ReliableMode> cases[] = {
        {"SUPERSEDE_ORDERED", ReliableMode::Ordered},
        {"SUPERSEDE_UNORDERED", ReliableMode::Unordered},
    };
    for (const auto& [name, mode] : cases) {
        SCOPED_TRACE(name);
        const DataType ty = register_u8_type(name, "superseded by a newer send", ep, mode, 200);
        ManualClock now;
        auto router = Router::new_with_clock(RouterConfig::make({}), now.boxed());
        auto item = [&](uint64_t seq) {
            return RouterItem::from_packet(u8_packet(ty, ep, "SOURCE", seq, static_cast<uint8_t>(seq)));
        };
        const bool ordered = mode == ReliableMode::Ordered;
        // Two older sends and the newer one that supersedes them.
        for (uint64_t seq = 1; seq <= 3; ++seq) {
            auto registered = router->register_end_to_end_reliable_tx(item(seq), std::nullopt);
            ASSERT_TRUE(registered.is_ok());
            EXPECT_EQ(registered.value(), !ordered || seq == 1)
                << name << ": send " << seq << " goes out now unless it waits behind an older one";
        }
        std::vector<uint64_t> ids;
        {
            auto state = router->state.lock();
            ids.assign(state->end_to_end_reliable_tx_order.begin(), state->end_to_end_reliable_tx_order.end());
        }
        ASSERT_EQ(ids.size(), 3u) << name;
        const uint64_t newest = ids[2];
        for (size_t i = 0; i < 2; ++i) {
            auto done = router->complete_reliable(ids[i]);
            ASSERT_TRUE(done.is_ok()) << name;
            EXPECT_TRUE(done.value()) << name;
        }
        {
            auto state = router->state.lock();
            EXPECT_EQ(state->end_to_end_reliable_tx.size(), 1u) << name;
            auto it = state->end_to_end_reliable_tx.find(newest);
            ASSERT_NE(it, state->end_to_end_reliable_tx.end()) << "newer send stays pending";
            EXPECT_FALSE(it->second->waiting_for_predecessor) << name << ": the newer send is free to go";
        }
        for (size_t i = 0; i < 2; ++i) {
            auto done = router->complete_reliable(ids[i]);
            ASSERT_TRUE(done.is_ok()) << name;
            EXPECT_FALSE(done.value()) << name;
        }
        // Retries continue only for the newer send.
        now.set(config::runtime_reliable_retransmit_ms());
        (void)process_end_to_end_reliable_timeouts(*router);
        auto state = router->state.lock();
        for (const auto& [id, sent] : state->end_to_end_reliable_tx) {
            (void)sent;
            EXPECT_EQ(id, newest) << name;
        }
    }
}

/// Upstream `#[cfg(test)] Router::compact_summary_fixture`
/// (src/router/discovery_topology.rs).
void compact_summary_fixture(const Router& router, DataEndpoint endpoint) {
    DiscoverySenderState sender;
    sender.advertised_reachable = {endpoint};
    sender.advertised_reachable_timesync_sources = {"clock-behind-bridge"};
    sender.last_seen_ms = router.clock->now_ms();
    sender.topology_boards = std::make_shared<std::vector<discovery::TopologyBoardNode>>(
        std::vector<discovery::TopologyBoardNode>{discovery::TopologyBoardNode{"bridge", {}, {}, {}}});
    Router::refresh_sender_topology_state(sender);
    DiscoverySideState route;
    route.announcers.insert_or_assign("bridge", std::make_unique<DiscoverySenderState>(std::move(sender)));
    Router::recompute_discovery_side_state(route);
    router.state.lock()->discovery_routes.get_mut().insert_or_assign(0, std::move(route));
}

bool contains(const std::vector<DataEndpoint>& v, DataEndpoint ep) { return std::find(v.begin(), v.end(), ep) != v.end(); }

TEST(ReliableCompactSummary, CompactReachabilitySurvivesIncompleteDetailedTopology) {
    ensure_common_test_schema();
    auto router = Router::make(RouterConfig::make({}).with_sender("GB"));
    std::optional<DataEndpoint> found = DataEndpoint::try_named("GROUND_STATION");
    if (!found) found = DataEndpoint::try_named("RADIO");
    ASSERT_TRUE(found.has_value());
    const DataEndpoint endpoint = *found;
    compact_summary_fixture(*router, endpoint);
    auto state = router->state.lock();
    const uint64_t now = router->clock->now_ms();
    const auto advertised = router->advertised_discovery_endpoints_for_link_locked(*state, now, true, 1);
    EXPECT_TRUE(contains(advertised, endpoint)) << "compact subscriber route was lost at the bridge";
    const auto reflected = router->advertised_discovery_endpoints_for_link_locked(*state, now, true, 0);
    EXPECT_FALSE(contains(reflected, endpoint)) << "split horizon must still exclude ingress";
    EXPECT_EQ(router->advertised_discovery_timesync_sources_for_link_locked(*state, now, 1),
              (std::vector<std::string>{"clock-behind-bridge"}));
    EXPECT_TRUE(router->advertised_discovery_timesync_sources_for_link_locked(*state, now, 0).empty());
    EXPECT_FALSE(contains(router->advertised_discovery_endpoints_for_link_locked(
                              *state, now + discovery::DISCOVERY_ROUTE_TTL_MS + 1, true, 1),
                          endpoint));
    EXPECT_TRUE(router
                    ->advertised_discovery_timesync_sources_for_link_locked(
                        *state, now + discovery::DISCOVERY_ROUTE_TTL_MS + 1, 1)
                    .empty());
}

}  // namespace
}  // namespace sedsnet::routing_test
