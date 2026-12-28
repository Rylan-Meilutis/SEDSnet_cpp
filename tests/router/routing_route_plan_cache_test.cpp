// Port of upstream src/tests/route_plan_cache.rs: cached route plans
// (`Router::remote_side_plan_with_selection`) across the routing changes that
// must retire them: route expiry and revival, side policy, new sides and
// schema changes. Upstream re-derives every cached plan under test
// (`verify_cached_route_plan`) and counts it (`route_plan_test_counter`);
// those counter assertions need the SEDSNET_TEST_HOOKS counter.
#include "routing_support.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

constexpr const char* SINK = "ROUTE_PLAN_CACHE_SINK";

std::unique_ptr<router::Clock> clock_of(const ManualClock& now) { return now.boxed(); }

RouterSideOptions unreliable() {
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    return opts;
}

struct Net {
    ManualClock now;
    std::shared_ptr<Router> relay;
    std::shared_ptr<Router> peer;
    RouterSideId relay_in = 0;
    RouterSideId relay_out = 0;
    RouterSideId peer_side = 0;
    FrameLog to_peer;
    FrameLog to_relay;
    FrameLog to_in;
    std::shared_ptr<std::atomic<size_t>> delivered = std::make_shared<std::atomic<size_t>>(0);

    Net() {
        ensure_common_test_schema();
        auto sink = DataEndpoint::try_named(SINK);
        if (!sink) sink = config::register_endpoint_with_description(SINK, "cache sink", false).value();
        now.set(1'700'000'000'000ull);
        auto hits = delivered;
        relay = Router::new_with_clock(RouterConfig::make({}).with_sender("PLAN_RELAY"), clock_of(now));
        std::vector<router::EndpointHandler> handlers;
        handlers.push_back(router::EndpointHandler::new_packet_handler(*sink, [hits](const Packet&) -> Result<void> {
            hits->fetch_add(1);
            return Ok();
        }));
        peer = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("PLAN_PEER"), clock_of(now));
        relay_in = relay->add_side_packed_with_options("in", to_in.handler(), unreliable());
        relay_out = relay->add_side_packed_with_options("out", to_peer.handler(), unreliable());
        // A second idle link: without a discovered route nothing is routable.
        relay->add_side_packed_with_options("idle", to_in.handler(), unreliable());
        peer_side = peer->add_side_packed_with_options("up", to_relay.handler(), unreliable());
        announce();
    }

    void pump() const {
        for (int i = 0; i < 32; ++i) {
            auto peer_frames = to_peer.take();
            auto relay_frames = to_relay.take();
            to_in.clear();
            if (peer_frames.empty() && relay_frames.empty()) return;
            for (const auto& frame : peer_frames) (void)peer->rx_packed_queue_from_side(frame, peer_side);
            for (const auto& frame : relay_frames) (void)relay->rx_packed_queue_from_side(frame, relay_out);
            (void)peer->drain_queues_with_timeout(0);
            (void)relay->drain_queues_with_timeout(0);
        }
    }

    /// Exchange discovery until the relay knows the peer's endpoint.
    void announce() const {
        for (int i = 0; i < 6; ++i) {
            now.advance(50);
            (void)peer->announce_discovery();
            (void)relay->announce_discovery();
            (void)peer->periodic(0);
            (void)relay->periodic(0);
            pump();
        }
    }

    size_t forward(DataType ty, size_t count) const { return forward_via(ty, count, true); }
    size_t forward_immediate(DataType ty, size_t count) const { return forward_via(ty, count, false); }

    size_t forward_via(DataType ty, size_t count, bool queued) const {
        const size_t before = delivered->load();
        auto source = Router::new_with_clock(RouterConfig::make({}).with_sender("PLAN_SOURCE"), clock_of(now));
        FrameLog wire;
        source->add_side_packed_with_options("bus", wire.handler(), unreliable());
        const DataEndpoint sink = DataEndpoint::named(SINK);
        for (size_t index = 0; index < count; ++index) {
            now.advance(1);
            const float v = static_cast<float>(index);
            const float values[2] = {v, v};
            EXPECT_TRUE(source->tx(Packet::from_f32_slice(ty, values, std::span<const DataEndpoint>(&sink, 1), now.get()).value()).is_ok());
            for (const auto& frame : wire.take()) {
                if (queued) {
                    (void)relay->rx_packed_queue_from_side(frame, relay_in);
                } else {
                    (void)relay->rx_packed_from_side(frame, relay_in);
                }
            }
            (void)relay->drain_queues_with_timeout(0);
            pump();
        }
        return delivered->load() - before;
    }
};

DataType bulk_type(const char* name) {
    if (auto ty = DataType::try_named(name)) return *ty;
    const DataEndpoint sink = DataEndpoint::named(SINK);
    return config::register_data_type_with_description(
               name, "cached plan traffic", MessageElement::Static(2, MessageDataType::Float32, MessageClass::Data),
               std::span<const DataEndpoint>(&sink, 1), ReliableMode::None, 20)
        .value();
}

