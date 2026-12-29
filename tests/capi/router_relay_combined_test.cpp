// Upstream C ABI tests that drive a router and a relay in one test body:
// src/c_api/tests.rs `latest_value_setters_validate_handles_sides_and_disable`,
// src/c_api/tests/config.rs `c_abi_router_and_relay_accept_runtime_memory_limits`,
// src/c_api/tests/logging_topology.rs `c_abi_sender_id_setters_update_exported_topology`
// and src/c_api/tests/stats_profiles.rs `c_abi_link_estimates_and_destination_paths`.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../unit/test_support.hpp"
#include "relay_test_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
extern "C" int32_t seds_router_set_latest_value_side(SedsRouter* r, int32_t side);
extern "C" int32_t seds_relay_set_latest_value_side(SedsRelay* r, int32_t side);
#endif

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

using RouterLenFn = int32_t (*)(SedsRouter*);
using RouterExportFn = SedsResult (*)(SedsRouter*, char*, size_t);

/// `export_router_json`: size with `len_fn`, export, cut at the first NUL.
std::string export_router_json(SedsRouter* router, RouterLenFn len_fn, RouterExportFn export_fn) {
    const int32_t len = len_fn(router);
    EXPECT_GT(len, 0);
    if (len <= 0) return {};
    std::vector<char> buf(static_cast<size_t>(len), '\0');
    EXPECT_EQ(static_cast<int32_t>(export_fn(router, buf.data(), buf.size())), 0);
    size_t nul = 0;
    while (nul < buf.size() && buf[nul] != '\0') ++nul;
    return std::string(buf.data(), nul);
}

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
TEST(CApiRouterRelay, LatestValueSettersValidateHandlesSidesAndDisable) {
    const int32_t bad = status(TelemetryError::BadArg());
    EXPECT_EQ(seds_router_set_latest_value_side(nullptr, -1), bad);
    EXPECT_EQ(seds_relay_set_latest_value_side(nullptr, 0), bad);
    auto router = router::Router::new_with_clock(router::RouterConfig::make({}),
                                                 router::make_fn_clock([] { return uint64_t{0}; }));
    const auto side = router->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    SedsRouter handle{router};
    EXPECT_EQ(seds_router_set_latest_value_side(&handle, -2), bad);
    EXPECT_EQ(seds_router_set_latest_value_side(&handle, 127), bad);
    EXPECT_EQ(seds_router_set_latest_value_side(&handle, 126), bad);
    EXPECT_EQ(seds_router_set_latest_value_side(&handle, static_cast<int32_t>(side)), 0);
    EXPECT_EQ(seds_router_set_latest_value_side(&handle, -1), 0);
    auto relay = std::make_shared<relay::Relay>(router::make_fn_clock([] { return uint64_t{0}; }));
    const auto radio = relay->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    SedsRelay relay_handle{relay};
    EXPECT_EQ(seds_relay_set_latest_value_side(&relay_handle, static_cast<int32_t>(radio)), 0);
    EXPECT_EQ(seds_relay_set_latest_value_side(&relay_handle, -1), 0);
}
#endif

