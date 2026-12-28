// Relay C API calls checked through the relay JSON exports
// (seds_relay_export_*, upstream src/c_api/stats.rs, ported by the stats
// group). Ports of the relay tests and relay halves in upstream
// src/c_api/tests/config.rs, tests/logging_topology.rs and
// tests/stats_profiles.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "../unit/test_support.hpp"
#include "relay_test_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

// Relay half of `c_abi_router_and_relay_accept_runtime_memory_limits`.
TEST(CApiRelayStats, AcceptsRuntimeMemoryLimitsInMemoryLayout) {
    SedsRuntimeMemoryConfig memory{4096, 8, 512, 2.0};
    SedsRelay* relay = seds_relay_new_with_memory(nullptr, nullptr, &memory);
    ASSERT_NE(relay, nullptr);
    const auto doc = parse_json(
        export_relay_json(relay, seds_relay_export_memory_layout_len, seds_relay_export_memory_layout));
    const auto* shared = jget(doc, "shared_queue_bytes_allocated");
    ASSERT_TRUE(is_u64(shared));
    EXPECT_EQ(shared->u, 4096u);
    const auto* recent = jget(doc, "recent_rx_bytes_allocated");
    ASSERT_TRUE(is_u64(recent));
    EXPECT_EQ(recent->u, 64u);
    seds_relay_free(relay);

    SedsRuntimeMemoryConfig bad = memory;
    bad.max_queue_budget = 0;
    EXPECT_EQ(seds_relay_new_with_memory(nullptr, nullptr, &bad), nullptr);
}

// Relay half of `c_abi_sender_id_setters_update_exported_topology`.
TEST(CApiRelayStats, SenderIdSetterUpdatesExportedTopology) {
    test::ensure_common_test_schema();
    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    const int32_t side_id = seds_relay_add_side_packed(relay, "UPLINK", 6, packed_ok_cb, nullptr, false);
    ASSERT_GE(side_id, 0);
    relay_rx(relay, side_id, discovery_101("REMOTE_A", 0));
    EXPECT_EQ(seds_relay_process_rx_queue(relay), 0);
    EXPECT_EQ(seds_relay_set_sender_id(relay, "RELAY_RUNTIME", 13), 0);
    const auto topology =
        parse_json(export_relay_json(relay, seds_relay_export_topology_len, seds_relay_export_topology));
    assert_topology_json_shape(topology, "RELAY_RUNTIME");
    seds_relay_free(relay);
}

TEST(CApiRelayStats, RuntimeStatsJsonHasExpectedSchema) {
    test::ensure_common_test_schema();
    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    const int32_t side_id = seds_relay_add_side_packed(relay, "UPLINK", 6, packed_ok_cb, nullptr, false);
    ASSERT_GE(side_id, 0);
    relay_rx(relay, side_id, discovery_101("REMOTE_A", 0));
    EXPECT_EQ(seds_relay_process_rx_queue(relay), 0);

    const auto topology =
        parse_json(export_relay_json(relay, seds_relay_export_topology_len, seds_relay_export_topology));
    assert_topology_json_shape(topology, "RELAY");
    const auto runtime =
        parse_json(export_relay_json(relay, seds_relay_export_runtime_stats_len, seds_relay_export_runtime_stats));
    assert_runtime_json_shape(runtime, "UPLINK");
    seds_relay_free(relay);
}

TEST(CApiRelayStats, PackedProfileSetsCompactSideOptions) {
    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    const char name[] = "PROFILE_UPLINK";
    const int32_t side_id = seds_relay_add_side_packed_profile(relay, name, sizeof(name) - 1, packed_ok_cb, nullptr,
                                                               false, SEDS_SIDE_TRANSPORT_PROFILE_IPV4_LIKE, 0, 0, 3);
    ASSERT_GE(side_id, 0);
    EXPECT_EQ(seds_relay_add_side_packed_profile(relay, name, sizeof(name) - 1, packed_ok_cb, nullptr, false,
                                                 static_cast<SedsSideTransportProfile>(99), 0, 0, 3),
              status(TelemetryError::BadArg()));

    const auto runtime =
        parse_json(export_relay_json(relay, seds_relay_export_runtime_stats_len, seds_relay_export_runtime_stats));
    const auto* side = find_by_str(jget(runtime, "sides"), "side_name", "PROFILE_UPLINK");
    ASSERT_NE(side, nullptr);
    const auto* profile = jget(*side, "side_transport_profile");
    ASSERT_TRUE(is_str(profile));
    EXPECT_EQ(profile->s, "ipv4_like");
    const auto* target = jget(*side, "compact_header_target_bytes");
    ASSERT_TRUE(is_u64(target));
    EXPECT_EQ(target->u, relay::IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES);
    const auto* templates = jget(*side, "max_side_transport_templates");
    ASSERT_TRUE(is_u64(templates));
    EXPECT_EQ(templates->u, 3u);
    const auto* header = jget(*side, "header_template_enabled");
    ASSERT_TRUE(is_bool(header));
    EXPECT_TRUE(header->b);
    seds_relay_free(relay);
}

// Relay half of `c_abi_link_estimates_and_destination_paths`.
TEST(CApiRelayStats, LinkEstimatesAndDestinationPaths) {
    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    const int32_t relay_side = seds_relay_add_side_packed(relay, "LINK", 4, packed_ok_cb, nullptr, false);
    EXPECT_EQ(seds_relay_set_side_link_estimate(relay, relay_side, 11'520, 2'000), 0);
    EXPECT_LT(static_cast<int32_t>(seds_relay_set_side_link_estimate(relay, 99, 1, 1)), 0);

    const auto runtime =
        parse_json(export_relay_json(relay, seds_relay_export_runtime_stats_len, seds_relay_export_runtime_stats));
    const auto* sides = jget(runtime, "sides");
    ASSERT_TRUE(is_array(sides) && !sides->array.empty());
    const auto* adaptive = jget(sides->array[0], "adaptive");
    ASSERT_NE(adaptive, nullptr);
    const auto* latency = jget(*adaptive, "latency_us");
    ASSERT_TRUE(is_u64(latency));
    EXPECT_EQ(latency->u, 2'000u);

    // Nothing measured to a board yet: an empty array.
    const auto paths = parse_json(
        export_relay_json(relay, seds_relay_export_destination_paths_len, seds_relay_export_destination_paths));
    ASSERT_TRUE(is_array(&paths));
    EXPECT_TRUE(paths.array.empty());
    seds_relay_free(relay);
}

}  // namespace
