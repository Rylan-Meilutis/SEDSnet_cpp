// Managed / network variables through the C ABI (src/c_api/managed.rs).
// Ports of upstream src/c_api/tests/config.rs
// `router_c_abi_managed_variable_cache_roundtrips_packed_value` and
// src/tests/c_api_cache_invalidation.rs.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../unit/test_support.hpp"
#include "router_test_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::capi_test;

TEST(CApiRouterManaged, CacheRoundtripsPackedValue) {
    test::ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const std::array<DataEndpoint, 1> endpoints{DataEndpoint::named("RADIO")};
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);

    EXPECT_EQ(seds_router_enable_managed_variable(router, ty.as_u32()), 0);
    const std::array<float, 3> values{4.0f, 5.0f, 6.0f};
    auto pkt = Packet::from_f32_slice(ty, values, endpoints, 42).value();
    const auto bytes = wire_format::pack_packet(pkt);
    EXPECT_EQ(seds_router_seed_managed_variable_packed(router, bytes.data(), bytes.size()), 0);
    const int32_t need = seds_router_cached_managed_variable_packed_len(router, ty.as_u32());
    ASSERT_GT(need, 0);
    std::vector<uint8_t> out(static_cast<size_t>(need));
    const int32_t got = seds_router_cached_managed_variable_packed(router, ty.as_u32(), out.data(), out.size());
    EXPECT_EQ(got, need);
    auto decoded = wire_format::unpack_packet(out).value();
    EXPECT_EQ(decoded.data_type(), ty);
    EXPECT_EQ(decoded.data_as_f32().value(), std::vector<float>(values.begin(), values.end()));

    // A too-small buffer reports the size mismatch.
    EXPECT_EQ(seds_router_cached_managed_variable_packed(router, ty.as_u32(), out.data(), out.size() - 1),
              status(TelemetryError::SizeMismatch(out.size(), out.size() - 1)));
    EXPECT_EQ(seds_router_cached_managed_variable_packed(router, ty.as_u32(), nullptr, 0),
              status(TelemetryError::BadArg()));

    seds_router_free(router);
}

std::pair<DataType, DataEndpoint> schema(const std::string& name) {
    auto ep = config::register_endpoint(name, false).value();
    auto ty = config::register_data_type(name, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                         std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 0)
                  .value();
    return {ty, ep};
}

Packet byte_packet(DataType ty, DataEndpoint ep, uint64_t ts, uint8_t value) {
    const uint8_t b = value;
    return Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "CACHE_WRITER", ts,
                        SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(&b, 1)))
        .value();
}

TEST(CApiRouterManaged, CacheRetirementValidatesHandlesAndOptionalOutputs) {
    auto [ty, ep] = schema("C_CACHE_RETIREMENT");
    const int32_t bad = status(TelemetryError::BadArg());
    bool removed = true;
    size_t count = 77;
    EXPECT_EQ(seds_router_invalidate_network_variable_cache(nullptr, ty.as_u32(), &removed), bad);
    EXPECT_EQ(seds_router_clear_network_variable_caches(nullptr, &count), bad);
    EXPECT_TRUE(removed);
    EXPECT_EQ(count, 77u);
    SedsRouter* handle = wrap(router::Router::make(router::RouterConfig::make({})));
    EXPECT_EQ(seds_router_enable_network_variable(handle, ty.as_u32(), true, false), 0);
    const Packet value = byte_packet(ty, ep, 41, 1);
    const auto wire = wire_format::pack_packet(value);
    EXPECT_EQ(seds_router_seed_managed_variable_packed(handle, wire.data(), wire.size()), 0);
    EXPECT_EQ(seds_router_invalidate_network_variable_cache(handle, ty.as_u32(), &removed), 0);
    EXPECT_TRUE(removed);
    EXPECT_EQ(seds_router_cached_managed_variable_packed_len(handle, ty.as_u32()), 0);
    EXPECT_EQ(seds_router_invalidate_network_variable_cache(handle, ty.as_u32(), nullptr), 0);
    EXPECT_EQ(seds_router_seed_managed_variable_packed(handle, wire.data(), wire.size()), 0);
    EXPECT_EQ(seds_router_clear_network_variable_caches(handle, &count), 0);
    EXPECT_EQ(count, 1u);
    EXPECT_EQ(seds_router_clear_network_variable_caches(handle, nullptr), 0);
    EXPECT_EQ(seds_router_set_network_variable_packed(handle, wire.data(), wire.size()),
              status(TelemetryError::PermissionDenied()));
    SedsRouter* relay = wrap(router::Router::make(router::RouterConfig::relay()));
    EXPECT_EQ(seds_router_invalidate_network_variable_cache(relay, ty.as_u32(), &removed), 0);
    EXPECT_FALSE(removed);
    EXPECT_EQ(seds_router_clear_network_variable_caches(relay, &count), 0);
    EXPECT_EQ(count, 0u);
    auto tx = relay->inner->tx(value);
    ASSERT_TRUE(tx.is_err());
    EXPECT_EQ(tx.error(), TelemetryError::PermissionDenied());
    delete relay;
    delete handle;
}