TEST(CApiRouterRelay, CAbiRouterAndRelayAcceptRuntimeMemoryLimits) {
    SedsRuntimeMemoryConfig memory{};
    memory.max_queue_budget = 4096;
    memory.max_recent_rx_ids = 8;
    memory.starting_queue_size = 512;
    memory.queue_grow_step = 2.0;
    SedsRouter* router = seds_router_new_with_memory(nullptr, nullptr, nullptr, 0, 2, 0, &memory);
    ASSERT_NE(router, nullptr);
    const auto router_json = parse_json(
        export_router_json(router, seds_router_export_memory_layout_len, seds_router_export_memory_layout));
    const auto* router_shared = jget(router_json, "shared_queue_bytes_allocated");
    ASSERT_TRUE(is_u64(router_shared));
    EXPECT_EQ(router_shared->u, 4096u);
    const auto* router_recent = jget(router_json, "recent_rx_bytes_allocated");
    ASSERT_TRUE(is_u64(router_recent));
    EXPECT_EQ(router_recent->u, 64u);
    seds_router_free(router);

    SedsRelay* relay = seds_relay_new_with_memory(nullptr, nullptr, &memory);
    ASSERT_NE(relay, nullptr);
    const auto relay_json =
        parse_json(export_relay_json(relay, seds_relay_export_memory_layout_len, seds_relay_export_memory_layout));
    const auto* relay_shared = jget(relay_json, "shared_queue_bytes_allocated");
    ASSERT_TRUE(is_u64(relay_shared));
    EXPECT_EQ(relay_shared->u, 4096u);
    const auto* relay_recent = jget(relay_json, "recent_rx_bytes_allocated");
    ASSERT_TRUE(is_u64(relay_recent));
    EXPECT_EQ(relay_recent->u, 64u);
    seds_relay_free(relay);

    SedsRuntimeMemoryConfig bad = memory;
    bad.max_queue_budget = 0;
    EXPECT_EQ(seds_relay_new_with_memory(nullptr, nullptr, &bad), nullptr);
    EXPECT_EQ(seds_router_new_with_memory(nullptr, nullptr, nullptr, 0, 2, 0, &bad), nullptr);
}

