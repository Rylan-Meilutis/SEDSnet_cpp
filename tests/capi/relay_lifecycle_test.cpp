// Relay lifecycle, argument validation, side callbacks and the latest-value
// setter through the C ABI (src/c_api/relay.rs, sides.rs). Ports of the
// relay halves of upstream src/c_api/tests.rs
// (`latest_value_setters_validate_handles_sides_and_disable`,
// `c_side_backpressure_retains_relay_packet_until_transport_accepts`) and the
// non-JSON parts of tests/config.rs and tests/logging_topology.rs; the JSON
// export checks are in relay_stats_test.cpp.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>

#include "../unit/test_support.hpp"
#include "relay_test_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
extern "C" int32_t seds_relay_set_latest_value_side(SedsRelay* r, int32_t side);
#endif

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

int32_t bad() { return status(TelemetryError::BadArg()); }

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
// Relay half of `latest_value_setters_validate_handles_sides_and_disable`
// (the router half is in router_routes_test.cpp).
TEST(CApiRelay, LatestValueSetterValidatesHandleSidesAndDisable) {
    EXPECT_EQ(seds_relay_set_latest_value_side(nullptr, 0), bad());
    auto relay = std::make_shared<relay::Relay>(router::make_fn_clock([] { return uint64_t{0}; }));
    const auto radio = relay->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    SedsRelay handle{relay};
    EXPECT_EQ(seds_relay_set_latest_value_side(&handle, -2), bad());
    EXPECT_EQ(seds_relay_set_latest_value_side(&handle, 127), bad());
    EXPECT_EQ(seds_relay_set_latest_value_side(&handle, static_cast<int32_t>(radio)), 0);
    EXPECT_EQ(seds_relay_set_latest_value_side(&handle, -1), 0);
}
#endif

struct BackpressureProbe {
    std::atomic<bool> busy{false};
    std::atomic<size_t> delivered{0};
};

SedsResult busy_packed(const uint8_t*, size_t, void* user) {
    auto* probe = static_cast<BackpressureProbe*>(user);
    if (probe->busy.load()) {
        return static_cast<SedsResult>(status(TelemetryError::Io("busy")));
    }
    probe->delivered.fetch_add(1);
    return SEDS_OK;
}
SedsResult busy_packet(const SedsPacketView*, void* user) { return busy_packed(nullptr, 0, user); }

uint64_t atomic_clock(void* user) { return static_cast<std::atomic<uint64_t>*>(user)->load(); }

TEST(CApiRelay, SideBackpressureRetainsRelayPacketUntilTransportAccepts) {
    test::ensure_common_test_schema();
    std::atomic<uint64_t> now{0};
    for (int kind = 0; kind < 2; ++kind) {
        BackpressureProbe ingress;
        BackpressureProbe egress;
        now.store(0);
        SedsRelay* r = seds_relay_new(atomic_clock, &now);
        ASSERT_NE(r, nullptr);
        const int32_t a = seds_relay_add_side_packed(r, nullptr, 0, busy_packed, &ingress, false);
        const int32_t b = kind == 0 ? seds_relay_add_side_packed(r, nullptr, 0, busy_packed, &egress, false)
                                    : seds_relay_add_side_packet(r, nullptr, 0, busy_packet, &egress, false);
        ASSERT_TRUE(a >= 0 && b >= 0);
        relay_rx(r, b, discovery_101("DEST", 0));
        EXPECT_EQ(seds_relay_process_all_queues(r), 0);
        egress.delivered.store(0);
        egress.busy.store(true);
        relay_rx(r, a, f32_packet({1.0f, 2.0f, 3.0f}, 10));
        EXPECT_EQ(seds_relay_process_all_queues(r), 0) << "kind " << kind << ": retain on busy";
        EXPECT_EQ(egress.delivered.load(), 0u);
        egress.busy.store(false);
        now.store(1);
        EXPECT_EQ(seds_relay_process_all_queues(r), 0);
        EXPECT_GT(egress.delivered.load(), 0u) << "kind " << kind << ": drain retained frame";
        seds_relay_free(r);
    }
}

