// Router lifecycle, identity and side backpressure through the C ABI
// (src/c_api/router.rs, sides.rs). Ports of upstream
// src/c_api/tests/config.rs (router parts),
// src/tests/c_api_sender_identity_match.rs and the router half of
// src/c_api/tests.rs `c_side_backpressure_retains_*`.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>

#include "../unit/test_support.hpp"
#include "c_api/router_group_helpers.hpp"
#include "discovery.hpp"
#include "router_test_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

TEST(CApiRouter, RejectsReservedDiscoveryEndpointHandler) {
    SedsLocalEndpointDesc desc{};
    desc.endpoint = DataEndpoint::DISCOVERY.as_u32();
    desc.packet_handler = pkt_counter_cb;
    desc.packed_handler = nullptr;
    desc.user = nullptr;
    EXPECT_EQ(seds_router_new(nullptr, nullptr, &desc, 1), nullptr);
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(CApiRouter, RejectsReservedTimesyncEndpointHandler) {
    SedsLocalEndpointDesc desc{};
    desc.endpoint = DataEndpoint::TIME_SYNC.as_u32();
    desc.packet_handler = pkt_counter_cb;
    EXPECT_EQ(seds_router_new(nullptr, nullptr, &desc, 1), nullptr);
}
#endif

// Router half of `c_abi_router_and_relay_accept_runtime_memory_limits`. The
// memory-layout JSON checks need seds_router_export_memory_layout (stats
// group); here the accepted / rejected configs and the configured budget.
TEST(CApiRouter, AcceptsRuntimeMemoryLimits) {
    SedsRuntimeMemoryConfig memory{4096, 8, 512, 2.0};
    SedsRouter* router = seds_router_new_with_memory(nullptr, nullptr, nullptr, 0, 2, 0, &memory);
    ASSERT_NE(router, nullptr);
    seds_router_free(router);

    SedsRuntimeMemoryConfig bad = memory;
    bad.max_queue_budget = 0;
    EXPECT_EQ(seds_router_new_with_memory(nullptr, nullptr, nullptr, 0, 2, 0, &bad), nullptr);
    // Unknown E2E mode codes are rejected by both _ex constructors.
    EXPECT_EQ(seds_router_new_ex(nullptr, nullptr, nullptr, 0, 4, 0), nullptr);
    EXPECT_EQ(seds_router_new_with_memory(nullptr, nullptr, nullptr, 0, 4, 0, &memory), nullptr);
    // NULL memory means the defaults.
    router = seds_router_new_with_memory(nullptr, nullptr, nullptr, 0, 0, 7, nullptr);
    ASSERT_NE(router, nullptr);
    seds_router_free(router);
    seds_router_free(nullptr);
}

TEST(CApiRouter, SenderMatchValidatesCountedUtf8AndFailsClosed) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    const char sender[] = "identity-source";
    const size_t n = sizeof(sender) - 1;
    const char* p = sender;
    const size_t too_long = static_cast<size_t>(PTRDIFF_MAX) + 1;
    EXPECT_TRUE(seds_router_sender_matches_hostname(router, p, n, p, n));
    EXPECT_FALSE(seds_router_sender_matches_hostname(nullptr, p, n, p, n));
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, nullptr, 0, p, n));
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, p, 0, p, n));
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, p, n, nullptr, 0));
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, p, too_long, p, n));
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, p, n, p, too_long));
    const char invalid[] = {static_cast<char>(0xFF)};
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, invalid, 1, p, n));
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, p, n, invalid, 1));
    const char alias[] = "@addr:101";
    EXPECT_FALSE(seds_router_sender_matches_hostname(router, alias, sizeof(alias) - 1, p, n));
    seds_router_free(router);
}

TEST(CApiRouter, ArgumentValidation) {
    const int32_t bad = status(TelemetryError::BadArg());
    uint32_t address = 0;
    EXPECT_EQ(seds_router_set_sender_id(nullptr, "x", 1), bad);
    EXPECT_EQ(seds_router_current_address(nullptr, &address), bad);
    EXPECT_EQ(seds_router_configure_address(nullptr, 0, 0), bad);
    EXPECT_EQ(seds_router_resolve_hostname_address(nullptr, "x", 1, &address), bad);
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    EXPECT_EQ(seds_router_set_sender_id(router, nullptr, 1), bad);
    const char invalid[] = {static_cast<char>(0xFF)};
    EXPECT_EQ(seds_router_set_sender_id(router, invalid, 1), bad);
    EXPECT_EQ(seds_router_set_sender_id(router, "NODE", 4), 0);
    EXPECT_EQ(router->inner->sender(), "NODE");
    EXPECT_EQ(seds_router_set_preferred_discovery_master(router, nullptr, 3), bad);
    EXPECT_EQ(seds_router_set_preferred_discovery_master(router, nullptr, 0), 0);
    EXPECT_EQ(seds_router_current_address(router, nullptr), bad);
    EXPECT_EQ(seds_router_configure_address(router, 3, 5), bad);
    EXPECT_EQ(seds_router_configure_address(router, 2, 0), 0);
    ASSERT_EQ(seds_router_current_address(router, &address), 0);
    EXPECT_EQ(address, 1u);  // a requested 0 becomes 1
    EXPECT_EQ(seds_router_resolve_hostname_address(router, "NOT_KNOWN", 9, &address), bad);
    EXPECT_EQ(seds_router_resolve_hostname_address(router, nullptr, 2, &address), bad);
    seds_router_free(router);
}

