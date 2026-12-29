// Port of upstream src/tests/router_managed_refresh/lifecycle_and_eviction.rs:
// subscription reserves, warm observers, side lifecycle and recent-id
// eviction.
#include "routing_managed_refresh_support.hpp"

#include "config/tuning.hpp"
#include "memory_admission.hpp"
#include "router/rust_sizes.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::managed_refresh_test {
namespace {

using router::DiscoverySideState;
using router::ManagedVariableSubscription;

std::atomic<bool> REFUSE{false};

/// The probe refuses exactly one subscription row's reservation.
bool probe(size_t additional, size_t largest) {
    return !(REFUSE.load(std::memory_order_relaxed) && additional == largest &&
             largest == router::rust_size::MANAGED_VARIABLE_SUBSCRIPTION);
}

struct Reset {
    ~Reset() {
        memory_admission::set_probe(nullptr);
        REFUSE.store(false, std::memory_order_relaxed);
    }
};

bool is_memory_pressure(const TelemetryError& e) { return e == TelemetryError::Io("memory pressure"); }

TEST(RoutingManagedRefreshLifecycleAndEviction, GenericManagedSubscriptionReserveRefusalIsTransactional) {
    Reset reset;
    DiscoverySideState route;
    memory_admission::set_probe(probe);
    REFUSE.store(true, std::memory_order_relaxed);
    {
        auto r = router::reserve_managed_subscriptions(route.requested_network_variables, 1);
        ASSERT_TRUE(r.is_err());
        EXPECT_TRUE(is_memory_pressure(r.error()));
    }
    EXPECT_TRUE(route.requested_network_variables.empty());
    EXPECT_EQ(route.requested_network_variables.capacity(), 0u);
    REFUSE.store(false, std::memory_order_relaxed);
    ASSERT_TRUE(router::reserve_managed_subscriptions(route.requested_network_variables, 1).is_ok());
    route.requested_network_variables.push_back(ManagedVariableSubscription{400, 0, 7, 8, 0, schema().first, 1, 2, true});
    const DiscoverySideState original = route;
    const auto* pointer = route.requested_network_variables.data();
    REFUSE.store(true, std::memory_order_relaxed);
    {
        auto r = route.try_clone();
        ASSERT_TRUE(r.is_err());
        EXPECT_TRUE(is_memory_pressure(r.error()));
    }
    EXPECT_TRUE(route == original);
    EXPECT_EQ(route.requested_network_variables.data(), pointer);
}

void add_warm_link(Fixture& f, size_t left, size_t right) {
    const RouterSideOptions opts = Fixture::link_options();
    Wire a = std::make_shared<WireBuf>();
    Wire b = std::make_shared<WireBuf>();
    const RouterSideId ls = f.routers[left]->add_side_packed_with_options(
        "warm-loop",
        [a](std::span<const uint8_t> bytes) -> Result<void> {
            a->push(bytes);
            return Ok();
        },
        opts);
    const RouterSideId rs = f.routers[right]->add_side_packed_with_options(
        "warm-loop",
        [b](std::span<const uint8_t> bytes) -> Result<void> {
            b->push(bytes);
            return Ok();
        },
        opts);
    f.links.push_back(Link{left, right, rs, a, std::make_shared<std::atomic<bool>>(false)});
    f.links.push_back(Link{right, left, ls, b, std::make_shared<std::atomic<bool>>(false)});
    for (auto [src, dst, side] : {std::make_tuple(left, right, rs), std::make_tuple(right, left, ls)}) {
        ASSERT_TRUE(f.routers[dst]->rx_from_side(address_ad(*f.routers[src], f.ty, opts, 399), side).is_ok());
    }
}

std::vector<uint64_t> observer_counts(const Fixture& f) {
    std::vector<uint64_t> out;
    for (const auto& n : f.observer_callbacks) out.push_back(n->load(std::memory_order_relaxed));
    return out;
}

TEST(RoutingManagedRefreshLifecycleAndEviction, GenericManagedRefreshCycleIsBoundedAndKeepsWarmObservers) {
    Fixture f = committed("cycle", {{0, 1}, {1, 2}, {2, 3}}, false);
    // Warm every cache and finish the original frozen cohort first. A cold
    // cyclic owner-cohort diagnostic is retained externally; it is a distinct
    // existing delivery question, not refresh admission or loop amplification.
    add_warm_link(f, 3, 1);
    f.pump(400, 100);
    const auto before = observer_counts(f);
    const size_t frames = f.frames.size();
    invalidate_request_and_assert(f);
    EXPECT_EQ(observer_counts(f), before);
    size_t transmissions = 0;
    for (size_t i = frames; i < f.frames.size(); ++i) {
        if (envelope_is(std::get<2>(f.frames[i]), f.ty)) ++transmissions;
    }
    EXPECT_LE(transmissions, f.routers.size())
        << "one explicit GET may authorize at most one reply hop per visited router, observed " << transmissions;
    for (const auto& r : f.routers) EXPECT_FALSE(r->has_pending_reliable_tx_type(f.ty));
}

TEST(RoutingManagedRefreshLifecycleAndEviction, GenericManagedRefreshSideLifecycleCancelsOldGrant) {
    for (bool remove : {false, true}) {
        SCOPED_TRACE(remove ? "remove" : "ingress");
        Fixture f = committed("side_lifecycle", {{0, 1}, {1, 2}}, false);
        const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
        EXPECT_TRUE(f.routers[2]->invalidate_network_variable_cache(f.ty));
        ASSERT_TRUE(f.routers[2]->get_network_variable(f.ty, std::nullopt).is_ok());
        f.pump(400, 2);
        EXPECT_EQ(pending_grants(f), 1u);
        const RouterSideId upstream = f.link(0, 1).side;
        if (remove) {
            ASSERT_TRUE(f.routers[1]->remove_side(upstream).is_ok());
            const RouterSideId replacement =
                f.routers[1]->add_side_packed("replacement", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
            EXPECT_EQ(replacement, upstream);
        } else {
            ASSERT_TRUE(f.routers[1]->set_side_ingress_enabled(upstream, false).is_ok());
            ASSERT_TRUE(f.routers[1]->set_side_ingress_enabled(upstream, true).is_ok());
        }
        EXPECT_EQ(pending_grants(f), 0u);
        ASSERT_TRUE(f.routers[1]->rx_packed_from_side(wire_format::pack_packet(original).span(), upstream).is_ok());
        EXPECT_EQ(hops(f, original.packet_id()), 0u);
    }
}

TEST(RoutingManagedRefreshLifecycleAndEviction, GenericManagedWarmGetRenewsWithoutRowAllocation) {
    Fixture f = committed("warm_renew", {{0, 1}, {1, 2}}, false);
    invalidate_request_and_assert(f);
    const RouterSideId down = f.link(2, 1).side;
    const ManagedVariableSubscription* pointer =
        f.routers[1]->state.lock()->discovery_routes.find(down)->requested_network_variables.data();
    const Packet request = discovery::build_managed_variable_request("refresh-node-2", 5399, f.ty).value().with_nonce(144);
    {
        Reset reset;
        memory_admission::set_probe(probe);
        REFUSE.store(true, std::memory_order_relaxed);
        ASSERT_TRUE(f.routers[1]->rx_from_side(request, down).is_ok());
    }
    auto state = f.routers[1]->state.lock();
    const auto& rows = state->discovery_routes.find(down)->requested_network_variables;
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.data(), pointer);
    EXPECT_EQ(rows[0].request_id, request.packet_id());
    EXPECT_TRUE(rows[0].refresh_pending);
}

void churn(Fixture& f, bool reliable, size_t count, uint64_t first) {
    const auto [ep, best, ordered] = churn_schema();
    const DataType ty = reliable ? ordered : best;
    const RouterSideId upstream = f.link(0, 1).side;
    for (size_t i = 0; i < count; ++i) {
        const Packet packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "unrelated", first + i, bytes_of({0}))
                                  .value()
                                  .with_nonce(static_cast<uint16_t>(static_cast<uint16_t>(i) + 1));
        ASSERT_TRUE(f.routers[1]->rx_from_side(packet, upstream).is_ok());
        ASSERT_TRUE(f.routers[1]->process_all_queues_with_timeout(0).is_ok());
    }
}

