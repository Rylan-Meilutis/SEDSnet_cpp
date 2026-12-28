// Port of upstream src/tests/router_tests/schema_sync_tests.rs: schema
// snapshot exchange, runtime registry budgets and conflict resolution.
#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "routing_schema_support.hpp"

namespace sedsnet::routing_test {
namespace {

using config::DataTypeDefinition;
using config::EndpointDefinition;
using config::OwnedDataTypeDefinition;
using config::OwnedEndpointDefinition;
using config::OwnedRuntimeSchemaSnapshot;
using config::RuntimeSchemaSnapshot;
using router::EndpointHandler;

[[maybe_unused]] std::span<const uint8_t> bytes_of(std::string_view text) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

#if SEDSNET_FEATURE_STD  // std-only APIs (owned merge / Router::make / file seeding / owned handler)
TEST(RoutingSchemaSync, DiscoverySchemaPacketRoundtripsAndMergesNewEntries) {
    static const DataEndpoint ENDPOINTS_230[1] = {DataEndpoint(230)};
    const EndpointDefinition endpoint{DataEndpoint(230), "SCHEMA_SYNC_EP_230", "", false};
    const DataTypeDefinition ty{DataType(3001),
                                "SCHEMA_SYNC_TYPE_3001",
                                "",
                                MessageElement::Static(2, MessageDataType::UInt16, MessageClass::Data),
                                std::span<const DataEndpoint>(ENDPOINTS_230),
                                ReliableMode::None,
                                17,
                                E2eEncryptionPolicy::PreferOn};
    RuntimeSchemaSnapshot snapshot{{endpoint}, {ty}};
    auto pkt = discovery::build_discovery_schema_from_snapshot("REMOTE", 10, snapshot);
    ASSERT_TRUE(pkt.is_ok());
    auto decoded = discovery::decode_discovery_schema(pkt.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value().types[0].e2e_encryption, E2eEncryptionPolicy::PreferOn);
    const config::SchemaMergeReport report = config::merge_owned_schema_snapshot(std::move(decoded).value());
    EXPECT_TRUE(report.changed() || DataType::try_from_u32(3001).has_value());
    EXPECT_EQ(message_meta(DataType(3001)).element, ty.element);
}
#endif

TEST(RoutingSchemaSync, DecodedSchemaIsOwnedUntilItFitsTheRegistryBudget) {
    OwnedEndpointDefinition endpoint{DataEndpoint(250), "SCHEMA_SYNC_BUDGET_EP_250", "", false};
    OwnedDataTypeDefinition ty;
    ty.id = DataType(4090);
    ty.name = std::string(config::MAX_QUEUE_BUDGET, 'X');
    ty.description = "";
    ty.element = MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data);
    ty.endpoints = {endpoint.id};
    ty.reliable = ReliableMode::None;
    ty.priority = 1;
    ty.e2e_encryption = E2eEncryptionPolicy::PreferOff;
    OwnedRuntimeSchemaSnapshot snapshot{{endpoint}, {ty}};
    EXPECT_GT(config::owned_schema_byte_cost(snapshot), config::MAX_QUEUE_BUDGET);

