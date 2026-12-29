// Port of the hosted registry unit tests:
// src/config/generic_schema_identity_tests.rs and
// src/config/memory_regression_tests.rs (both `cfg(all(test, feature = "std"))`).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <tuple>

#include "config.hpp"
#include "config/registry.hpp"
#include "config/shared.hpp"
#include "test_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::config;

std::span<const uint8_t> as_bytes(std::string_view s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

Registry protocol_registry() {
    Registry registry = Registry::make();
    std::erase_if(registry.endpoints, [](const auto& e) { return !shared::is_internal_endpoint(e.first); });
    std::erase_if(registry.types, [](const auto& t) { return !shared::is_internal_data_type(t.first); });
    return registry;
}

// ---- generic_schema_identity_tests.rs ----------------------------------------

// Not ported: macro_resolver_is_generated_from_the_same_authority -- it
// compares the sedsnet_macros proc-macro mirror of schema_identity.rs with
// the original; the C++ port has a single copy (src/schema_identity.hpp), so
// there is nothing to compare.

TEST(GenericSchemaIdentity, ArbitraryNamesCanPreserveExplicitLegacyIdsInAllJsonLoaders) {
    std::string_view bytes =
        R"({"endpoints":[{"rust":"Destination","name":"CUSTOM_DESTINATION","id":100}],"types":[{"name":"CUSTOM_SAMPLE","id":101,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":["CUSTOM_DESTINATION"],"reliable":"Off"}]})";
    auto snapshot = schema_snapshot_from_json_bytes(as_bytes(bytes));
    ASSERT_TRUE(snapshot.is_ok());
    EXPECT_EQ(snapshot.value().endpoints[0].id, DataEndpoint(100));
    EXPECT_EQ(snapshot.value().types[0].id, DataType(101));
    EXPECT_EQ(snapshot.value().types[0].endpoints, std::vector<DataEndpoint>{DataEndpoint(100)});
    Registry registry = protocol_registry();
    ASSERT_TRUE(register_schema_json_reader_into(registry, as_bytes(bytes), false, SIZE_MAX).is_ok());
    auto it = std::find_if(registry.types.begin(), registry.types.end(),
                           [](const auto& t) { return t.first.value == 101; });
    ASSERT_NE(it, registry.types.end());
    ASSERT_EQ(it->second.endpoints_ref().size(), 1u);
    EXPECT_EQ(it->second.endpoints_ref()[0], DataEndpoint(100));
}

TEST(GenericSchemaIdentity, ProtocolMetadataCannotBeOverriddenByRemoteSchema) {
    Registry registry = protocol_registry();
    auto t = std::find_if(registry.types.begin(), registry.types.end(),
                          [](const auto& e) { return e.first == DataType::RELIABLE_ACK; });
    ASSERT_NE(t, registry.types.end());
    const MessageMeta& meta = t->second;
    OwnedDataTypeDefinition original;
    original.id = DataType::RELIABLE_ACK;
    original.name = meta.name.to_string();
    original.description = meta.description.to_string();
    original.element = meta.element;
    original.endpoints.assign(meta.endpoints_ref().begin(), meta.endpoints_ref().end());
    original.reliable = meta.reliable;
    original.priority = meta.priority;
    original.e2e_encryption = meta.e2e_encryption;
    auto incoming = original;
    incoming.priority = 0;
    incoming.reliable = ReliableMode::Ordered;
    EXPECT_EQ(shared::merge_type_metadata(original, incoming), original);

    auto e = std::find_if(registry.endpoints.begin(), registry.endpoints.end(),
                          [](const auto& x) { return x.first == DataEndpoint::DISCOVERY; });
    ASSERT_NE(e, registry.endpoints.end());
    OwnedEndpointDefinition ep_original{DataEndpoint::DISCOVERY, e->second.name.to_string(),
                                        e->second.description.to_string(), false};
    auto ep_incoming = ep_original;
    ep_incoming.link_local_only = true;
    EXPECT_EQ(shared::merge_endpoint_metadata(ep_original, ep_incoming), ep_original);
}

