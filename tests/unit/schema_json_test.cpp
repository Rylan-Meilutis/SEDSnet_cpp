// Port of the JSON schema integration tests: tests/schema_reliability.rs,
// the runtime half of tests/schema_macro_identity.rs and the runtime-parser
// half of tests/embedded_schema_identity.rs.
#include <gtest/gtest.h>

#include <string>
#include <utility>

#include "config.hpp"
#include "test_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::config;

// ---- tests/schema_reliability.rs ---------------------------------------------

/// `schema(mode)` with an optional extra `reliable_mode` field; `mode`
/// empty = no `reliable` field at all.
std::string reliability_schema(const std::string& mode, const std::string& reliable_mode = "") {
    std::string ty = R"({"name":"SINGLE_RELIABILITY_VALUE","class":"Data","element":{"kind":"Static","data_type":"Float32","count":1},"endpoints":["SingleReliabilityEp"])";
    if (!mode.empty()) ty += R"(,"reliable":)" + mode;
    if (!reliable_mode.empty()) ty += R"(,"reliable_mode":)" + reliable_mode;
    ty += "}";
    return R"({"endpoints":[{"rust":"SingleReliabilityEp","name":"SINGLE_RELIABILITY_EP"}],"types":[)" + ty + "]}";
}

TEST(SchemaReliability, SingleReliabilityEnumParsesAllThreeValues) {
    // Upstream also checks `serde_json::to_value(expected) == name` (the
    // serde names Off/Ordered/Unordered); the C++ port has no serializer
    // for ReliableMode.
    for (auto [name, expected] : {std::pair<const char*, ReliableMode>{"Off", ReliableMode::None},
                                  {"Ordered", ReliableMode::Ordered},
                                  {"Unordered", ReliableMode::Unordered}}) {
        auto snapshot = schema_snapshot_from_json_str(reliability_schema(std::string("\"") + name + "\""));
        ASSERT_TRUE(snapshot.is_ok()) << name;
        EXPECT_EQ(snapshot.value().types[0].reliable, expected);
    }
}

TEST(SchemaReliability, LegacyBooleanModePairsAndInvalidModesAreRejected) {
    for (const char* value : {"true", "false", "0", "null", "\"None\"", "\"off\""}) {
        EXPECT_TRUE(schema_snapshot_from_json_str(reliability_schema(value, "\"Ordered\"")).is_err()) << value;
    }
    EXPECT_TRUE(schema_snapshot_from_json_str(reliability_schema("\"Off\"", "\"Unordered\"")).is_err());
    EXPECT_TRUE(schema_snapshot_from_json_str(reliability_schema("", "\"Unordered\"")).is_err());
    // Not upstream: without the denied legacy field the same values are
    // still rejected (except none of them is a ReliableMode).
    for (const char* value : {"true", "false", "0", "null", "\"None\"", "\"off\""}) {
        EXPECT_TRUE(schema_snapshot_from_json_str(reliability_schema(value)).is_err()) << value;
    }
}

// ---- tests/schema_macro_identity.rs (runtime half) ---------------------------
// The upstream test compares `define_telemetry_schema!` output with the
// runtime snapshot; the C++ port has no schema macro, so only the runtime
// identities it checks are ported.

