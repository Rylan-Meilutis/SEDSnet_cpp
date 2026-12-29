// Port of upstream tests/embedded_schema_identity.rs.
//
// Upstream gates the file on `all(not(feature = "std"), feature = "serde")`.
// The C++ library always has the JSON schema parser (there is no separate
// serde switch), so the gate is the embedded build alone. The no-op
// telemetry_lock/telemetry_unlock hooks upstream defines here are in
// telemetry_lock_hooks.cpp, shared by the whole integration executable.
#include <gtest/gtest.h>

#include "config.hpp"

#if !SEDSNET_FEATURE_STD

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace embedded_schema_identity {

using namespace sedsnet;

static std::vector<uint8_t> telemetry_config_test_json() {
    // include_bytes!("../telemetry_config.test.json")
    std::ifstream in(std::string(SEDSNET_SOURCE_DIR) + "/telemetry_config.test.json", std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

TEST(EmbeddedSchemaIdentity, CompiledCatalogAndRuntimeParserPreserveExplicitApplicationIds) {
    // build.py supplies the explicit-ID test catalog to the flash generator.
    // The C++ build compiles a flash catalog only when one is configured
    // (src/config/embedded_register.cpp); without it there is nothing to
    // check here.
    if (!DataEndpoint::try_named("RADIO").has_value()) {
        GTEST_SKIP() << "the library was built without the explicit-ID test catalog in flash";
    }
    EXPECT_EQ(DataEndpoint::named("RADIO"), DataEndpoint(101));
    EXPECT_EQ(DataType::named("GPS_DATA"), DataType(100));
    EXPECT_NE(DataEndpoint::identity("RADIO"), DataEndpoint(101));
    EXPECT_NE(DataType::identity("GPS_DATA"), DataType(100));
    const auto json = telemetry_config_test_json();
    ASSERT_FALSE(json.empty());
    auto snapshot = config::schema_snapshot_from_json_bytes(json);
    ASSERT_TRUE(snapshot.is_ok());
    for (const auto& endpoint : snapshot.value().endpoints) {
        EXPECT_EQ(DataEndpoint::named(endpoint.name), endpoint.id);
    }
    for (const auto& ty : snapshot.value().types) {
        EXPECT_EQ(DataType::named(ty.name), ty.id);
    }
    constexpr std::string_view arbitrary_json =
        R"({"endpoints":[{"name":"ANY_DESTINATION","id":100}],"types":[{"name":"ANY_READING","id":101,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":["ANY_DESTINATION"],"reliable":"Off"}]})";
    auto arbitrary = config::schema_snapshot_from_json_str(arbitrary_json);
    ASSERT_TRUE(arbitrary.is_ok());
    EXPECT_EQ(arbitrary.value().endpoints[0].id, DataEndpoint(100));
    EXPECT_EQ(arbitrary.value().types[0].id, DataType(101));
    EXPECT_EQ(arbitrary.value().types[0].endpoints, std::vector<DataEndpoint>{DataEndpoint(100)});
}

TEST(EmbeddedSchemaIdentity, EmbeddedRegistrationAndMergeRejectReservedIdsWithoutPartialMutation) {
    const size_t before = config::schema_bytes_used();
    EXPECT_TRUE(config::register_endpoint_id(DataEndpoint(200), "APP_DESTINATION", false).is_err());
    EXPECT_TRUE(config::register_data_type_id(DataType(1), "APP_READING",
                                              MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), {},
                                              ReliableMode::None, 0)
                    .is_err());
    config::OwnedRuntimeSchemaSnapshot snapshot;
    snapshot.endpoints.push_back(config::OwnedEndpointDefinition{DataEndpoint(645'321), "SHOULD_NOT_REGISTER", "", false});
    config::OwnedDataTypeDefinition forged;
    forged.id = DataType(1);
    forged.name = "FORGED_PROTOCOL";
    forged.description = "";
    forged.element = MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data);
    forged.endpoints = {};
    forged.reliable = ReliableMode::None;
    forged.priority = 0;
    forged.e2e_encryption = E2eEncryptionPolicy::PreferOff;
    snapshot.types.push_back(forged);
    EXPECT_TRUE(config::merge_owned_schema_snapshot_with_budget(snapshot, SIZE_MAX).is_err());
    EXPECT_FALSE(DataEndpoint::try_named("SHOULD_NOT_REGISTER").has_value());
    EXPECT_EQ(before, config::schema_bytes_used());
}

}  // namespace embedded_schema_identity

#endif  // !SEDSNET_FEATURE_STD