TEST(GenericSchemaIdentity, ConfiguredDuplicateRowsAreRejectedEvenWhenIdentical) {
    std::string_view bytes =
        R"({"endpoints":[{"name":"REPEATED_CONFIG_DESTINATION","id":50},{"name":"REPEATED_CONFIG_DESTINATION","id":50}],"types":[]})";
    EXPECT_TRUE(schema_snapshot_from_json_bytes(as_bytes(bytes)).is_err());
    Registry registry = protocol_registry();
    size_t before = registry.schema_byte_cost();
    EXPECT_TRUE(register_schema_json_reader_into(registry, as_bytes(bytes), false, SIZE_MAX).is_err());
    EXPECT_EQ(registry.schema_byte_cost(), before);
}

TEST(GenericSchemaIdentity, ExplicitCollisionAndReservedIdFailAtomically) {
    for (const char* id : {"0", "1", "18", "101"}) {
        std::string bytes =
            std::string(
                R"({"endpoints":[{"name":"NEW_GENERIC_DESTINATION","id":100}],"types":[{"name":"FIRST_APPLICATION","id":101,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":[],"reliable":"Off"},{"name":"SECOND_APPLICATION","id":)") +
            id + R"(,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":[],"reliable":"Off"}]})";
        SCOPED_TRACE(id);
        EXPECT_TRUE(schema_snapshot_from_json_str(bytes).is_err());
        Registry registry = protocol_registry();
        auto state = [&] {
            return std::make_tuple(registry.schema_byte_cost(), registry.endpoints.size(), registry.types.size(),
                                   registry.next_endpoint_id, registry.next_type_id);
        };
        auto before = state();
        EXPECT_TRUE(register_schema_json_reader_into(registry, as_bytes(bytes), false, SIZE_MAX).is_err());
        EXPECT_EQ(before, state());
    }
}

// ---- memory_regression_tests.rs ------------------------------------------------

TEST(SchemaMemoryRegression, RuntimeSchemaStorageIsOwnedAndReclaimable) {
    // Upstream also checks `Arc::strong_count(&name) == 2` for the retained
    // name; SharedStr exposes no reference count, so only the reclaim half
    // is observable here.
    Registry reg = Registry::make();
    size_t baseline_cost = reg.schema_byte_cost();
    size_t baseline_count = reg.endpoints.size();
    for (uint32_t index = 0; index < 256; ++index) {
        DataEndpoint id(50000 + index);
        ASSERT_TRUE(reg.register_owned_endpoint(OwnedEndpointDefinition{
                           id, "MEMORY_RECLAIM_ENDPOINT_" + std::to_string(index), std::string(1024, 'x'), false})
                        .is_ok());
        SharedStr name_handle = reg.endpoints.back().second.name;
        EXPECT_EQ(name_handle.view(), "MEMORY_RECLAIM_ENDPOINT_" + std::to_string(index));
        std::erase_if(reg.endpoints, [&](const auto& e) { return e.first == id; });
    }
    EXPECT_EQ(reg.endpoints.size(), baseline_count);
    EXPECT_EQ(reg.schema_byte_cost(), baseline_cost);
}

TEST(SchemaMemoryRegression, StreamingSchemaBudgetFailureRollsBackEveryEntry) {
    Registry reg = Registry::make();
    size_t baseline_cost = reg.schema_byte_cost();
    size_t baseline_endpoints = reg.endpoints.size();
    size_t baseline_types = reg.types.size();
    uint32_t next_endpoint_id = reg.next_endpoint_id;
    uint32_t next_type_id = reg.next_type_id;
    std::string_view json = R"({
            "endpoints": [{
                "rust": "MemoryBudgetEndpoint",
                "name": "MEMORY_BUDGET_ENDPOINT",
                "description": "this entry must be rolled back"
            }],
            "types": []
        })";
    auto err = register_schema_json_reader_into(reg, as_bytes(json), false, baseline_cost);
    ASSERT_TRUE(err.is_err()) << "schema must exceed its unchanged baseline budget";
    EXPECT_TRUE(err.error().is(TelemetryError::Kind::PacketTooLarge));
    EXPECT_EQ(reg.schema_byte_cost(), baseline_cost);
    EXPECT_EQ(reg.endpoints.size(), baseline_endpoints);
    EXPECT_EQ(reg.types.size(), baseline_types);
    EXPECT_EQ(reg.next_endpoint_id, next_endpoint_id);
    EXPECT_EQ(reg.next_type_id, next_type_id);
}