struct RetryState {
    SedsRouter* router = nullptr;
    DataType ty;
    std::atomic<size_t> calls{0};
    bool retire = false;
};

SedsResult reject_first(const SedsPacketView*, void* user) {
    auto* state = static_cast<RetryState*>(user);
    if (state->calls.fetch_add(1, std::memory_order_relaxed) == 0) {
        if (state->retire) {
            bool removed = false;
            EXPECT_EQ(seds_router_invalidate_network_variable_cache(state->router, state->ty.as_u32(), &removed), 0);
            EXPECT_TRUE(removed);
        }
        return static_cast<SedsResult>(status(TelemetryError::HandlerError("injected owner refusal")));
    }
    return SEDS_OK;
}

TEST(CApiRouterManaged, CallbackCanRetireRejectedPacketAndKeepExactWireRetry) {
    for (bool retire : {false, true}) {
        auto [ty, ep] = schema(retire ? "C_CACHE_RETRY_RETIRE" : "C_CACHE_RETRY_CONTROL");
        std::vector<router::EndpointHandler> handlers;
        handlers.push_back(
            router::EndpointHandler::new_packet_handler(ep, [](const Packet&) -> Result<void> { return Ok(); }));
        SedsRouter* handle = wrap(router::Router::make(router::RouterConfig::make(std::move(handlers))));
        RetryState state;
        state.router = handle;
        state.ty = ty;
        state.retire = retire;
        EXPECT_EQ(seds_router_enable_network_variable(handle, ty.as_u32(), true, false), 0);
        EXPECT_EQ(seds_router_on_network_variable_update(handle, ty.as_u32(), reject_first, &state), 0);
        const auto side =
            handle->inner->add_side_packed("source", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
        const auto bytes = wire_format::pack_packet(byte_packet(ty, ep, 42, 2));
        EXPECT_NE(
            seds_router_receive_packed_from_side(handle, static_cast<uint32_t>(side), bytes.data(), bytes.size()), 0);
        EXPECT_EQ(state.calls.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(!handle->inner->cached_managed_variable(ty).has_value(), retire);
        EXPECT_EQ(
            seds_router_receive_packed_from_side(handle, static_cast<uint32_t>(side), bytes.data(), bytes.size()), 0);
        EXPECT_EQ(state.calls.load(std::memory_order_relaxed), retire ? 2u : 1u)
            << "negative control keeps the original poisoned-cache behavior; explicit retirement must allow its "
               "exact retry";
        delete handle;
    }
}

TEST(CApiRouterManaged, ArgumentValidation) {
    const int32_t bad = status(TelemetryError::BadArg());
    bool flag = true;
    EXPECT_EQ(seds_router_complete_reliable(nullptr, 1), bad);
    EXPECT_FALSE(seds_router_relayed_frame_satisfied(nullptr, 0, nullptr, 0));
    EXPECT_EQ(seds_router_poll_discovery(nullptr, &flag), bad);
    EXPECT_EQ(seds_router_on_network_variable_update(nullptr, 0, nullptr, nullptr), bad);
    seds_router_disable_managed_variable(nullptr, 0);
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    EXPECT_EQ(seds_router_on_network_variable_update(router, 0, nullptr, nullptr), bad);
    EXPECT_EQ(seds_router_set_network_variable_packed(router, nullptr, 0), bad);
    EXPECT_EQ(seds_router_seed_managed_variable_packed(router, nullptr, 0), bad);
    EXPECT_EQ(seds_router_complete_reliable(router, 12345), status(TelemetryError::Io("reliable send not pending")));
    EXPECT_EQ(seds_router_poll_discovery(router, nullptr), 0);
    seds_router_free(router);
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(CApiRouterManaged, TimesyncErrorCodeUs) {
    EXPECT_EQ(seds_timesync_error_code_us(127), UINT32_MAX);
    const uint64_t ns = timesync_discipline::decode_error_code(5);
    EXPECT_EQ(seds_timesync_error_code_us(5), static_cast<uint32_t>(std::min<uint64_t>(ns / 1000, UINT32_MAX - 1)));
}
#endif

}  // namespace
