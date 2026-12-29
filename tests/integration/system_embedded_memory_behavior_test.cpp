// Port of upstream tests/rust-system-test/embedded_memory_behavior_test.rs.
//
// Upstream builds this file as the `embedded_memory_behavior_test` test
// target with `required-features = ["embedded"]`, and the file itself is
// `#![cfg(not(feature = "std"))]`: it only runs against the no_std library.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_EMBEDDED && !SEDSNET_FEATURE_STD

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// The no_std library delegates synchronization to the platform. This test is
// single-threaded, so no-op host shims are sufficient to execute that path.
// (Weak, so another test file of this executable may provide its own.)
extern "C" __attribute__((weak)) void telemetry_lock(void) {}
extern "C" __attribute__((weak)) void telemetry_unlock(void) {}

namespace sedsnet::embedded_memory_behavior_test {
namespace {

using config::OwnedDataTypeDefinition;
using config::OwnedEndpointDefinition;
using config::OwnedRuntimeSchemaSnapshot;
using router::Router;
using router::RouterConfig;

std::mutex TEST_LOCK;

std::unique_ptr<router::Clock> zero_clock() {
    return router::make_fn_clock([] { return uint64_t{0}; });
}

ArcFn<Result<void>(std::span<const uint8_t>)> discard_frames() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

TEST(SystemEmbeddedMemoryBehavior, EmbeddedRouterMergesRemoteSchemaIntoItsBoundedOverlay) {
    std::lock_guard<std::mutex> guard(TEST_LOCK);
    auto router = Router::new_with_clock(RouterConfig(), zero_clock());
    const auto side = router->add_side_packed("embedded-link", discard_frames());

    const DataEndpoint endpoint(28'001);
    const DataType data_type(28'002);
    OwnedRuntimeSchemaSnapshot snapshot;
    snapshot.endpoints.push_back(OwnedEndpointDefinition{endpoint, "DYNAMIC_REMOTE_ENDPOINT", "", false});
    snapshot.types.push_back(OwnedDataTypeDefinition{
        data_type, "DYNAMIC_REMOTE_VALUE", "",
        MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data), {endpoint}, ReliableMode::Ordered, 42,
        E2eEncryptionPolicy::PreferOff});
    auto packet = discovery::build_discovery_schema_from_owned_snapshot("REMOTE_NODE", 1, snapshot);
    ASSERT_TRUE(packet.is_ok());

    ASSERT_TRUE(router->rx_from_side(packet.value(), side).is_ok());

    ASSERT_TRUE(config::endpoint_definition(endpoint).has_value());
    EXPECT_EQ(config::endpoint_definition(endpoint)->name, "DYNAMIC_REMOTE_ENDPOINT");
    ASSERT_TRUE(config::data_type_definition(data_type).has_value());
    EXPECT_EQ(config::data_type_definition(data_type)->name, "DYNAMIC_REMOTE_VALUE");
}

TEST(SystemEmbeddedMemoryBehavior, EmbeddedRouterChargesOnlyTheRetainedSchemaDelta) {
    std::lock_guard<std::mutex> guard(TEST_LOCK);
    auto memory = config::RuntimeMemoryConfig::make(8 * 1024, 16, 512, 1.25);
    ASSERT_TRUE(memory.is_ok());
    auto cfg = RouterConfig().with_memory_config(memory.value());
    ASSERT_TRUE(cfg.is_ok());
    auto router = Router::new_with_clock(std::move(cfg).value(), zero_clock());
    const auto side = router->add_side_packed("embedded-link", discard_frames());

    auto known = config::export_schema();
    const DataEndpoint endpoint(28'011);
    const DataType data_type(28'012);
    std::vector<OwnedEndpointDefinition> endpoints = known.endpoints;
    std::vector<OwnedDataTypeDefinition> types = known.types;
    // These definitions repeat an ID already compiled into the test schema,
    // so their wire/decode storage must not be charged as retained overlay
    // RAM. Repetition makes the complete snapshot exceed the queue budget,
    // matching real boards with large overlapping schemas.
    ASSERT_FALSE(endpoints.empty());
    const OwnedEndpointDefinition known_endpoint = endpoints[0];
    for (int i = 0; i < 160; ++i) {
        // Duplicate wire rows are idempotent. A different name claiming this
        // same ID is an identity collision, not overlapping schema metadata.
        endpoints.push_back(known_endpoint);
    }
    endpoints.push_back(OwnedEndpointDefinition{endpoint, "REMOTE_DELTA_ENDPOINT", "", false});
    types.push_back(OwnedDataTypeDefinition{data_type, "REMOTE_DELTA_VALUE", "",
                                            MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                            {endpoint}, ReliableMode::Ordered, 16, E2eEncryptionPolicy::PreferOff});
    OwnedRuntimeSchemaSnapshot snapshot;
    snapshot.endpoints = std::move(endpoints);
    snapshot.types = std::move(types);
    auto packet = discovery::build_discovery_schema_from_owned_snapshot("REMOTE_NODE", 1, snapshot);
    ASSERT_TRUE(packet.is_ok());

    // The complete snapshot is intentionally larger than the free portion of
    // the embedded queue budget. Only its two unknown definitions consume new
    // runtime RAM and therefore must still merge successfully.
    auto decoded = discovery::decode_discovery_schema(packet.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_GT(config::owned_schema_byte_cost(decoded.value()),
              memory.value().max_queue_budget - config::schema_bytes_used());
    ASSERT_TRUE(router->rx_from_side(packet.value(), side).is_ok());

    ASSERT_TRUE(config::endpoint_definition(endpoint).has_value());
    EXPECT_EQ(config::endpoint_definition(endpoint)->name, "REMOTE_DELTA_ENDPOINT");
    ASSERT_TRUE(config::data_type_definition(data_type).has_value());
    EXPECT_EQ(config::data_type_definition(data_type)->name, "REMOTE_DELTA_VALUE");
}

TEST(SystemEmbeddedMemoryBehavior, EmbeddedRouterAdvertisesItsMergedSchema) {
    std::lock_guard<std::mutex> guard(TEST_LOCK);
    auto router = Router::new_with_clock(RouterConfig(), zero_clock());
    auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
    router->add_side_packed("embedded-link", [frames](std::span<const uint8_t> bytes) -> Result<void> {
        frames->emplace_back(bytes.begin(), bytes.end());
        return Ok();
    });

    ASSERT_TRUE(router->announce_discovery().is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    EXPECT_FALSE(frames->empty());
    bool any_schema = false;
    for (const auto& bytes : *frames) {
        auto packet = wire_format::unpack_packet(bytes);
        any_schema = any_schema || (packet.is_ok() && packet.value().data_type() == DataType::DISCOVERY_SCHEMA);
    }
    EXPECT_TRUE(any_schema);
}

TEST(SystemEmbeddedMemoryBehavior, EmbeddedSchemaBudgetFailureIsAtomic) {
    std::lock_guard<std::mutex> guard(TEST_LOCK);
    const DataEndpoint endpoint(28'101);
    const size_t before = config::schema_bytes_used();
    OwnedRuntimeSchemaSnapshot oversized;
    oversized.endpoints.push_back(OwnedEndpointDefinition{endpoint, std::string(1024, 'X'), "", false});

    EXPECT_TRUE(config::merge_owned_schema_snapshot_with_budget(oversized, before + 64).is_err());
    EXPECT_FALSE(config::endpoint_definition(endpoint).has_value());
    EXPECT_EQ(config::schema_bytes_used(), before);
}

TEST(SystemEmbeddedMemoryBehavior, IdenticalNewWireRowsPublishAndChargeEachIdentityOnce) {
    std::lock_guard<std::mutex> guard(TEST_LOCK);
    const OwnedEndpointDefinition endpoint{DataEndpoint(28'621), "IDEMPOTENT_NEW_ENDPOINT", "", false};
    const OwnedDataTypeDefinition ty{DataType(28'622),
                                     "IDEMPOTENT_NEW_VALUE",
                                     "",
                                     MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                     {endpoint.id},
                                     ReliableMode::None,
                                     4,
                                     E2eEncryptionPolicy::PreferOff};
    OwnedRuntimeSchemaSnapshot snapshot;
    snapshot.endpoints = {endpoint, endpoint};
    snapshot.types = {ty, ty};
    auto report = config::merge_owned_schema_snapshot_with_budget(snapshot, SIZE_MAX);
    ASSERT_TRUE(report.is_ok());
    EXPECT_EQ(report.value().endpoints_added, 1u);
    EXPECT_EQ(report.value().types_added, 1u);
    const size_t retained = config::schema_bytes_used();
    auto repeated = config::merge_owned_schema_snapshot_with_budget(snapshot, SIZE_MAX);
    ASSERT_TRUE(repeated.is_ok());
    EXPECT_EQ(repeated.value().endpoints_added, 0u);
    EXPECT_EQ(repeated.value().types_added, 0u);
    EXPECT_EQ(config::schema_bytes_used(), retained);
    OwnedEndpointDefinition conflicting = endpoint;
    conflicting.name = "DIFFERENT_REAL_CLAIM";
    OwnedRuntimeSchemaSnapshot conflict;
    conflict.endpoints = {endpoint, conflicting};
    EXPECT_TRUE(config::merge_owned_schema_snapshot_with_budget(conflict, SIZE_MAX).is_err());
    EXPECT_EQ(config::endpoint_definition(endpoint.id), std::optional<OwnedEndpointDefinition>(endpoint));
    EXPECT_EQ(config::schema_bytes_used(), retained);
}

}  // namespace
}  // namespace sedsnet::embedded_memory_behavior_test

#endif  // SEDSNET_FEATURE_EMBEDDED && !SEDSNET_FEATURE_STD