    auto err = config::merge_owned_schema_snapshot_with_budget(std::move(snapshot), config::MAX_QUEUE_BUDGET);
    ASSERT_TRUE(err.is_err());
    EXPECT_EQ(err.error().kind(), TelemetryError::Kind::PacketTooLarge);
    EXPECT_LE(config::schema_bytes_used(), config::MAX_QUEUE_BUDGET);
    EXPECT_FALSE(DataType::try_from_u32(4090).has_value());
}

#if SEDSNET_FEATURE_STD  // std-only APIs (owned merge / Router::make / file seeding / owned handler)
TEST(RoutingSchemaSync, SchemaRegistryCountsAgainstRouterSharedQueueBudget) {
    // Nextest runs this in a fresh process. Populate the runtime overlay
    // explicitly instead of relying on registrations from an earlier test.
    const size_t before = config::schema_bytes_used();
    auto endpoint = config::register_endpoint_with_description("SCHEMA_SHARED_QUEUE_BUDGET_SELF_CONTAINED",
                                                               "runtime queue accounting fixture", false);
    ASSERT_TRUE(endpoint.is_ok());
    const size_t schema_bytes = config::schema_bytes_used();
    EXPECT_GT(schema_bytes, before);
    {
        auto router = Router::make(RouterConfig{});
        // `debug_shared_queue_bytes_used` (cfg(test) upstream).
        const size_t used = router->state.lock()->shared_queue_bytes_used();
        EXPECT_GE(used, schema_bytes);
        EXPECT_LE(used, config::MAX_QUEUE_BUDGET);
    }
    auto removed = config::remove_endpoint(endpoint.value());
    ASSERT_TRUE(removed.is_ok());
    EXPECT_TRUE(removed.value());
}
#endif

TEST(RoutingSchemaSync, EndpointHandlerRegistrationCreatesMissingEndpoint) {
    const DataEndpoint endpoint(249);
    EXPECT_FALSE(config::endpoint_exists(endpoint));
    auto handler = EndpointHandler::new_packet_handler(endpoint, [](const Packet&) -> Result<void> { return Ok(); });
    (void)handler;
    EXPECT_TRUE(config::endpoint_exists(endpoint));
    EXPECT_EQ(endpoint.as_str().view(), "ENDPOINT_249");
}

TEST(RoutingSchemaSync, RuntimeSchemaAutoIdsAreSearchableExportedAndRemovable) {
    const std::string_view ep_name = "SCHEMA_AUTO_EP_UNIQUE_9000";
    const std::string_view ty_name = "SCHEMA_AUTO_TYPE_UNIQUE_9000";
    (void)config::remove_data_type_by_name(ty_name);
    (void)config::remove_endpoint_by_name(ep_name);

    EXPECT_FALSE(DataEndpoint::try_named("SCHEMA_AUTO_EP_MISSING_9000").has_value());
    EXPECT_FALSE(DataType::try_named("SCHEMA_AUTO_TYPE_MISSING_9000").has_value());

    auto endpoint_r = config::register_endpoint_with_description(ep_name, "auto id endpoint", false);
    ASSERT_TRUE(endpoint_r.is_ok());
    const DataEndpoint endpoint = endpoint_r.value();
    auto ty_r = config::register_data_type_with_description(
        ty_name, "auto id data type", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Warning),
        std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::Unordered, 42);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();

    EXPECT_EQ(DataEndpoint::try_named(ep_name), endpoint);
    EXPECT_EQ(DataType::try_named(ty_name), ty);

    auto endpoint_ref = config::endpoint_definition_by_name(ep_name);
    ASSERT_TRUE(endpoint_ref.has_value());
    EXPECT_EQ(endpoint_ref->id, endpoint);
    EXPECT_EQ(endpoint_ref->description, "auto id endpoint");

    auto ty_ref = config::data_type_definition_by_name(ty_name);
    ASSERT_TRUE(ty_ref.has_value());
    EXPECT_EQ(ty_ref->id, ty);
    EXPECT_EQ(ty_ref->description, "auto id data type");
    EXPECT_EQ(ty_ref->endpoints, std::vector<DataEndpoint>{endpoint});
    EXPECT_EQ(message_meta(ty).reliable, ReliableMode::Unordered);
    EXPECT_EQ(message_meta(ty).priority, 42);

    const OwnedRuntimeSchemaSnapshot snapshot = config::export_schema();
    bool found_ep = false;
    for (const auto& def : snapshot.endpoints) found_ep = found_ep || (def.id == endpoint && def.name == ep_name);
    EXPECT_TRUE(found_ep);
    bool found_ty = false;
    for (const auto& def : snapshot.types) found_ty = found_ty || (def.id == ty && def.name == ty_name);
    EXPECT_TRUE(found_ty);

    EXPECT_TRUE(config::remove_data_type_by_name(ty_name).value());
    EXPECT_TRUE(config::remove_endpoint_by_name(ep_name).value());
    EXPECT_FALSE(DataEndpoint::try_named(ep_name).has_value());
    EXPECT_FALSE(DataType::try_named(ty_name).has_value());
}

