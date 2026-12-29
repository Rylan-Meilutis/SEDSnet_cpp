// Port of src/config.rs and the public items of src/config/*:
// runtime telemetry configuration and schema registry.
//
// Hosted (std) builds keep a mutable, lock-protected registry
// (config/registry*.cpp); embedded builds layer runtime additions over the
// flash catalog (config/embedded_*.cpp). Both export the same functions,
// declared here once.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "config/ids.hpp"
#include "config/tuning.hpp"
#include "config/wire_codes.hpp"
#include "error.hpp"
#include "message_meta.hpp"
#include "schema_identity.hpp"

namespace sedsnet::config {

// -----------------------------------------------------------------------------
// Schema definitions
// -----------------------------------------------------------------------------

/// `EndpointDefinition` (`&'static str` fields: the views must outlive use).
struct EndpointDefinition {
    DataEndpoint id;
    std::string_view name;
    std::string_view description;
    bool link_local_only = false;

    friend bool operator==(const EndpointDefinition& a, const EndpointDefinition& b) {
        return a.id == b.id && a.name == b.name && a.description == b.description &&
               a.link_local_only == b.link_local_only;
    }
};

/// `DataTypeDefinition` (static name, description and endpoint list).
struct DataTypeDefinition {
    DataType id;
    std::string_view name;
    std::string_view description;
    MessageElement element;
    std::span<const DataEndpoint> endpoints;
    ReliableMode reliable = ReliableMode::None;
    uint8_t priority = 0;
    E2eEncryptionPolicy e2e_encryption = E2eEncryptionPolicy::PreferOff;

    friend bool operator==(const DataTypeDefinition& a, const DataTypeDefinition& b) {
        return a.id == b.id && a.name == b.name && a.description == b.description && a.element == b.element &&
               std::equal(a.endpoints.begin(), a.endpoints.end(), b.endpoints.begin(), b.endpoints.end()) &&
               a.reliable == b.reliable && a.priority == b.priority && a.e2e_encryption == b.e2e_encryption;
    }
};

/// `RuntimeSchemaSnapshot`.
struct RuntimeSchemaSnapshot {
    std::vector<EndpointDefinition> endpoints;
    std::vector<DataTypeDefinition> types;
};

/// `OwnedEndpointDefinition`.
struct OwnedEndpointDefinition {
    DataEndpoint id;
    std::string name;
    std::string description;
    bool link_local_only = false;

    friend bool operator==(const OwnedEndpointDefinition& a, const OwnedEndpointDefinition& b) = default;
    friend bool operator==(const OwnedEndpointDefinition& a, const EndpointDefinition& b) {
        return a.id == b.id && a.name == b.name && a.description == b.description &&
               a.link_local_only == b.link_local_only;
    }
};

/// `OwnedDataTypeDefinition`.
struct OwnedDataTypeDefinition {
    DataType id;
    std::string name;
    std::string description;
    MessageElement element;
    std::vector<DataEndpoint> endpoints;
    ReliableMode reliable = ReliableMode::None;
    uint8_t priority = 0;
    E2eEncryptionPolicy e2e_encryption = E2eEncryptionPolicy::PreferOff;

    friend bool operator==(const OwnedDataTypeDefinition& a, const OwnedDataTypeDefinition& b) = default;
};

/// `OwnedRuntimeSchemaSnapshot`.
struct OwnedRuntimeSchemaSnapshot {
    std::vector<OwnedEndpointDefinition> endpoints;
    std::vector<OwnedDataTypeDefinition> types;
};

/// `sort_owned_schema` (insertion sort by id, stable like upstream).
void sort_owned_schema(OwnedRuntimeSchemaSnapshot& snapshot);

/// `SchemaMergeDecision`.
enum class SchemaMergeDecision : uint8_t { Added, Unchanged, ReplacedLocal, KeptLocal };

/// `SchemaMergeReport`.
struct SchemaMergeReport {
    size_t endpoints_added = 0;
    size_t endpoints_replaced = 0;
    size_t endpoints_kept = 0;
    size_t types_added = 0;
    size_t types_replaced = 0;
    size_t types_kept = 0;

