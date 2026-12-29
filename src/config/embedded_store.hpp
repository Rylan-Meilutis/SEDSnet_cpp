// Port of the internals shared by src/config/embedded_store.rs,
// embedded_query.rs and embedded_register.rs: the no_std runtime overlay
// (lock-free node lists layered over the flash catalog).
#pragma once

#if !SEDSNET_FEATURE_STD

#include <atomic>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "config.hpp"

namespace sedsnet::config::embedded {

/// `EmbeddedEndpointNode`.
struct EmbeddedEndpointNode {
    EndpointDefinition def;
    EmbeddedEndpointNode* next;
};

/// `EmbeddedTypeNode`.
struct EmbeddedTypeNode {
    DataTypeDefinition def;
    EmbeddedTypeNode* next;
};

/// Upstream `size_of::<EmbeddedEndpointNode>()` / `EmbeddedTypeNode`
/// (48 / 80 bytes on aarch64-apple-darwin, 28 / 44 on thumbv7em-none-eabihf,
/// `--no-default-features --features embedded`; measured with rustc 1.99.1 on upstream 6b8f12a);
/// used for schema budget accounting.
inline constexpr size_t EMBEDDED_ENDPOINT_NODE_BYTES = sizeof(void*) == 8 ? 48 : 28;
inline constexpr size_t EMBEDDED_TYPE_NODE_BYTES = sizeof(void*) == 8 ? 80 : 44;

extern std::atomic<EmbeddedEndpointNode*> EMBEDDED_ENDPOINT_HEAD;
extern std::atomic<EmbeddedTypeNode*> EMBEDDED_TYPE_HEAD;
extern std::atomic<size_t> EMBEDDED_SCHEMA_OWNED_BYTES;

/// `EMBEDDED_BUILTIN_ENDPOINTS` / `EMBEDDED_BUILTIN_TYPES`.
std::span<const EndpointDefinition> builtin_endpoints();
std::span<const DataTypeDefinition> builtin_types();
/// `EMBEDDED_SCHEMA_ENDPOINTS` / `EMBEDDED_SCHEMA_TYPES` (the flash catalog
/// generated from telemetry_config.json upstream, sorted by id).
std::span<const EndpointDefinition> schema_endpoints();
std::span<const DataTypeDefinition> schema_types();

std::vector<EndpointDefinition> embedded_static_endpoints();
std::vector<DataTypeDefinition> embedded_static_data_types();

std::optional<EndpointDefinition> embedded_overlay_endpoint(DataEndpoint id);
const DataTypeDefinition* embedded_type_definition(DataType id);
std::optional<EndpointDefinition> embedded_overlay_endpoint_by_name(std::string_view name);
std::optional<DataTypeDefinition> embedded_overlay_type_by_name(std::string_view name);
bool embedded_endpoint_name_exists(std::string_view name);
bool embedded_type_name_exists(std::string_view name);
bool endpoint_visible_at(const EndpointDefinition& def, EmbeddedEndpointNode* head);
bool type_visible_at(const DataTypeDefinition& def, EmbeddedTypeNode* head);
OwnedEndpointDefinition own_embedded_endpoint(const EndpointDefinition& def);
OwnedDataTypeDefinition own_embedded_type(const DataTypeDefinition& def);
OwnedRuntimeSchemaSnapshot effective_embedded_schema();
size_t embedded_endpoint_allocation_cost(const OwnedEndpointDefinition& def);
size_t embedded_type_allocation_cost(const OwnedDataTypeDefinition& def);
std::optional<EndpointDefinition> compiled_endpoint_definition(DataEndpoint id);
void push_embedded_endpoint(OwnedEndpointDefinition def);
void push_embedded_type(OwnedDataTypeDefinition def);

}  // namespace sedsnet::config::embedded

#endif  // !SEDSNET_FEATURE_STD