#if SEDSNET_FEATURE_STD  // std-only APIs (owned merge / Router::make / file seeding / owned handler)
TEST(RoutingSchemaSync, RuntimeJsonBytesAndFileSeedSchemaMetadata) {
    const std::string_view bytes_ep = "SCHEMA_JSON_BYTES_EP_9001";
    const std::string_view bytes_ty = "SCHEMA_JSON_BYTES_TYPE_9001";
    const std::string_view file_ep = "SCHEMA_JSON_FILE_EP_9002";
    const std::string_view file_ty = "SCHEMA_JSON_FILE_TYPE_9002";
    for (auto name : {bytes_ty, file_ty}) (void)config::remove_data_type_by_name(name);
    for (auto name : {bytes_ep, file_ep}) (void)config::remove_endpoint_by_name(name);

    const std::string_view bytes_json = R"({
                "endpoints": [
                    {
                        "rust": "SchemaJsonBytesEp9001",
                        "name": "SCHEMA_JSON_BYTES_EP_9001",
                        "description": "json bytes endpoint",
                        "broadcast_mode": "Never"
                    }
                ],
                "types": [
                    {
                        "rust": "SchemaJsonBytesType9001",
                        "name": "SCHEMA_JSON_BYTES_TYPE_9001",
                        "description": "json bytes type",
                        "priority": 77,
                        "reliable": "Ordered",
                        "class": "Data",
                        "element": { "kind": "Static", "data_type": "UInt8", "count": 4 },
                        "endpoints": ["SchemaJsonBytesEp9001"]
                    }
                ]
            })";
    ASSERT_TRUE(config::register_schema_json_bytes(bytes_of(bytes_json)).is_ok());

    auto ep = config::endpoint_definition_by_name(bytes_ep);
    ASSERT_TRUE(ep.has_value());
    EXPECT_EQ(ep->description, "json bytes endpoint");
    EXPECT_TRUE(ep->link_local_only);
    auto ty = config::data_type_definition_by_name(bytes_ty);
    ASSERT_TRUE(ty.has_value());
    EXPECT_EQ(ty->description, "json bytes type");
    EXPECT_EQ(ty->element, MessageElement::Static(4, MessageDataType::UInt8, MessageClass::Data));
    EXPECT_EQ(ty->reliable, ReliableMode::Ordered);
    EXPECT_EQ(ty->priority, 77);
    EXPECT_EQ(ty->endpoints, std::vector<DataEndpoint>{ep->id});

    const std::string_view file_json = R"({
                "endpoints": [
                    {
                        "rust": "SchemaJsonFileEp9002",
                        "name": "SCHEMA_JSON_FILE_EP_9002",
                        "doc": "json file endpoint",
                        "link_local_only": true
                    }
                ],
                "types": [
                    {
                        "rust": "SchemaJsonFileType9002",
                        "name": "SCHEMA_JSON_FILE_TYPE_9002",
                        "doc": "json file type",
                        "priority": 12,
                        "reliable": "Unordered",
                        "class": "Error",
                        "element": { "kind": "Dynamic", "data_type": "String" },
                        "endpoints": ["SchemaJsonFileEp9002"]
                    }
                ]
            })";
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                       ("sedsnet_runtime_schema_" + std::to_string(getpid()) + "_9002.json");
    {
        std::ofstream out(path, std::ios::binary);
        out << file_json;
    }
    ASSERT_TRUE(config::register_schema_json_file(path.string()).is_ok());
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    ep = config::endpoint_definition_by_name(file_ep);
    ASSERT_TRUE(ep.has_value());
    EXPECT_EQ(ep->description, "json file endpoint");
    EXPECT_TRUE(ep->link_local_only);
    ty = config::data_type_definition_by_name(file_ty);
    ASSERT_TRUE(ty.has_value());
    EXPECT_EQ(ty->description, "json file type");
    EXPECT_EQ(ty->element, MessageElement::Dynamic(MessageDataType::String, MessageClass::Error));
    EXPECT_EQ(ty->reliable, ReliableMode::Unordered);
    EXPECT_EQ(ty->priority, 12);
    EXPECT_EQ(ty->endpoints, std::vector<DataEndpoint>{ep->id});

    for (auto name : {bytes_ty, file_ty}) EXPECT_TRUE(config::remove_data_type_by_name(name).value());
    for (auto name : {bytes_ep, file_ep}) EXPECT_TRUE(config::remove_endpoint_by_name(name).value());
}
#endif