struct BackpressureProbe {
    std::atomic<bool> busy{true};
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
SedsResult busy_priority(const uint8_t* bytes, size_t len, uint8_t, void* user) {
    return busy_packed(bytes, len, user);
}
SedsResult busy_packet(const SedsPacketView*, void* user) { return busy_packed(nullptr, 0, user); }

uint64_t atomic_clock(void* user) { return static_cast<std::atomic<uint64_t>*>(user)->load(); }

TEST(CApiRouter, SideBackpressureRetainsRouterPacketUntilTransportAccepts) {
    test::ensure_common_test_schema();
    std::atomic<uint64_t> now{0};
    for (int kind = 0; kind < 3; ++kind) {
        now.store(0);
        BackpressureProbe probe;
        void* user = &probe;
        SedsRouter* r = wrap(router::Router::new_with_clock(
            router::RouterConfig{}, std::make_unique<c_api::router_group::FfiClock>(atomic_clock, &now)));
        int32_t side = -1;
        switch (kind) {
            case 0:
                side = seds_router_add_side_packed(r, nullptr, 0, busy_packed, user, false);
                break;
            case 1:
                side = seds_router_add_side_packet(r, nullptr, 0, busy_packet, user, false);
                break;
            default:
                side = seds_router_add_side_packed_profile_with_priority(
                    r, nullptr, 0, busy_priority, user, false, SEDS_SIDE_TRANSPORT_PROFILE_CANONICAL, 0, 0, 0);
                break;
        }
        ASSERT_GE(side, 0);
        auto packet = discovery::build_discovery_announce("BUSY_TEST", 0, {}).value();
        EXPECT_TRUE(r->inner->tx(packet).is_ok()) << "kind " << kind << ": busy must retain ownership";
        EXPECT_EQ(probe.delivered.load(), 0u);
        probe.busy.store(false);
        now.store(1);
        ASSERT_TRUE(r->inner->process_tx_queue().is_ok());
        EXPECT_GT(probe.delivered.load(), 0u) << "kind " << kind << ": retained frame must drain";
        delete r;  // the Rust test drops the handle without seds_router_free
    }
}

TEST(CApiRouter, AddSideValidatesArguments) {
    const int32_t bad = status(TelemetryError::BadArg());
    EXPECT_EQ(seds_router_add_side_packed(nullptr, nullptr, 0, packed_ok_cb, nullptr, false), bad);
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    EXPECT_EQ(seds_router_add_side_packed(router, nullptr, 0, nullptr, nullptr, false), bad);
    EXPECT_EQ(seds_router_add_side_packet(router, nullptr, 0, nullptr, nullptr, false), bad);
    EXPECT_EQ(seds_router_add_side_packed_profile(router, nullptr, 0, packed_ok_cb, nullptr, false,
                                                  static_cast<SedsSideTransportProfile>(4), 0, 0, 0),
              bad);
    EXPECT_EQ(seds_router_add_side_packed_profile_with_priority(router, nullptr, 0, nullptr, nullptr, false,
                                                                SEDS_SIDE_TRANSPORT_PROFILE_CANONICAL, 0, 0, 0),
              bad);
    // Invalid UTF-8 names fall back to an empty name instead of failing.
    const char invalid[] = {static_cast<char>(0xFF)};
    EXPECT_GE(seds_router_add_side_packed(router, invalid, 1, packed_ok_cb, nullptr, false), 0);
    EXPECT_EQ(seds_router_remove_side(router, -1), bad);
    EXPECT_EQ(seds_router_set_route(router, -2, 0, true), bad);
    EXPECT_EQ(seds_router_set_route(router, -1, -1, true), bad);
    EXPECT_EQ(seds_router_set_source_route_mode(router, -1, static_cast<SedsRouteSelectionMode>(3)), bad);
    EXPECT_EQ(seds_router_set_typed_route(router, -1, 0xFFFF'FFF0u, 0, true),
              status(TelemetryError::InvalidType()));
    seds_router_free(router);
}

}  // namespace