TEST(SchemaMemoryRegression, StreamingSchemaParseFailureRollsBackPriorChunks) {
    Registry reg = Registry::make();
    size_t baseline_cost = reg.schema_byte_cost();
    size_t baseline_endpoints = reg.endpoints.size();
    uint32_t next_endpoint_id = reg.next_endpoint_id;
    std::string_view json = R"({
            "endpoints": [{
                "rust": "MemoryRollbackEndpoint",
                "name": "MEMORY_ROLLBACK_ENDPOINT"
            }],
            "types": [{
                "rust": "MemoryRollbackType",
                "name": "MEMORY_ROLLBACK_TYPE",
                "class": "NotAClass",
                "element": {"kind": "Dynamic", "data_type": "UInt8"},
                "endpoints": ["MemoryRollbackEndpoint"],
                "reliable": "Off"
            }]
        })";
    EXPECT_TRUE(register_schema_json_reader_into(reg, as_bytes(json), false, baseline_cost + 16 * 1024).is_err());
    EXPECT_EQ(reg.schema_byte_cost(), baseline_cost);
    EXPECT_EQ(reg.endpoints.size(), baseline_endpoints);
    EXPECT_EQ(reg.next_endpoint_id, next_endpoint_id);
}

TEST(SchemaMemoryRegression, StreamingSchemaLoadsThroughSingleByteReads) {
    // Upstream streams through a reader returning one byte per read; the
    // C++ loader's equivalent is the file loader with a one-byte buffer.
    Registry reg = Registry::make();
    size_t baseline_cost = reg.schema_byte_cost();
    std::string json = R"({
            "endpoints": [{
                "rust": "SingleByteReaderEndpoint",
                "name": "SINGLE_BYTE_READER_ENDPOINT",
                "description": "streamed one byte at a time"
            }],
            "types": [{
                "rust": "SingleByteReaderType",
                "name": "SINGLE_BYTE_READER_TYPE",
                "class": "Data",
                "element": {"kind": "Dynamic", "data_type": "Binary"},
                "endpoints": ["SingleByteReaderEndpoint"],
                "reliable": "Off"
            }]
        })";
    std::string path = ::testing::TempDir() + "sedsnet_single_byte_reader.json";
    std::FILE* f = std::fopen(path.c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::fwrite(json.data(), 1, json.size(), f);
    std::fclose(f);
    auto loaded = register_schema_json_file_into(reg, path, false, baseline_cost + 16 * 1024, 1);
    std::remove(path.c_str());
    ASSERT_TRUE(loaded.is_ok());
    EXPECT_TRUE(std::any_of(reg.endpoints.begin(), reg.endpoints.end(), [](const auto& e) {
        return e.second.name_ref() == "SINGLE_BYTE_READER_ENDPOINT";
    }));
    EXPECT_TRUE(std::any_of(reg.types.begin(), reg.types.end(),
                            [](const auto& t) { return t.second.name_ref() == "SINGLE_BYTE_READER_TYPE"; }));
    EXPECT_GT(reg.schema_byte_cost(), baseline_cost);
}

TEST(SchemaMemoryRegression, FileLoaderRejectsMissingAndOversizedInput) {
    // register_schema_json_file_into: Io for an unreadable path, and the
    // bounded-input check before any parsing.
    Registry reg = Registry::make();
    auto missing = register_schema_json_file_into(reg, ::testing::TempDir() + "sedsnet_no_such_schema.json", false,
                                                  SIZE_MAX, 512);
    ASSERT_TRUE(missing.is_err());
    EXPECT_TRUE(missing.error().is(TelemetryError::Kind::Io, "schema json file"));
    std::string path = ::testing::TempDir() + "sedsnet_oversized_schema.json";
    std::FILE* f = std::fopen(path.c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::string doc = R"({"endpoints":[],"types":[]})" + std::string(513 - 27, ' ');
    std::fwrite(doc.data(), 1, doc.size(), f);
    std::fclose(f);
    // max(0 * 8, SCHEMA_JSON_CHUNK_BYTES = 512) bytes of input.
    auto oversized = register_schema_json_file_into(reg, path, false, 0, 512);
    doc.pop_back();
    f = std::fopen(path.c_str(), "wb");
    std::fwrite(doc.data(), 1, doc.size(), f);
    std::fclose(f);
    auto fits = register_schema_json_file_into(reg, path, false, 0, 512);
    std::remove(path.c_str());
    ASSERT_TRUE(oversized.is_err());
    EXPECT_TRUE(oversized.error().is(TelemetryError::Kind::PacketTooLarge, "Schema JSON exceeds bounded input size"));
    EXPECT_TRUE(fits.is_ok());
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