TEST(RoutingSchemaSync, EndpointRegistrationConflictsAndEndpointRemovalAreValidated) {
    const DataEndpoint endpoint(9003);
    const DataType ty(9003);
    const std::string_view ep_name = "SCHEMA_CONFLICT_EP_9003";
    const std::string_view ty_name = "SCHEMA_CONFLICT_TYPE_9003";
    (void)config::remove_data_type_by_name(ty_name);
    (void)config::remove_endpoint(endpoint);
    (void)config::remove_endpoint_by_name(ep_name);

    ASSERT_TRUE(config::register_endpoint_id_with_description(endpoint, ep_name, "first endpoint", false).is_ok());
    auto other_name =
        config::register_endpoint_id_with_description(endpoint, "SCHEMA_CONFLICT_EP_OTHER_9003", "first endpoint", false);
    ASSERT_TRUE(other_name.is_err());
    EXPECT_EQ(other_name.error(), TelemetryError::BadArg());
    auto other_id = config::register_endpoint_id_with_description(DataEndpoint(9004), ep_name, "first endpoint", false);
    ASSERT_TRUE(other_id.is_err());
    EXPECT_EQ(other_id.error(), TelemetryError::BadArg());

    ASSERT_TRUE(config::register_data_type_id_with_description(
                    ty, ty_name, "dependent type",
                    MessageElement::Static(1, MessageDataType::UInt16, MessageClass::Data),
                    std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 1)
                    .is_ok());
    EXPECT_TRUE(config::data_type_exists(ty));

    EXPECT_TRUE(config::remove_endpoint(endpoint).value());
    EXPECT_FALSE(config::endpoint_exists(endpoint));
    EXPECT_FALSE(config::data_type_exists(ty));
}

#if SEDSNET_FEATURE_STD  // std-only APIs (owned merge / Router::make / file seeding / owned handler)
TEST(RoutingSchemaSync, SchemaEntriesCanBeNamedDescribedUsedByHandlersAndRemoved) {
    const DataEndpoint endpoint(247);
    const DataType ty(4088);
    const std::string_view ep_name = "SCHEMA_LOOKUP_EP_247";
    const std::string_view ty_name = "SCHEMA_LOOKUP_TYPE_4088";
    (void)config::remove_data_type_by_name(ty_name);
    (void)config::remove_endpoint_by_name(ep_name);

    ASSERT_TRUE(
        config::register_endpoint_id_with_description(endpoint, ep_name, "lookup test endpoint", false).is_ok());
    ASSERT_TRUE(config::register_data_type_id_with_description(
                    ty, ty_name, "lookup test type",
                    MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data),
                    std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 9)
                    .is_ok());

    auto endpoint_ref = config::endpoint_definition_by_name(ep_name);
    ASSERT_TRUE(endpoint_ref.has_value());
    EXPECT_EQ(endpoint_ref->id, endpoint);
    EXPECT_EQ(endpoint_ref->description, "lookup test endpoint");
    auto handler = EndpointHandler::new_packet_handler_for(*endpoint_ref,
                                                           [](const Packet&) -> Result<void> { return Ok(); });
    (void)handler;

    auto ty_ref = config::data_type_definition_by_name(ty_name);
    ASSERT_TRUE(ty_ref.has_value());
    EXPECT_EQ(ty_ref->id, ty);
    EXPECT_EQ(ty_ref->description, "lookup test type");
    EXPECT_EQ(message_meta(ty).priority, 9);

    EXPECT_TRUE(config::remove_data_type_by_name(ty_name).value());
    EXPECT_FALSE(config::data_type_exists(ty));
    EXPECT_TRUE(config::remove_endpoint_by_name(ep_name).value());
    EXPECT_FALSE(config::endpoint_exists(endpoint));
}
#endif

TEST(RoutingSchemaSync, DataTypeRegistrationRejectsDifferentShapeForExistingId) {
    const DataEndpoint endpoint(248);
    auto handler = EndpointHandler::new_packet_handler(endpoint, [](const Packet&) -> Result<void> { return Ok(); });
    (void)handler;
    const DataType ty(4089);
    auto first = config::register_data_type_id(ty, "SCHEMA_SYNC_EXPLICIT_TYPE_4089",
                                               MessageElement::Static(1, MessageDataType::UInt16, MessageClass::Data),
                                               std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 3);
    EXPECT_TRUE(first.is_ok() || config::data_type_exists(ty));
    auto err = config::register_data_type_id(ty, "SCHEMA_SYNC_EXPLICIT_TYPE_4089",
                                             MessageElement::Static(2, MessageDataType::UInt16, MessageClass::Data),
                                             std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 3);
    ASSERT_TRUE(err.is_err());
    EXPECT_EQ(err.error(), TelemetryError::BadArg());
}

