// Port of upstream tests/embedded_dynamic_schema.rs (`#![cfg(not(feature = "std"))]`).
#include <gtest/gtest.h>

#if !SEDSNET_FEATURE_STD

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "integration_isolation.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::config;
using packet::Packet;

TEST(EmbeddedDynamicSchema, ExistingFirmwareLearnsSchemaAdditionsFromRouterAndRelay) {
    if (!DataType::try_named("GPS_DATA").has_value()) {
        // Upstream's no_std build compiles telemetry_config.test.json into the
        // flash catalog; this build has no generated catalog
        // (SEDSNET_EMBEDDED_SCHEMA_HEADER unset), so the compiled entries the
        // test inspects do not exist.
        GTEST_SKIP() << "no generated flash schema catalog in this build";
    }
    // Upstream's test file is its own process: start from the untouched
    // compiled catalog (no runtime schema RAM in use).
    integration_test::run_isolated([] {
        ASSERT_EQ(schema_bytes_used(), 0u);
        const auto compiled = export_schema();
        auto router = router::Router::new_with_clock(router::RouterConfig::make({}),
                                                     router::make_fn_clock([]() -> uint64_t { return 0; }));
        auto side = router->add_side_packet("dynamic-schema", [](const Packet&) -> Result<void> { return Ok(); });
        relay::Relay relay(router::make_fn_clock([]() -> uint64_t { return 0; }));
        auto relay_side = relay.add_side_packet("dynamic-schema", [](const Packet&) -> Result<void> { return Ok(); });

        // Sender schemas grow while both forwarding instances and their firmware
        // remain unchanged. None of these IDs/names exist in generated tables.
        const char* names[] = {"FUTURE_ANALOG_A", "FUTURE_ANALOG_B"};
        for (uint32_t index = 0; index < 2; ++index) {
            const char* name = names[index];
            DataEndpoint ep(9000 + index);
            DataType ty(9000 + index);
            OwnedRuntimeSchemaSnapshot snapshot;
            snapshot.endpoints.push_back(
                OwnedEndpointDefinition{ep, "FUTURE_DEST_" + std::to_string(index), std::string(), false});
            OwnedDataTypeDefinition type_def;
            type_def.id = ty;
            type_def.name = name;
            type_def.description = std::string();
            type_def.element = MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data);
            type_def.endpoints = {ep};
            type_def.reliable = ReliableMode::None;
            type_def.priority = 10;
            type_def.e2e_encryption = E2eEncryptionPolicy::PreferOff;
            snapshot.types.push_back(type_def);
            ASSERT_FALSE(data_type_exists(ty));
            auto packet = discovery::build_discovery_schema_from_owned_snapshot("future-board", index, snapshot);
            ASSERT_TRUE(packet.is_ok());
            if (index == 0) {
                ASSERT_TRUE(router->rx_from_side(packet.value(), side).is_ok());
            } else {
                ASSERT_TRUE(relay.rx_from_side(relay_side, packet.value()).is_ok());
                ASSERT_TRUE(relay.process_rx_queue().is_ok());
            }
            EXPECT_EQ(data_type_definition(ty), std::optional<OwnedDataTypeDefinition>(snapshot.types[0]));
            EXPECT_EQ(endpoint_definition(ep), std::optional<OwnedEndpointDefinition>(snapshot.endpoints[0]));
            EXPECT_EQ(DataType::try_named(name), std::optional<DataType>(ty));
            size_t retained = schema_bytes_used();
            EXPECT_TRUE(retained > 0 && retained < 8192) << retained;
            // Repeated advertisements do not consume more retained memory.
            auto report = merge_owned_schema_snapshot_with_budget(snapshot, retained);
            ASSERT_TRUE(report.is_ok());
            EXPECT_FALSE(report.value().changed());
            EXPECT_EQ(schema_bytes_used(), retained);
            auto rejected = snapshot;
            rejected.endpoints[0].id = DataEndpoint(9100 + index);
            rejected.endpoints[0].name += "_REJECTED";
            EXPECT_TRUE(merge_owned_schema_snapshot_with_budget(rejected, retained).is_err());
            EXPECT_FALSE(endpoint_exists(DataEndpoint(9100 + index)));
            EXPECT_EQ(schema_bytes_used(), retained);
        }
        // Learned fields are advertised onward, together with the original schema.
        auto advertised_packet = discovery::build_discovery_schema("GB", 10);
        ASSERT_TRUE(advertised_packet.is_ok());
        auto advertised = discovery::decode_discovery_schema(advertised_packet.value());
        ASSERT_TRUE(advertised.is_ok());
        for (const auto& original : compiled.types) {
            EXPECT_NE(std::find(advertised.value().types.begin(), advertised.value().types.end(), original),
                      advertised.value().types.end())
                << original.name;
        }
        for (const char* name : names) {
            EXPECT_TRUE(std::any_of(advertised.value().types.begin(), advertised.value().types.end(),
                                    [&](const auto& def) { return def.name == name; }))
                << name;
        }
        // A conflict winner must hide every old flash alias, in both ID and
        // name-based APIs. Export and packet lookup must describe one catalog.
        auto endpoint_it = std::find_if(compiled.endpoints.begin(), compiled.endpoints.end(),
                                        [](const auto& def) { return def.id.value > 202; });
        ASSERT_NE(endpoint_it, compiled.endpoints.end());
        const OwnedEndpointDefinition original_endpoint = *endpoint_it;
        bool replaced = false;
        for (int index = 0; index < 64; ++index) {
            OwnedEndpointDefinition incoming = original_endpoint;
            incoming.name = "COMPILED_ENDPOINT_REPLACEMENT_" + std::to_string(index);
            OwnedRuntimeSchemaSnapshot update;
            update.endpoints.push_back(incoming);
            ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(update, 8192).is_ok());
            if (endpoint_definition(original_endpoint.id).value().name == incoming.name) {
                EXPECT_EQ(DataEndpoint::try_named(original_endpoint.name), std::nullopt);
                EXPECT_EQ(endpoint_definition_by_name(original_endpoint.name), std::nullopt);
                EXPECT_EQ(DataEndpoint::try_named(incoming.name), std::optional<DataEndpoint>(original_endpoint.id));
                replaced = true;
                break;
            }
        }
        EXPECT_TRUE(replaced) << "fixture must exercise a learned conflict winner";
        const auto types_now = export_schema().types;
        auto type_it =
            std::find_if(types_now.begin(), types_now.end(), [](const auto& def) { return def.id.value > 18; });
        ASSERT_NE(type_it, types_now.end());
        const OwnedDataTypeDefinition original_type = *type_it;
        replaced = false;
        for (int index = 0; index < 64; ++index) {
            OwnedDataTypeDefinition incoming = original_type;
            incoming.name = "COMPILED_TYPE_REPLACEMENT_" + std::to_string(index);
            OwnedRuntimeSchemaSnapshot update;
            update.types.push_back(incoming);
            ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(update, 8192).is_ok());
            if (data_type_definition(original_type.id).value().name == incoming.name) {
                EXPECT_EQ(DataType::try_named(original_type.name), std::nullopt);
                EXPECT_EQ(data_type_definition_by_name(original_type.name), std::nullopt);
                EXPECT_EQ(DataType::try_named(incoming.name), std::optional<DataType>(original_type.id));
                replaced = true;
                break;
            }
        }
        EXPECT_TRUE(replaced) << "fixture must exercise a learned type conflict winner";
    });
}

}  // namespace

#endif  // !SEDSNET_FEATURE_STD