#if SEDSNET_TEST_HOOKS
uint64_t verified_count() { return router::route_plan_test_counter::verified(); }
#endif

TEST(RoutingRoutePlanCache, CachedRoutePlansFollowExpiryRevivalPolicyAndTopology) {
    Net net;
    const DataType ty = bulk_type("ROUTE_PLAN_CACHE_BULK");
#if SEDSNET_TEST_HOOKS
    uint64_t verified = verified_count();
#endif

    // A learned route: the plan is cached and every reuse re-derives equal.
    EXPECT_EQ(net.forward(ty, 20), 20u);
#if SEDSNET_TEST_HOOKS
    EXPECT_GT(verified_count(), verified + 10) << "cached plans were not used";
#endif

    // The route expires with time alone: no cached plan may outlive it, even
    // before a queue pass prunes the route.
    EXPECT_EQ(net.forward_immediate(ty, 5), 5u);
    net.now.advance(discovery::DISCOVERY_ROUTE_TTL_MS + 1);
#if SEDSNET_TEST_HOOKS
    verified = verified_count();
#endif
    const size_t before = net.delivered->load();
    FrameLog wire;
    auto source = Router::new_with_clock(RouterConfig::make({}).with_sender("PLAN_SOURCE"), clock_of(net.now));
    source->add_side_packed_with_options("bus", wire.handler(), unreliable());
    const DataEndpoint sink = DataEndpoint::named(SINK);
    const float values[2] = {1.0f, 2.0f};
    ASSERT_TRUE(source->tx(Packet::from_f32_slice(ty, values, std::span<const DataEndpoint>(&sink, 1), net.now.get()).value()).is_ok());
    for (const auto& frame : wire.take()) (void)net.relay->rx_packed_from_side(frame, net.relay_in);
    EXPECT_EQ(net.to_peer.len(), 0u) << "an expired route still carried a frame";
#if SEDSNET_TEST_HOOKS
    EXPECT_EQ(verified_count(), verified) << "an expired plan was served";
#endif
    net.pump();
    EXPECT_EQ(net.delivered->load(), before);
    EXPECT_EQ(net.forward(ty, 5), 0u);

    // Rediscovery revives it.
    net.announce();
    EXPECT_EQ(net.forward(ty, 5), 5u);

    // Side and route policy retire cached plans.
    ASSERT_TRUE(net.relay->set_side_egress_enabled(net.relay_out, false).is_ok());
    EXPECT_EQ(net.forward(ty, 3), 0u);
    ASSERT_TRUE(net.relay->set_side_egress_enabled(net.relay_out, true).is_ok());
    EXPECT_EQ(net.forward(ty, 3), 3u);
    ASSERT_TRUE(net.relay->set_route(net.relay_in, net.relay_out, false).is_ok());
    EXPECT_EQ(net.forward(ty, 3), 0u);
    ASSERT_TRUE(net.relay->clear_route(net.relay_in, net.relay_out).is_ok());
    EXPECT_EQ(net.forward(ty, 3), 3u);

    // A new side and a schema change.
    FrameLog aux;
    net.relay->add_side_packed_with_options("aux", aux.handler(), unreliable());
    EXPECT_EQ(net.forward(ty, 3), 3u);
    (void)bulk_type("ROUTE_PLAN_CACHE_LATE_TYPE");
    EXPECT_EQ(net.forward(ty, 3), 3u);
}

TEST(RoutingRoutePlanCache, CachedRoutePlansServeReliableTypesAndFollowSenderRenames) {
    Net net;
    DataType ty;
    if (auto existing = DataType::try_named("ROUTE_PLAN_CACHE_RELIABLE")) {
        ty = *existing;
    } else {
        const DataEndpoint sink = DataEndpoint::named(SINK);
        ty = config::register_data_type_with_description(
                 "ROUTE_PLAN_CACHE_RELIABLE", "cached plan reliable traffic",
                 MessageElement::Static(2, MessageDataType::Float32, MessageClass::Data),
                 std::span<const DataEndpoint>(&sink, 1), ReliableMode::Unordered, 20)
                 .value();
    }
    // Reliable types are keyed too (their receipt state checked per packet);
    // every served plan is re-derived and must match.
#if SEDSNET_TEST_HOOKS
    const uint64_t verified = verified_count();
#endif
    EXPECT_EQ(net.forward(ty, 10), 10u);
#if SEDSNET_TEST_HOOKS
    EXPECT_GT(verified_count(), verified) << "reliable plans were not cached";
#endif

    // Renaming the relay retires plans that depend on its own name.
    net.relay->set_sender("PLAN_RELAY_RENAMED");
    net.announce();
    EXPECT_EQ(net.forward(ty, 5), 5u);
    EXPECT_EQ(net.forward(bulk_type("ROUTE_PLAN_CACHE_BULK"), 5), 5u);
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