TEST(SchemaMacroIdentity, RuntimeSnapshotAndGenericHashes) {
    auto snapshot = schema_snapshot_from_json_str(test::read_file(test::data_path("generic-identity.json")));
    ASSERT_TRUE(snapshot.is_ok());
    const auto& s = snapshot.value();
    ASSERT_EQ(s.endpoints.size(), 2u);
    ASSERT_EQ(s.types.size(), 2u);
    EXPECT_EQ(s.endpoints[0].id, DataEndpoint(100));
    EXPECT_EQ(s.endpoints[1].id, DataEndpoint::identity("RADIO"));
    EXPECT_EQ(s.types[0].id, DataType(101));
    EXPECT_EQ(s.types[1].id, DataType::identity("HEARTBEAT"));
    EXPECT_EQ(s.types[0].endpoints, std::vector<DataEndpoint>{DataEndpoint(100)});
    EXPECT_EQ(s.types[1].endpoints, std::vector<DataEndpoint>{DataEndpoint::identity("RADIO")});
    EXPECT_EQ(s.types[1].element, MessageElement::Static(0, MessageDataType::NoData, MessageClass::Data));
    EXPECT_EQ(DataEndpoint::TIME_SYNC.value, 200u);
    EXPECT_EQ(DataEndpoint::DISCOVERY.value, 201u);
    EXPECT_EQ(DataEndpoint::TELEMETRY_ERROR.value, 202u);
    EXPECT_EQ(DataType::RELIABLE_ACK.value, 1u);
    EXPECT_EQ(DataType::DISCOVERY_TOPOLOGY.value, 9u);
    for (DataType ty : {DataType::TELEMETRY_ERROR, DataType::RELIABLE_ACK, DataType::RELIABLE_PARTIAL_ACK,
                        DataType::RELIABLE_PACKET_REQUEST, DataType::TIME_SYNC_ANNOUNCE, DataType::TIME_SYNC_REQUEST,
                        DataType::TIME_SYNC_RESPONSE, DataType::DISCOVERY_ANNOUNCE,
                        DataType::DISCOVERY_TIMESYNC_SOURCES, DataType::DISCOVERY_TOPOLOGY}) {
        MessageMeta generated = get_message_meta(ty);
        EXPECT_TRUE(generated.name_ref().starts_with("SEDSNET_"));
        auto runtime = data_type_definition(ty);
        ASSERT_TRUE(runtime.has_value());
        EXPECT_EQ(generated.name_ref(), runtime->name);
        EXPECT_EQ(generated.priority, runtime->priority);
        EXPECT_EQ(generated.reliable, runtime->reliable);
        EXPECT_EQ(generated.element, runtime->element);
        EXPECT_TRUE(std::equal(generated.endpoints_ref().begin(), generated.endpoints_ref().end(),
                               runtime->endpoints.begin(), runtime->endpoints.end()));
        EXPECT_EQ(DataType::identity(runtime->name), ty);
    }
}

// ---- tests/embedded_schema_identity.rs ---------------------------------------
// The compiled-catalog half (RADIO = 101 and GPS_DATA = 100 in flash) needs
// the generated embedded catalog, which the C++ build does not have yet
// (src/config/embedded_register.cpp). The runtime-parser half applies to
// both builds.

TEST(EmbeddedSchemaIdentity, RuntimeParserPreservesExplicitApplicationIds) {
    auto arbitrary = schema_snapshot_from_json_str(
        R"({"endpoints":[{"name":"ANY_DESTINATION","id":100}],"types":[{"name":"ANY_READING","id":101,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":["ANY_DESTINATION"],"reliable":"Off"}]})");
    ASSERT_TRUE(arbitrary.is_ok());
    EXPECT_EQ(arbitrary.value().endpoints[0].id, DataEndpoint(100));
    EXPECT_EQ(arbitrary.value().types[0].id, DataType(101));
    EXPECT_EQ(arbitrary.value().types[0].endpoints, std::vector<DataEndpoint>{DataEndpoint(100)});
    EXPECT_NE(DataEndpoint::identity("RADIO"), DataEndpoint(101));
    EXPECT_NE(DataType::identity("GPS_DATA"), DataType(100));
    auto test_schema = schema_snapshot_from_json_str(test::read_file(test::root_path("telemetry_config.test.json")));
    ASSERT_TRUE(test_schema.is_ok());
    EXPECT_FALSE(test_schema.value().endpoints.empty());
}

TEST(EmbeddedSchemaIdentity, RegistrationAndMergeRejectReservedIdsWithoutPartialMutation) {
    (void)export_schema();  // hosted: an uninitialized registry reports 0 bytes
    size_t before = schema_bytes_used();
    EXPECT_TRUE(register_endpoint_id(DataEndpoint(200), "APP_DESTINATION", false).is_err());
    EXPECT_TRUE(register_data_type_id(DataType(1), "APP_READING",
                                      MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), {},
                                      ReliableMode::None, 0)
                    .is_err());
    OwnedRuntimeSchemaSnapshot snapshot;
    snapshot.endpoints.push_back(OwnedEndpointDefinition{DataEndpoint(645321), "SHOULD_NOT_REGISTER", "", false});
    OwnedDataTypeDefinition forged;
    forged.id = DataType(1);
    forged.name = "FORGED_PROTOCOL";
    forged.element = MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data);
    forged.reliable = ReliableMode::None;
    snapshot.types.push_back(forged);
    EXPECT_TRUE(merge_owned_schema_snapshot_with_budget(snapshot, SIZE_MAX).is_err());
    EXPECT_FALSE(DataEndpoint::try_named("SHOULD_NOT_REGISTER").has_value());
    EXPECT_EQ(before, schema_bytes_used());
}

}  // namespace
