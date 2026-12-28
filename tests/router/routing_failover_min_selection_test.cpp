// Port of upstream src/tests/failover_min_selection.rs: Failover route
// selection keeps only the minimum (priority, side) and the input vector's
// allocation; the public policy controls keep fanout, weighted and source
// scopes.
#include "routing_support.hpp"

#include <algorithm>

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

using router::RouteSelectionOrigin;

std::shared_ptr<Router> make_router() {
    ensure_common_test_schema();
#if SEDSNET_FEATURE_STD
    return Router::make(RouterConfig{});
#else
    return Router::new_with_clock(RouterConfig{}, zero_clock());
#endif
}

TEST(RoutingFailoverMinSelection, FailoverMinMatchesOriginalSortExhaustiveAndPreservesAllocation) {
    auto router = make_router();
    auto st = router->state.lock();
    size_t cases = 0;
    for (std::optional<RouterSideId> src : {std::optional<RouterSideId>(), std::optional<RouterSideId>(99)}) {
        st->source_route_modes.insert_or_assign(src, RouteSelectionMode::Failover);
        for (uint32_t priorities = 0; priorities < 64; ++priorities) {
            uint32_t encoded = priorities;
            for (RouterSideId side = 0; side < 3; ++side) {
                st->route_priorities.erase(std::make_pair(src, side));
                switch (encoded % 4) {
                    case 0:
                        break;
                    case 1:
                        st->route_priorities[std::make_pair(src, side)] = 0;
                        break;
                    case 2:
                        st->route_priorities[std::make_pair(src, side)] = 1;
                        break;
                    default:
                        st->route_priorities[std::make_pair(src, side)] = UINT32_MAX;
                        break;
                }
                encoded /= 4;
            }
            for (uint32_t len = 0; len <= 6; ++len) {
                size_t combos = 1;
                for (uint32_t i = 0; i < len; ++i) combos *= 3;
                for (size_t vector = 0; vector < combos; ++vector) {
                    std::vector<RouterSideId> input;
                    input.reserve(len + 7);
                    size_t enc = vector;
                    for (uint32_t i = 0; i < len; ++i) {
                        input.push_back(enc % 3);
                        enc /= 3;
                    }
                    const RouterSideId* pointer = input.data();
                    const size_t capacity = input.capacity();
                    std::vector<RouterSideId> expected = input;
                    // The original implementation, including its <=1 early return.
                    if (expected.size() > 1) {
                        auto key = [&](RouterSideId side) {
                            auto it = st->route_priorities.find(std::make_pair(src, side));
                            return std::make_pair(it != st->route_priorities.end() ? it->second : 0u, side);
                        };
                        std::stable_sort(expected.begin(), expected.end(),
                                         [&](RouterSideId a, RouterSideId b) { return key(a) < key(b); });
                        expected.resize(1);
                    }
                    std::vector<RouterSideId> actual =
                        router->apply_route_selection_locked(*st, src, std::move(input), RouteSelectionOrigin::Flood());
                    EXPECT_EQ(actual, expected) << "src=" << (src ? static_cast<long long>(*src) : -1)
                                                << " priorities=" << priorities << " vector=" << vector
                                                << " len=" << len;
                    EXPECT_EQ(actual.data(), pointer) << "backing allocation changed";
                    EXPECT_EQ(actual.capacity(), capacity) << "capacity changed";
                    cases += 1;
                }
            }
        }
    }
    EXPECT_EQ(cases, 139'904u);
}

TEST(RoutingFailoverMinSelection, FailoverMinPublicPolicyControlsKeepFanoutWeightedAndSourceScopes) {
    auto router = make_router();
    auto ok = [](const Packet&) -> Result<void> { return Ok(); };
    const RouterSideId a = router->add_side_packet("A", ok);
    const RouterSideId b = router->add_side_packet("B", ok);
    const RouterSideId ingress = router->add_side_packet("IN", ok);
    auto select = [&](std::optional<RouterSideId> src, std::vector<RouterSideId> input) {
        auto st = router->state.lock();
        return router->apply_route_selection_locked(*st, src, std::move(input), RouteSelectionOrigin::Flood());
    };
    using V = std::vector<RouterSideId>;
    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, a, 2).is_ok());
    ASSERT_TRUE(router->set_route_priority(std::nullopt, b, 1).is_ok());
    EXPECT_EQ(select(std::nullopt, V{a, b}), V{b});
    ASSERT_TRUE(router->clear_route_priority(std::nullopt, a).is_ok());
    EXPECT_EQ(select(std::nullopt, V{b, a}), V{a});  // Missing priority defaults to zero.
    ASSERT_TRUE(router->set_route_priority(std::nullopt, b, 0).is_ok());
    EXPECT_EQ(select(std::nullopt, V{b, a, b}), V{std::min(a, b)});  // Equal-key duplicates.
    ASSERT_TRUE(router->set_source_route_mode(ingress, RouteSelectionMode::Failover).is_ok());
    ASSERT_TRUE(router->set_route_priority(ingress, a, 5).is_ok());
    EXPECT_EQ(select(ingress, V{a, b}), V{b});
    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Fanout).is_ok());
    EXPECT_EQ(select(std::nullopt, V{b, a, b}), (V{b, a, b}));
    ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, a, 1).is_ok());
    ASSERT_TRUE(router->set_route_weight(std::nullopt, b, 1).is_ok());
    EXPECT_EQ(select(std::nullopt, V{b, a}), V{std::min(a, b)});
    EXPECT_EQ(select(std::nullopt, V{b, a}), V{std::max(a, b)});
    ASSERT_TRUE(router->clear_source_route_mode(std::nullopt).is_ok());
    EXPECT_EQ(select(std::nullopt, V{b, a}), (V{b, a}));
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
