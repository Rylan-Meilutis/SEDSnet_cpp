// Port of upstream tests/network_variable_cache_invalidation.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// Upstream counts this thread's allocations while ALLOCATIONS is Some.
namespace {
thread_local std::optional<size_t> ALLOCATIONS;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t, std::size_t) {
    if (ALLOCATIONS) ++*ALLOCATIONS;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using router::EndpointHandler;
using router::NetworkVariablePermissions;
using router::Router;
using router::RouterConfig;

template <class F>
auto no_allocations(F f) {
    ALLOCATIONS = 0;
    auto result = f();
    size_t count = *ALLOCATIONS;
    ALLOCATIONS.reset();
    EXPECT_EQ(count, 0u) << "cache retirement must not allocate";
    return result;
}

std::pair<DataType, DataEndpoint> schema(const std::string& name) {
    auto ep = config::register_endpoint(name, false);
    if (ep.is_err()) std::abort();
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type(name, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                         eps, ReliableMode::None, 0);
    if (ty.is_err()) std::abort();
    return {ty.value(), ep.value()};
}

Packet packet(DataType ty, DataEndpoint ep, uint64_t timestamp, uint8_t value) {
    const DataEndpoint eps[] = {ep};
    auto p = Packet::make(ty, eps, "CACHE_WRITER", timestamp, SharedSlice<uint8_t>::copy_from({value}));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

EndpointHandler ok_handler(DataEndpoint ep) {
    return EndpointHandler::new_packet_handler(
        ep, ArcFn<Result<void>(const Packet&)>([](const Packet&) -> Result<void> { return Ok(); }));
}

ArcFn<Result<void>(const Packet&)> counting_callback(std::shared_ptr<std::atomic<size_t>> calls) {
    return ArcFn<Result<void>(const Packet&)>([calls](const Packet&) -> Result<void> {
        calls->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
}

TEST(NetworkVariableCacheInvalidation, SelectiveRetirementKeepsOtherValuesPermissionsAndCallback) {
    auto [a, ep_a] = schema("CACHE_ONLY_SELECTIVE_A");
    auto [b, ep_b] = schema("CACHE_ONLY_SELECTIVE_B");
    auto node = Router::make(RouterConfig::make({ok_handler(ep_a), ok_handler(ep_b)}));
    for (DataType ty : {a, b}) ASSERT_TRUE(node->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    ASSERT_TRUE(node->on_network_variable_update(a, counting_callback(calls)).is_ok());
    Packet first = packet(a, ep_a, 11, 1);
    Packet other = packet(b, ep_b, 12, 2);
    ASSERT_TRUE(node->seed_managed_variable(first).is_ok());
    ASSERT_TRUE(node->seed_managed_variable(other).is_ok());
    const DataType ty_a = a;
    EXPECT_TRUE(no_allocations([&] { return node->invalidate_network_variable_cache(ty_a); }));
    EXPECT_FALSE(node->cached_managed_variable(a).has_value());
    EXPECT_TRUE(node->cached_managed_variable(b) == std::optional<Packet>(other));
    EXPECT_FALSE(no_allocations([&] { return node->invalidate_network_variable_cache(ty_a); }));
    auto denied = node->set_network_variable(first);
    ASSERT_TRUE(denied.is_err());
    EXPECT_EQ(denied.error(), TelemetryError::PermissionDenied());
    ASSERT_TRUE(node->rx(first).is_ok());
    EXPECT_EQ(calls->load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(node->cached_managed_variable(a) == std::optional<Packet>(first));
}

TEST(NetworkVariableCacheInvalidation, ClearAllRetiresEveryObservationButKeepsBothRegistrations) {
    auto [a, ep_a] = schema("CACHE_ONLY_CLEAR_A");
    auto [b, ep_b] = schema("CACHE_ONLY_CLEAR_B");
    auto node = Router::make(RouterConfig::make({ok_handler(ep_a), ok_handler(ep_b)}));
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    for (auto [ty, ep] : {std::pair{a, ep_a}, std::pair{b, ep_b}}) {
        ASSERT_TRUE(node->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
        ASSERT_TRUE(node->on_network_variable_update(ty, counting_callback(calls)).is_ok());
        ASSERT_TRUE(node->seed_managed_variable(packet(ty, ep, 10, 3)).is_ok());
    }
    EXPECT_EQ(no_allocations([&] { return node->clear_network_variable_caches(); }), 2u);
    EXPECT_EQ(no_allocations([&] { return node->clear_network_variable_caches(); }), 0u);
    EXPECT_FALSE(node->cached_managed_variable(a).has_value());
    EXPECT_FALSE(node->cached_managed_variable(b).has_value());
    for (auto [ty, ep] : {std::pair{a, ep_a}, std::pair{b, ep_b}}) {
        Packet update = packet(ty, ep, 20, 4);
        auto denied = node->set_network_variable(update);
        ASSERT_TRUE(denied.is_err());
        EXPECT_EQ(denied.error(), TelemetryError::PermissionDenied());
        ASSERT_TRUE(node->rx(update).is_ok());
        EXPECT_TRUE(node->cached_managed_variable(ty) == std::optional<Packet>(update));
    }
    EXPECT_EQ(calls->load(std::memory_order_relaxed), 2u);
}

TEST(NetworkVariableCacheInvalidation, RejectedPackedValueCanReachTheSameCallbackAgainWithoutRebinding) {
    auto [ty, ep] = schema("CACHE_ONLY_PACKED_RETRY");
    auto node = Router::make(RouterConfig::make({ok_handler(ep)}));
    ASSERT_TRUE(node->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    std::weak_ptr<Router> weak = node;
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    auto invalidated = std::make_shared<std::atomic<bool>>(false);
    const DataType var = ty;
    ASSERT_TRUE(node->on_network_variable_update(
                        ty, ArcFn<Result<void>(const Packet&)>([weak, attempts, invalidated, var](const Packet&) -> Result<void> {
                            if (attempts->fetch_add(1, std::memory_order_relaxed) == 0) {
                                invalidated->store(weak.lock()->invalidate_network_variable_cache(var));
                                return Err(TelemetryError::HandlerError("injected owner refusal"));
                            }
                            return Ok();
                        }))
                    .is_ok());
    auto side = node->add_side_packed(
        "source", ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> {
            return Ok();
        }));
    Packet value = packet(ty, ep, 40, 5);
    auto wire = wire_format::pack_packet(value);
    EXPECT_TRUE(node->rx_packed_from_side(wire, side).is_err());
    EXPECT_TRUE(invalidated->load());
    EXPECT_FALSE(node->cached_managed_variable(ty).has_value());
    ASSERT_TRUE(node->rx_packed_from_side(wire, side).is_ok());
    EXPECT_EQ(attempts->load(std::memory_order_relaxed), 2u);
    EXPECT_TRUE(node->cached_managed_variable(ty) == std::optional<Packet>(value));
}

TEST(NetworkVariableCacheInvalidation, ActualDiscoveryAdvertisementsKeepInvalidatedVariablesRegistered) {
    auto [a, ep_a] = schema("CACHE_ONLY_ADVERTISEMENT_A");
    auto [b, ep_b] = schema("CACHE_ONLY_ADVERTISEMENT_B");
    auto node = Router::new_with_clock(RouterConfig().with_sender("CACHE_ADVERTISER"),
                                       router::make_fn_clock([] { return uint64_t{1000}; }));
    auto captured = std::make_shared<std::vector<Packet>>();
    auto captured_mu = std::make_shared<std::mutex>();
    node->add_side_packet("peer", ArcFn<Result<void>(const Packet&)>([captured, captured_mu](const Packet& p) -> Result<void> {
                              std::lock_guard<std::mutex> lock(*captured_mu);
                              captured->push_back(p);
                              return Ok();
                          }));
    for (auto [ty, ep] : {std::pair{a, ep_a}, std::pair{b, ep_b}}) {
        ASSERT_TRUE(node->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
        ASSERT_TRUE(node->seed_managed_variable(packet(ty, ep, 10, 1)).is_ok());
    }
    const DataType ty_a = a;
    const DataType ty_b = b;
    auto advertise = [&] {
        {
            std::lock_guard<std::mutex> lock(*captured_mu);
            captured->clear();
        }
        ASSERT_TRUE(node->announce_discovery().is_ok());
        ASSERT_TRUE(node->process_all_queues().is_ok());
        std::vector<discovery::AddressAdvertisement> observations;
        {
            std::lock_guard<std::mutex> lock(*captured_mu);
            for (const auto& p : *captured) {
                auto decoded = discovery::decode_discovery_address(p);
                if (decoded.is_ok()) observations.push_back(std::move(decoded).value());
            }
        }
        ASSERT_FALSE(observations.empty()) << "actual router must emit an address advertisement";
        for (const auto& observation : observations) {
            const auto& vars = observation.reachable_network_variables;
            EXPECT_NE(std::find(vars.begin(), vars.end(), ty_a), vars.end());
            EXPECT_NE(std::find(vars.begin(), vars.end(), ty_b), vars.end());
        }
    };
    advertise();
    EXPECT_TRUE(node->invalidate_network_variable_cache(a));
    advertise();
    EXPECT_EQ(node->clear_network_variable_caches(), 1u);
    advertise();
}

}  // namespace
#endif
