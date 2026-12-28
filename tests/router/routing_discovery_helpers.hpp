// Helpers of upstream src/tests/router_tests/discovery_tests.rs, shared by
// the tests/router/routing_discovery_*_test.cpp ports of its submodules.
// (discovery_tests.rs itself defines no tests.)
#pragma once

#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include "crypto.hpp"
#include "diagnostics.hpp"
#include "lib.hpp"
#include "message_meta.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
// File-local in every test that includes it (no cross-header ODR clashes).
namespace {

/// `crypto_test_guard`: serializes the crypto tests and clears every
/// process-wide provider and key.
inline std::unique_lock<std::mutex> crypto_test_guard() {
    static std::mutex lock;
    std::unique_lock<std::mutex> guard(lock);
    crypto::clear_c_cryptography_provider();
    crypto::clear_rust_cryptography_provider();
    crypto::clear_software_keys();
    return guard;
}

inline DataEndpoint endpoint_or_register(std::string_view name, std::string_view description) {
    if (auto ep = DataEndpoint::try_named(name)) return *ep;
    auto registered = config::register_endpoint_with_description(name, description, false);
    if (registered.is_err()) std::abort();
    return registered.value();
}

/// `ensure_topology_test_schema`.
inline void ensure_topology_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        const DataEndpoint radio = endpoint_or_register("RADIO", "test radio endpoint");
        const DataEndpoint sd_card = endpoint_or_register("SD_CARD", "test sd endpoint");
        if (!DataType::try_named("GPS_DATA")) {
            const DataEndpoint eps[] = {radio, sd_card};
            if (config::register_data_type_with_description(
                    "GPS_DATA", "test gps data type",
                    MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::None,
                    1)
                    .is_err()) {
                std::abort();
            }
        }
    });
}

/// `ensure_reliable_overlap_test_schema`.
inline DataType ensure_reliable_overlap_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        const DataEndpoint gs = endpoint_or_register("GROUND_STATION", "test ground station endpoint");
        const DataEndpoint actuator = endpoint_or_register("ACTUATOR_BOARD", "test actuator endpoint");
        if (!DataType::try_named("RELIABLE_COMMAND_TEST")) {
            const DataEndpoint eps[] = {gs, actuator};
            if (config::register_data_type_with_description(
                    "RELIABLE_COMMAND_TEST", "test reliable command type",
                    MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps,
                    ReliableMode::Ordered, 1)
                    .is_err()) {
                std::abort();
            }
        }
    });
    return DataType::named("RELIABLE_COMMAND_TEST");
}

/// `ensure_managed_variable_test_schema`.
inline DataType ensure_managed_variable_test_schema() {
    ensure_reliable_overlap_test_schema();
    const DataEndpoint actuator = DataEndpoint::named("ACTUATOR_BOARD");
    if (!DataType::try_named("MANAGED_VARIABLE_TEST")) {
        if (config::register_data_type_with_description(
                "MANAGED_VARIABLE_TEST",
                "non-hop-reliable managed variable used to verify end-to-end ACK routing",
                MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data),
                std::span<const DataEndpoint>(&actuator, 1), ReliableMode::None, 1)
                .is_err()) {
            std::abort();
        }
    }
    return DataType::named("MANAGED_VARIABLE_TEST");
}

/// `SharedClock { now_ms: Arc<AtomicU64> }`: the test-held time.
using SharedClock = ManualClock;

/// `endpoint_by_name`.
inline std::optional<DataEndpoint> endpoint_by_name(std::string_view name) {
    for (uint32_t i = 0; i <= MAX_VALUE_DATA_ENDPOINT; ++i) {
        if (auto ep = DataEndpoint::try_from_u32(i); ep && ep->as_str().view() == name) return ep;
    }
    return std::nullopt;
}

/// `datatype_by_name`.
inline std::optional<DataType> datatype_by_name(std::string_view name) {
    for (uint32_t i = 0; i <= MAX_VALUE_DATA_TYPE; ++i) {
        if (auto ty = DataType::try_from_u32(i); ty && get_message_name(*ty).view() == name) return ty;
    }
    return std::nullopt;
}

/// `pump_routers`.
inline void pump_routers(std::initializer_list<const Router*> routers, size_t rounds) {
    for (size_t i = 0; i < rounds; ++i) {
        for (const Router* router : routers) ASSERT_TRUE(router->process_all_queues().is_ok());
    }
}

/// `side_stats`.
inline const diagnostics::RuntimeSideStats& side_stats(const diagnostics::RuntimeStatsSnapshot& stats,
                                                      size_t side_id) {
    for (const auto& side : stats.sides) {
        if (side.side_id == side_id) return side;
    }
    std::abort();
}

/// `type_stats`.
inline const diagnostics::RuntimeTypeStats& type_stats(const diagnostics::RuntimeSideStats& side, DataType ty) {
    for (const auto& item : side.data_types) {
        if (item.data_type == ty) return item;
    }
    std::abort();
}

/// `RouterConfig::new([handler])` with a no-op packet handler on `ep`.
inline router::EndpointHandler noop_packet_handler(DataEndpoint ep) {
    return router::EndpointHandler::new_packet_handler(
        ep, router::PacketHandlerFn([](const Packet&) -> Result<void> { return Ok(); }));
}

/// A packet side handler that accepts and drops.
inline ArcFn<Result<void>(const Packet&)> drop_packets() {
    return ArcFn<Result<void>(const Packet&)>([](const Packet&) -> Result<void> { return Ok(); });
}

/// A packed side handler that accepts and drops.
inline ArcFn<Result<void>(std::span<const uint8_t>)> drop_frames() {
    return ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); });
}

}  // namespace
}  // namespace sedsnet::routing_test