TEST(RoutingManagedRefreshLifecycleAndEviction, GenericManagedRefreshConsumedGetSurvivesRecentIdEviction) {
    Fixture f = committed("evicted_get", {{0, 1}, {1, 2}}, false);
    invalidate_request_and_assert(f);
    const auto request = first_frame(f, 2, 1, DataType::MANAGED_VARIABLE_REQUEST);
    const uint64_t request_id = wire_format::packet_id_from_wire(request).value();
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    const size_t capacity = f.routers[1]->state.lock()->memory.max_recent_rx_ids;
    churn(f, false, capacity + 16, 10'000);
    EXPECT_FALSE(f.routers[1]->state.lock()->recent_rx.contains(request_id));
    const RouterSideId down = f.link(2, 1).side;
    const RouterSideId up = f.link(0, 1).side;
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(request, down).is_ok());
    EXPECT_EQ(pending_grants(f), 0u) << "same consumed request cannot rearm after real recent-ID eviction";
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(wire_format::pack_packet(original).span(), up).is_ok());
    EXPECT_EQ(hops(f, original.packet_id()), 0u);
}

TEST(RoutingManagedRefreshLifecycleAndEviction, GenericManagedRefreshStableValueSurvivesReturnRouteEviction) {
    Fixture f = committed("quiet", {{0, 1}, {1, 2}}, false);
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    const size_t count = config::runtime_reliable_max_return_routes() + 1;
    EXPECT_LT(count, f.routers[1]->state.lock()->memory.max_recent_rx_ids);
    churn(f, true, count, 20'000);
    {
        auto state = f.routers[1]->state.lock();
        EXPECT_FALSE(state->reliable_return_routes.contains(original.packet_id()))
            << "real bounded route insertion must evict stable value ACK path";
        EXPECT_TRUE(state->recent_rx.contains(original.packet_id()))
            << "keep value recent to isolate proxy refresh rather than new original delivery";
        ASSERT_NE(state->local_services, nullptr);
        EXPECT_TRUE(state->local_services->managed_variable_latest.at(f.ty.as_u32())->upstream.has_value());
    }
    invalidate_request_and_assert(f);
    EXPECT_EQ(f.routers[2]->cached_managed_variable(f.ty).value().timestamp(), 99u);
}

TEST(RoutingManagedRefreshLifecycleAndEviction, GenericManagedRefreshAlternatingOldGetsHaveIndependentCooldown) {
    Fixture f = committed("alternating", {{0, 1}, {1, 2}}, false);
    invalidate_request_and_assert(f);
    const auto request_a = first_frame(f, 2, 1, DataType::MANAGED_VARIABLE_REQUEST);
    f.routers[2]->invalidate_network_variable_cache(f.ty);
    ASSERT_TRUE(f.routers[2]->get_network_variable(f.ty, std::nullopt).is_ok());
    f.pump(5400, 100);
    std::optional<std::vector<uint8_t>> last_request;
    for (auto it = f.frames.rbegin(); it != f.frames.rend(); ++it) {
        const auto& [a, b, bytes] = *it;
        if (a == 2 && b == 1 && envelope_is(bytes, DataType::MANAGED_VARIABLE_REQUEST)) {
            last_request = bytes;
            break;
        }
    }
    ASSERT_TRUE(last_request.has_value());
    const auto request_b = *last_request;
    EXPECT_NE(request_a, request_b);
    const Packet value = f.routers[0]->cached_managed_variable(f.ty).value();
    const auto raw = wire_format::pack_packet(value);
    const RouterSideId down = f.link(2, 1).side;
    const RouterSideId up = f.link(0, 1).side;
    const size_t count = f.routers[1]->state.lock()->memory.max_recent_rx_ids + 16;
    auto next_refresh = [&] {
        return f.routers[1]->state.lock()->discovery_routes.find(down)->requested_network_variables.at(0).next_refresh_ms;
    };
    const uint64_t deadline = next_refresh();
    EXPECT_LT(f.now(), deadline);
    for (size_t i = 0; i < 16; ++i) {
        const auto& request = i % 2 == 0 ? request_a : request_b;
        churn(f, false, count, 30'000 + i * 1000);
        ASSERT_TRUE(f.routers[1]->rx_packed_from_side(request, down).is_ok());
        ASSERT_TRUE(f.routers[1]->rx_packed_from_side(raw.span(), up).is_ok());
        EXPECT_EQ(hops(f, value.packet_id()), 0u);
    }
    EXPECT_EQ(next_refresh(), deadline) << "lease renewals never slide the independent cooldown";
    // Continuous arrivals did not impose a quiet-gap requirement. At the
    // deadline exactly one different old GET may authorize one observation.
    f.clock->store(deadline, std::memory_order_relaxed);
    churn(f, false, count, 60'000);
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(request_a, down).is_ok());
    EXPECT_EQ(pending_grants(f), 1u);
    ASSERT_TRUE(f.routers[1]->rx_packed_from_side(raw.span(), up).is_ok());
    EXPECT_EQ(hops(f, value.packet_id()), 1u);
    EXPECT_EQ(pending_grants(f), 0u);
    EXPECT_EQ(next_refresh(), deadline + config::runtime_reliable_retransmit_ms());
}

}  // namespace
}  // namespace sedsnet::managed_refresh_test

#endif  // SEDSNET_FEATURE_STD