TEST(RoutingSchemaSync, ConflictingSchemaTypeLayoutResolvesDeterministically) {
    static const DataEndpoint ENDPOINTS_231[1] = {DataEndpoint(231)};
    const EndpointDefinition endpoint{DataEndpoint(231), "SCHEMA_SYNC_EP_231", "", false};
    const DataTypeDefinition a{DataType(3002),
                               "SCHEMA_SYNC_TYPE_3002",
                               "",
                               MessageElement::Static(1, MessageDataType::UInt16, MessageClass::Data),
                               std::span<const DataEndpoint>(ENDPOINTS_231),
                               ReliableMode::None,
                               1,
                               E2eEncryptionPolicy::PreferOff};
    DataTypeDefinition b = a;
    b.element = MessageElement::Static(2, MessageDataType::UInt16, MessageClass::Data);

    (void)config::merge_schema_snapshot(RuntimeSchemaSnapshot{{endpoint}, {a}});
    (void)config::merge_schema_snapshot(RuntimeSchemaSnapshot{{endpoint}, {b}});
    const MessageElement first = message_meta(DataType(3002)).element;
    (void)config::merge_schema_snapshot(RuntimeSchemaSnapshot{{endpoint}, {a}});
    const MessageElement second = message_meta(DataType(3002)).element;
    EXPECT_EQ(first, second);
    bool found = false;
    for (const auto& def : config::export_schema().types) {
        found = found || (def.id == DataType(3002) && (def.element == a.element || def.element == b.element));
    }
    EXPECT_TRUE(found);
}

TEST(RoutingSchemaSync, InlineWireShapeKeepsOldPayloadDecodableAfterLayoutChange) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    std::optional<DataType> free_ty;
    for (uint32_t id = 13; id <= MAX_VALUE_DATA_TYPE; ++id) {
        if (!config::data_type_exists(DataType(id))) {
            free_ty = DataType(id);
            break;
        }
    }
    ASSERT_TRUE(free_ty.has_value()) << "free runtime data type id";
    const DataType ty = *free_ty;
    const std::string_view ty_name = "SCHEMA_WIRE_TYPE_4090";
    (void)config::remove_data_type_by_name(ty_name);
    ASSERT_TRUE(config::register_data_type_id_with_description(
                    ty, ty_name, "wire shape type v1",
                    MessageElement::Static(1, MessageDataType::UInt16, MessageClass::Data),
                    std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 1)
                    .is_ok());

    auto pkt = Packet::make(ty, std::span<const DataEndpoint>(&endpoint, 1), "SRC", 0, arc_bytes({7, 0}));
    ASSERT_TRUE(pkt.is_ok());
    auto wire = wire_format::pack_packet_with_wire_contract(pkt.value(), std::nullopt, message_meta(ty).element, {});
    ASSERT_TRUE(wire.is_ok());

    EXPECT_TRUE(config::remove_data_type_by_name(ty_name).value());
    ASSERT_TRUE(config::register_data_type_id_with_description(
                    ty, ty_name, "wire shape type v2",
                    MessageElement::Static(2, MessageDataType::UInt16, MessageClass::Data),
                    std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 1)
                    .is_ok());

    auto decoded = wire_format::unpack_packet(wire.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_TRUE(decoded.value().validate().is_ok());
    auto values = decoded.value().data_as_u16();
    ASSERT_TRUE(values.is_ok());
    EXPECT_EQ(values.value(), std::vector<uint16_t>{7});
}

TEST(RoutingSchemaSync, ConflictingSchemaEndpointIdentityIsRejectedWithoutReplacingLocal) {
    const EndpointDefinition a{DataEndpoint(9005), "SCHEMA_SYNC_EP_9005_A", "a", false};
    (void)config::merge_schema_snapshot(RuntimeSchemaSnapshot{{a}, {}});
    auto before = config::endpoint_definition_by_name(a.name);
    ASSERT_TRUE(before.has_value());
    OwnedRuntimeSchemaSnapshot conflict{{OwnedEndpointDefinition{a.id, "SCHEMA_SYNC_EP_9005_B", "b", true}}, {}};
    auto err = config::merge_owned_schema_snapshot_with_budget(std::move(conflict), SIZE_MAX);
    ASSERT_TRUE(err.is_err());
    EXPECT_EQ(err.error(), TelemetryError::BadArg());
    EXPECT_EQ(config::endpoint_definition_by_name(a.name), before);
    EXPECT_FALSE(config::endpoint_definition_by_name("SCHEMA_SYNC_EP_9005_B").has_value());
}

}  // namespace
}  // namespace sedsnet::routing_test