TEST(CApiRouterRelay, CAbiSenderIdSettersUpdateExportedTopology) {
    // The C++ test binary has no other test registering endpoint 101 first.
    test::ensure_common_test_schema();
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    const char side_name[] = "UPLINK";
    const int32_t side_id =
        seds_router_add_side_packed(router, side_name, sizeof(side_name) - 1, packed_ok_cb, nullptr, false);
    ASSERT_GE(side_id, 0);
    EXPECT_TRUE(router->inner->rx_from_side(discovery_101("REMOTE_A", 0), static_cast<size_t>(side_id)).is_ok());
    const char router_sender[] = "ROUTER_RUNTIME";
    EXPECT_EQ(seds_router_set_sender_id(router, router_sender, sizeof(router_sender) - 1), 0);
    const auto router_topology =
        parse_json(export_router_json(router, seds_router_export_topology_len, seds_router_export_topology));
    assert_topology_json_shape(router_topology, "ROUTER_RUNTIME");
    EXPECT_EQ(seds_router_configure_address(router, 2, 0x1020'3040), 0);
    uint32_t address = 0;
    EXPECT_EQ(seds_router_current_address(router, &address), 0);
    EXPECT_EQ(address, 0x1020'3040u);
    EXPECT_EQ(static_cast<int32_t>(seds_router_configure_address(router, 9, 0)), -10);
    const char preferred_master[] = "GS";
    EXPECT_EQ(seds_router_set_preferred_discovery_master(router, preferred_master, sizeof(preferred_master) - 1), 0);
    auto master = router->inner->preferred_discovery_master();
    ASSERT_TRUE(master.has_value());
    EXPECT_EQ(master->view(), "GS");
    EXPECT_EQ(seds_router_set_preferred_discovery_master(router, nullptr, 0), 0);
    EXPECT_FALSE(router->inner->preferred_discovery_master().has_value());
    seds_router_free(router);

    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    const int32_t relay_side_id =
        seds_relay_add_side_packed(relay, side_name, sizeof(side_name) - 1, packed_ok_cb, nullptr, false);
    ASSERT_GE(relay_side_id, 0);
    relay_rx(relay, relay_side_id, discovery_101("REMOTE_A", 0));
    EXPECT_EQ(seds_relay_process_rx_queue(relay), 0);
    const char relay_sender[] = "RELAY_RUNTIME";
    EXPECT_EQ(seds_relay_set_sender_id(relay, relay_sender, sizeof(relay_sender) - 1), 0);
    const auto relay_topology =
        parse_json(export_relay_json(relay, seds_relay_export_topology_len, seds_relay_export_topology));
    assert_topology_json_shape(relay_topology, "RELAY_RUNTIME");
    seds_relay_free(relay);
}

TEST(CApiRouterRelay, CAbiLinkEstimatesAndDestinationPaths) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(router, nullptr);
    ASSERT_NE(relay, nullptr);
    const char name[] = "LINK";
    const int32_t side = seds_router_add_side_packed(router, name, sizeof(name) - 1, packed_ok_cb, nullptr, false);
    const int32_t relay_side = seds_relay_add_side_packed(relay, name, sizeof(name) - 1, packed_ok_cb, nullptr, false);
    EXPECT_EQ(seds_router_set_side_link_estimate(router, side, 2'400, 60'000), 0);
    EXPECT_EQ(seds_relay_set_side_link_estimate(relay, relay_side, 11'520, 2'000), 0);
    EXPECT_LT(static_cast<int32_t>(seds_router_set_side_link_estimate(router, 99, 1, 1)), 0);
    EXPECT_LT(static_cast<int32_t>(seds_router_set_side_link_estimate(router, -1, 1, 1)), 0);
    EXPECT_LT(static_cast<int32_t>(seds_router_set_side_link_estimate(nullptr, 0, 1, 1)), 0);
    EXPECT_LT(static_cast<int32_t>(seds_relay_set_side_link_estimate(relay, 99, 1, 1)), 0);

    const auto runtime =
        parse_json(export_router_json(router, seds_router_export_runtime_stats_len, seds_router_export_runtime_stats));
    const auto* sides = jget(runtime, "sides");
    ASSERT_TRUE(is_array(sides) && !sides->array.empty());
    const auto* adaptive = jget(sides->array[0], "adaptive");
    ASSERT_NE(adaptive, nullptr);
    const auto* capacity = jget(*adaptive, "estimated_capacity_bps");
    ASSERT_TRUE(is_u64(capacity));
    EXPECT_EQ(capacity->u, 2'400u);
    const auto* latency = jget(*adaptive, "latency_us");
    ASSERT_TRUE(is_u64(latency));
    EXPECT_EQ(latency->u, 60'000u);
    const auto* source = jget(*adaptive, "capacity_source");
    ASSERT_TRUE(is_u64(source));
    EXPECT_EQ(source->u, 3u);
    const auto* health = jget(*adaptive, "health");
    ASSERT_TRUE(is_str(health));
    EXPECT_EQ(health->s, "healthy");
    const auto relay_runtime =
        parse_json(export_relay_json(relay, seds_relay_export_runtime_stats_len, seds_relay_export_runtime_stats));
    const auto* relay_sides = jget(relay_runtime, "sides");
    ASSERT_TRUE(is_array(relay_sides) && !relay_sides->array.empty());
    const auto* relay_adaptive = jget(relay_sides->array[0], "adaptive");
    ASSERT_NE(relay_adaptive, nullptr);
    const auto* relay_latency = jget(*relay_adaptive, "latency_us");
    ASSERT_TRUE(is_u64(relay_latency));
    EXPECT_EQ(relay_latency->u, 2'000u);

    // Nothing measured to a board yet: an empty array.
    const auto paths = parse_json(
        export_router_json(router, seds_router_export_destination_paths_len, seds_router_export_destination_paths));
    ASSERT_TRUE(is_array(&paths));
    EXPECT_TRUE(paths.array.empty());
    const auto relay_paths = parse_json(
        export_relay_json(relay, seds_relay_export_destination_paths_len, seds_relay_export_destination_paths));
    ASSERT_TRUE(is_array(&relay_paths));
    EXPECT_TRUE(relay_paths.array.empty());
    EXPECT_LT(seds_router_export_destination_paths_len(nullptr), 0);

    seds_router_free(router);
    seds_relay_free(relay);
}

}  // namespace
