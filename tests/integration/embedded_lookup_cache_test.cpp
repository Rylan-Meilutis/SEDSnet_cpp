// Port of upstream tests/embedded_lookup_cache.rs (`#![cfg(not(feature = "std"))]`).
#include <gtest/gtest.h>

#if !SEDSNET_FEATURE_STD

#include <cstdint>

#include "config.hpp"
#include "integration_isolation.hpp"
#include "message_meta.hpp"

namespace {

using namespace sedsnet;

TEST(EmbeddedLookupCache, CompiledLookupWarmupDoesNotHideOverlayMetadataUpdates) {
    if (!DataType::try_named("GPS_DATA").has_value()) {
        // Upstream's no_std build compiles telemetry_config.test.json into the
        // flash catalog; this build has no generated catalog
        // (SEDSNET_EMBEDDED_SCHEMA_HEADER unset), so the compiled entries the
        // test inspects do not exist.
        GTEST_SKIP() << "no generated flash schema catalog in this build";
    }
    // Upstream's test file is its own process: start from the untouched
    // compiled catalog.
    integration_test::run_isolated([] {
        DataType id = DataType::named("GPS_DATA");
        auto original = config::data_type_definition(id);
        ASSERT_TRUE(original.has_value());
        for (int i = 0; i < 100; ++i) {
            ASSERT_EQ(config::data_type_definition(id), original);
            ASSERT_TRUE(config::data_type_exists(id));
            // Warm other compiled definitions, including direct-mapped slot collisions.
            for (const auto& definition : config::export_schema().types) {
                ASSERT_TRUE(config::data_type_exists(definition.id));
            }
        }
        auto changed = *original;
        changed.priority = static_cast<uint8_t>(original->priority + 1);
        changed.description += " learned overlay";
        config::OwnedRuntimeSchemaSnapshot update;
        update.types.push_back(changed);
        auto report = config::merge_owned_schema_snapshot_with_budget(update, SIZE_MAX);
        ASSERT_TRUE(report.is_ok());
        EXPECT_EQ(report.value().types_replaced, 1u);
        auto merged = config::data_type_definition(id);
        ASSERT_TRUE(merged.has_value());
        EXPECT_EQ(merged->priority, changed.priority);
        for (int i = 0; i < 100; ++i) {
            ASSERT_EQ(config::data_type_definition(id), merged);
            ASSERT_EQ(message_priority(id), changed.priority);
            ASSERT_TRUE(config::data_type_exists(id));
        }
    });
}

}  // namespace

#endif  // !SEDSNET_FEATURE_STD