// Accept/reject half of `c_abi_router_and_relay_accept_runtime_memory_limits`.
TEST(CApiRelay, AcceptsRuntimeMemoryLimits) {
    SedsRuntimeMemoryConfig memory{4096, 8, 512, 2.0};
    SedsRelay* relay = seds_relay_new_with_memory(nullptr, nullptr, &memory);
    ASSERT_NE(relay, nullptr);
    seds_relay_free(relay);

    SedsRuntimeMemoryConfig bad_cfg = memory;
    bad_cfg.max_queue_budget = 0;
    EXPECT_EQ(seds_relay_new_with_memory(nullptr, nullptr, &bad_cfg), nullptr);
    // NULL memory means the defaults.
    relay = seds_relay_new_with_memory(nullptr, nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    seds_relay_free(relay);
    seds_relay_free(nullptr);
}

// Setter half of `c_abi_sender_id_setters_update_exported_topology`.
TEST(CApiRelay, SenderIdSetterValidatesAndUpdatesRelay) {
    test::ensure_common_test_schema();
    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    const int32_t side_id = seds_relay_add_side_packed(relay, "UPLINK", 6, packed_ok_cb, nullptr, false);
    ASSERT_GE(side_id, 0);
    relay_rx(relay, side_id, discovery_101("REMOTE_A", 0));
    EXPECT_EQ(seds_relay_process_rx_queue(relay), 0);
    EXPECT_EQ(seds_relay_set_sender_id(relay, "RELAY_RUNTIME", 13), 0);
    EXPECT_EQ(std::string_view(relay->inner->sender()), "RELAY_RUNTIME");

    EXPECT_EQ(seds_relay_set_sender_id(nullptr, "X", 1), bad());
    EXPECT_EQ(seds_relay_set_sender_id(relay, nullptr, 1), bad());
    const char invalid_utf8[] = {static_cast<char>(0xff)};
    EXPECT_EQ(seds_relay_set_sender_id(relay, invalid_utf8, 1), bad());
    EXPECT_EQ(std::string_view(relay->inner->sender()), "RELAY_RUNTIME");
    seds_relay_free(relay);
}

// Not an upstream test: every entry point rejects a NULL handle and the
// side/route arguments upstream range-checks before touching the relay.
TEST(CApiRelay, RejectsNullHandleAndOutOfRangeSides) {
    test::ensure_common_test_schema();
    EXPECT_EQ(seds_relay_announce_discovery(nullptr), bad());
    EXPECT_EQ(seds_relay_announce_leave(nullptr), bad());
    EXPECT_EQ(seds_relay_poll_discovery(nullptr, nullptr), bad());
    EXPECT_EQ(seds_relay_periodic(nullptr, 0), bad());
    EXPECT_EQ(seds_relay_add_side_packed(nullptr, nullptr, 0, packed_ok_cb, nullptr, false), bad());
    EXPECT_EQ(seds_relay_add_side_packet(nullptr, nullptr, 0, pkt_counter_cb, nullptr, false), bad());
    EXPECT_EQ(seds_relay_process_rx_queue(nullptr), bad());
    EXPECT_EQ(seds_relay_process_tx_queue(nullptr), bad());
    EXPECT_EQ(seds_relay_process_all_queues(nullptr), bad());
    EXPECT_EQ(seds_relay_clear_queues(nullptr), bad());
    EXPECT_EQ(seds_relay_process_rx_queue_with_timeout(nullptr, 1), bad());
    EXPECT_EQ(seds_relay_process_tx_queue_with_timeout(nullptr, 1), bad());
    EXPECT_EQ(seds_relay_process_all_queues_with_timeout(nullptr, 1), bad());
    EXPECT_EQ(seds_relay_drain_queues_with_timeout(nullptr, 1), bad());
    EXPECT_EQ(seds_relay_rx_packed_from_side(nullptr, 0, nullptr, 0), bad());
    EXPECT_EQ(seds_relay_rx_packet_from_side(nullptr, 0, nullptr), bad());

    SedsRelay* relay = seds_relay_new(nullptr, nullptr);
    ASSERT_NE(relay, nullptr);
    // A missing TX callback is rejected; the name may be NULL.
    EXPECT_EQ(seds_relay_add_side_packed(relay, nullptr, 0, nullptr, nullptr, false), bad());
    EXPECT_EQ(seds_relay_add_side_packet(relay, nullptr, 0, nullptr, nullptr, false), bad());
    const int32_t side = seds_relay_add_side_packed(relay, nullptr, 0, packed_ok_cb, nullptr, false);
    ASSERT_GE(side, 0);
    EXPECT_GT(seds_relay_add_side_packed_small_packets(relay, "S", 1, packed_ok_cb, nullptr, false, 64), side);

    EXPECT_EQ(seds_relay_remove_side(relay, -1), bad());
    EXPECT_EQ(seds_relay_set_side_ingress_enabled(relay, -1, true), bad());
    EXPECT_EQ(seds_relay_set_side_egress_enabled(relay, -1, true), bad());
    EXPECT_EQ(seds_relay_note_side_link_probe_sample(relay, -1, 1, 1), bad());
    EXPECT_EQ(seds_relay_set_side_link_estimate(relay, -1, 1, 1), bad());
    EXPECT_EQ(seds_relay_set_route(relay, -2, side, true), bad());
    EXPECT_EQ(seds_relay_set_route(relay, side, -1, true), bad());
    EXPECT_EQ(seds_relay_clear_route(relay, -2, side), bad());
    EXPECT_EQ(seds_relay_set_route_weight(relay, -2, side, 1), bad());
    EXPECT_EQ(seds_relay_clear_route_weight(relay, side, -1), bad());
    EXPECT_EQ(seds_relay_set_route_priority(relay, -2, side, 1), bad());
    EXPECT_EQ(seds_relay_clear_route_priority(relay, side, -1), bad());
    EXPECT_EQ(seds_relay_set_source_route_mode(relay, -2, Seds_RSM_Fanout), bad());
    EXPECT_EQ(seds_relay_set_source_route_mode(relay, side, static_cast<SedsRouteSelectionMode>(9)), bad());
    EXPECT_EQ(seds_relay_clear_source_route_mode(relay, -2), bad());
    // An unknown data type is InvalidType, after the side checks.
    EXPECT_EQ(seds_relay_set_typed_route(relay, -1, 0xFFFF'FFFFu, side, true), status(TelemetryError::InvalidType()));
    EXPECT_EQ(seds_relay_clear_typed_route(relay, -2, 0xFFFF'FFFFu, side), bad());
    EXPECT_EQ(seds_relay_rx_packed_from_side(relay, 0, nullptr, 1), bad());
    EXPECT_EQ(seds_relay_rx_packet_from_side(relay, 0, nullptr), bad());

    // A view that does not convert to a packet is InvalidType.
    SedsPacketView view{};
    view.ty = 0xFFFF'FFFFu;
    EXPECT_EQ(seds_relay_rx_packet_from_side(relay, 0, &view), status(TelemetryError::InvalidType()));

    bool did_queue = true;
    EXPECT_EQ(seds_relay_poll_discovery(relay, &did_queue), 0);
    EXPECT_EQ(seds_relay_poll_discovery(relay, nullptr), 0);
    EXPECT_EQ(seds_relay_clear_queues(relay), 0);
    EXPECT_EQ(seds_relay_set_route(relay, -1, side, true), 0);
    EXPECT_EQ(seds_relay_clear_route(relay, -1, side), 0);
    seds_relay_free(relay);
}

}  // namespace