    constexpr bool changed() const {
        return endpoints_added != 0 || endpoints_replaced != 0 || types_added != 0 || types_replaced != 0;
    }
    friend bool operator==(const SchemaMergeReport&, const SchemaMergeReport&) = default;
};

// -----------------------------------------------------------------------------
// shared.rs (public part)
// -----------------------------------------------------------------------------

/// `schema_generation`: changes whenever the runtime schema may have changed.
uint32_t schema_generation();
/// `note_derived_schema_change`.
void note_derived_schema_change();
/// `message_delivery_meta`: (reliable mode, schema priority).
std::pair<ReliableMode, uint8_t> message_delivery_meta(DataType data_type);
/// `COMMAND_SCHEMA_PRIORITY`.
inline constexpr uint8_t COMMAND_SCHEMA_PRIORITY = 128;
#if SEDSNET_FEATURE_BATCH_DELTA
/// `message_never_batches`.
bool message_never_batches(DataType data_type);
#endif
/// `message_e2e_policy`.
E2eEncryptionPolicy message_e2e_policy(DataType data_type);
/// `owned_schema_byte_cost`.
size_t owned_schema_byte_cost(const OwnedRuntimeSchemaSnapshot& snapshot);

// -----------------------------------------------------------------------------
// Registration (registry_api.rs / embedded_register.rs)
// -----------------------------------------------------------------------------

Result<DataEndpoint> register_endpoint(std::string_view name, bool link_local_only);
Result<DataEndpoint> register_endpoint_with_description(std::string_view name, std::string_view description,
                                                        bool link_local_only);
Result<DataEndpoint> register_endpoint_id(DataEndpoint id, std::string_view name, bool link_local_only);
Result<DataEndpoint> register_endpoint_id_with_description(DataEndpoint id, std::string_view name,
                                                           std::string_view description, bool link_local_only);
Result<DataEndpoint> ensure_endpoint_id(DataEndpoint id, bool link_local_only);
Result<void> register_endpoint_definition(const EndpointDefinition& def);
Result<DataType> register_data_type(std::string_view name, MessageElement element,
                                    std::span<const DataEndpoint> endpoints, ReliableMode reliable,
                                    uint8_t priority);
Result<DataType> register_data_type_with_description(std::string_view name, std::string_view description,
                                                     MessageElement element, std::span<const DataEndpoint> endpoints,
                                                     ReliableMode reliable, uint8_t priority);
Result<DataType> register_data_type_with_description_and_e2e_encryption(
    std::string_view name, std::string_view description, MessageElement element,
    std::span<const DataEndpoint> endpoints, ReliableMode reliable, uint8_t priority,
    E2eEncryptionPolicy e2e_encryption);
Result<void> register_data_type_definition(const DataTypeDefinition& def);
Result<void> set_data_type_e2e_encryption_policy(DataType ty, E2eEncryptionPolicy policy);
Result<DataType> register_data_type_id(DataType id, std::string_view name, MessageElement element,
                                       std::span<const DataEndpoint> endpoints, ReliableMode reliable,
                                       uint8_t priority);
Result<DataType> register_data_type_id_with_description(DataType id, std::string_view name,
                                                        std::string_view description, MessageElement element,
                                                        std::span<const DataEndpoint> endpoints,
                                                        ReliableMode reliable, uint8_t priority);
Result<DataType> register_data_type_id_with_description_and_e2e_encryption(
    DataType id, std::string_view name, std::string_view description, MessageElement element,
    std::span<const DataEndpoint> endpoints, ReliableMode reliable, uint8_t priority,
    E2eEncryptionPolicy e2e_encryption);

/// `merge_schema_snapshot`.
SchemaMergeReport merge_schema_snapshot(const RuntimeSchemaSnapshot& snapshot);
#if SEDSNET_FEATURE_STD
/// `merge_owned_schema_snapshot` (std only, unbounded).
SchemaMergeReport merge_owned_schema_snapshot(OwnedRuntimeSchemaSnapshot snapshot);
#endif
/// `merge_owned_schema_snapshot_with_budget`.
Result<SchemaMergeReport> merge_owned_schema_snapshot_with_budget(OwnedRuntimeSchemaSnapshot snapshot,
                                                                  size_t max_schema_bytes);

// -----------------------------------------------------------------------------
// Queries (registry_query.rs / embedded_query.rs)
// -----------------------------------------------------------------------------

OwnedRuntimeSchemaSnapshot export_schema();
std::vector<OwnedEndpointDefinition> known_endpoints();
std::vector<OwnedDataTypeDefinition> known_data_types();
uint64_t schema_fingerprint();
size_t schema_bytes_used();
bool endpoint_exists(DataEndpoint ep);
bool data_type_exists(DataType ty);
EndpointMeta get_endpoint_meta(DataEndpoint endpoint_type);
/// `try_get_message_meta` (crate-visible upstream).
std::optional<MessageMeta> try_get_message_meta(DataType data_type);
MessageMeta get_message_meta(DataType data_type);
uint32_t max_endpoint_id();
uint32_t max_data_type_id();
std::optional<OwnedEndpointDefinition> endpoint_definition(DataEndpoint ep);
std::optional<OwnedDataTypeDefinition> data_type_definition(DataType ty);
std::optional<OwnedEndpointDefinition> endpoint_definition_by_name(std::string_view name);
std::optional<OwnedDataTypeDefinition> data_type_definition_by_name(std::string_view name);
Result<bool> remove_endpoint(DataEndpoint ep);
Result<bool> remove_endpoint_by_name(std::string_view name);
Result<bool> remove_data_type(DataType ty);
Result<bool> remove_data_type_by_name(std::string_view name);

#if !SEDSNET_FEATURE_STD
/// `encode_embedded_schema_payload` (embedded only; the schema advertisement
/// payload, version 3).
Result<SharedSlice<uint8_t>> encode_embedded_schema_payload();
#endif

// -----------------------------------------------------------------------------
// JSON seeding (json.rs)
// -----------------------------------------------------------------------------

/// `register_schema_json_str` (embedded builds: `BadArg`, as
/// `register_schema_json_bytes` upstream; `_str` is std-only there).
Result<void> register_schema_json_str(std::string_view json);
/// `register_schema_json_bytes` (`BadArg` on embedded builds).
Result<void> register_schema_json_bytes(std::span<const uint8_t> json);
#if SEDSNET_FEATURE_STD
Result<void> register_schema_json_bytes_with_budget(std::span<const uint8_t> json, size_t max_schema_bytes);
Result<void> register_schema_json_file(const std::string& path);
Result<void> register_schema_json_file_with_budget(const std::string& path, size_t max_schema_bytes);
Result<void> register_schema_json_path(std::string_view path);
#endif
/// `schema_snapshot_from_json_bytes`.
Result<OwnedRuntimeSchemaSnapshot> schema_snapshot_from_json_bytes(std::span<const uint8_t> json);
inline Result<OwnedRuntimeSchemaSnapshot> schema_snapshot_from_json_str(std::string_view json) {
    return schema_snapshot_from_json_bytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(json.data()), json.size()));
}

#if SEDSNET_FEATURE_STD
/// Test seeding (upstream `seed_test_schema`, cfg(test)): registers
/// `telemetry_config.test.json` and, as a link-local overlay,
/// `telemetry_config.ipc.test.json`, once per process.
void seed_test_schema(std::string_view schema_json, std::string_view ipc_json);
#endif

}  // namespace sedsnet::config

namespace sedsnet {
// lib.rs re-exports used throughout the crate.
using config::get_endpoint_meta;
using config::get_message_meta;
using config::max_data_type_id;
using config::max_endpoint_id;
using config::runtime_static_hex_length;
using config::runtime_static_string_length;
}  // namespace sedsnet
