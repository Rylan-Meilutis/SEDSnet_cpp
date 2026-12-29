// Relay C API calls checked through the relay JSON exports
// (seds_relay_export_*, upstream src/c_api/stats.rs). Ports of the relay
// tests in upstream src/c_api/tests/stats_profiles.rs; the upstream tests
// that drive a router and a relay together are in
// router_relay_combined_test.cpp.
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

TEST(CApiRelayStats, RelayCAbiRuntimeStatsJsonHasExpectedSchema) {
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

TEST(CApiRelayStats, RelayCAbiPackedProfileSetsCompactSideOptions) {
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

}  // namespace
