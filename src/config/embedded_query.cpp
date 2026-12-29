// Port of src/config/embedded_query.rs: no_std registry lookups, export and
// snapshot merge.
#include "config/embedded_store.hpp"
#include "platform.hpp"

#if !SEDSNET_FEATURE_STD

#include <algorithm>

#include "config/shared.hpp"
#include "lock.hpp"

namespace sedsnet::config {

using namespace embedded;

OwnedRuntimeSchemaSnapshot export_schema() { return effective_embedded_schema(); }

std::vector<OwnedEndpointDefinition> known_endpoints() { return export_schema().endpoints; }

std::vector<OwnedDataTypeDefinition> known_data_types() { return export_schema().types; }

SchemaMergeReport merge_schema_snapshot(const RuntimeSchemaSnapshot& snapshot) {
    OwnedRuntimeSchemaSnapshot owned;
    for (const auto& def : snapshot.endpoints) owned.endpoints.push_back(own_embedded_endpoint(def));
    for (const auto& def : snapshot.types) owned.types.push_back(own_embedded_type(def));
    auto r = merge_owned_schema_snapshot_with_budget(std::move(owned), SIZE_MAX);
    if (r.is_err()) SEDSNET_PANIC("unbounded embedded schema merge");  // "unbounded embedded schema merge"
    return r.value();
}

Result<SchemaMergeReport> merge_owned_schema_snapshot_with_budget(OwnedRuntimeSchemaSnapshot snapshot,
                                                                  size_t max_schema_bytes) {
    SEDS_TRY(shared::validate_schema_identities(snapshot, true));
    telemetry_lock();
    auto result = [&]() -> Result<SchemaMergeReport> {
        for (const auto& def : snapshot.endpoints) {
            auto known = endpoint_definition(def.id);
            auto by_name = endpoint_definition_by_name(def.name);
            if ((known && shared::endpoint_identity_conflicts(known->id, known->name, def.id, def.name)) ||
                (by_name && by_name->id != def.id)) {
                return Err(TelemetryError::BadArg());
            }
        }
        for (const auto& def : snapshot.types) {
            auto known = data_type_definition(def.id);
            auto by_name = data_type_definition_by_name(def.name);
            if ((known && known->name != def.name) || (by_name && by_name->id != def.id)) {
                return Err(TelemetryError::BadArg());
            }
        }
        SchemaMergeReport report;
        std::vector<OwnedEndpointDefinition> endpoints;
        std::vector<OwnedDataTypeDefinition> types;
        size_t added_bytes = 0;
        for (auto& incoming : snapshot.endpoints) {
            if (std::any_of(endpoints.begin(), endpoints.end(),
                            [&](const OwnedEndpointDefinition& p) { return p.id == incoming.id; })) {
                continue;
            }
            auto existing = endpoint_definition(incoming.id);
            if (!existing) existing = endpoint_definition_by_name(incoming.name);
            OwnedEndpointDefinition merged = existing ? shared::merge_endpoint_metadata(*existing, incoming) : incoming;
            if (existing && shared::endpoint_def_equivalent(*existing, merged)) continue;
            if (existing) {
                report.endpoints_replaced += 1;
            } else {
                report.endpoints_added += 1;
            }
            added_bytes = tuning_detail::saturating_add(added_bytes, embedded_endpoint_allocation_cost(merged));
            endpoints.push_back(std::move(merged));
        }
        for (auto& incoming : snapshot.types) {
            if (std::any_of(types.begin(), types.end(),
                            [&](const OwnedDataTypeDefinition& p) { return p.id == incoming.id; })) {
                continue;
            }
            auto existing = data_type_definition(incoming.id);
            if (!existing) existing = data_type_definition_by_name(incoming.name);
            OwnedDataTypeDefinition merged = existing ? shared::merge_type_metadata(*existing, incoming) : incoming;
            if (existing && shared::type_def_equivalent(*existing, merged)) continue;
            if (existing) {
                report.types_replaced += 1;
            } else {
                report.types_added += 1;
            }
            added_bytes = tuning_detail::saturating_add(added_bytes, embedded_type_allocation_cost(merged));
            types.push_back(std::move(merged));
        }
        if (tuning_detail::saturating_add(schema_bytes_used(), added_bytes) > max_schema_bytes) {
            return Err(TelemetryError::PacketTooLarge("Schema exceeds maximum shared queue budget"));
        }
        for (auto& def : endpoints) push_embedded_endpoint(std::move(def));
        for (auto& def : types) push_embedded_type(std::move(def));
        EMBEDDED_SCHEMA_OWNED_BYTES.fetch_add(added_bytes, std::memory_order_relaxed);
        return report;
    }();
    telemetry_unlock();
    return result;
}

uint64_t schema_fingerprint() {
    using namespace shared;
    OwnedRuntimeSchemaSnapshot snapshot = export_schema();
    uint64_t h = 0x5ED5504F52494E54ull;
    for (const auto& ep : snapshot.endpoints) {
        h = hash_u32(h, ep.id.value);
        h = hash_bytes(h, std::string_view(ep.name));
        h = hash_bytes(h, std::string_view(ep.description));
        h = hash_u8(h, ep.link_local_only ? 1 : 0);
    }
    for (const auto& ty : snapshot.types) {
        h = hash_u32(h, ty.id.value);
        h = hash_bytes(h, std::string_view(ty.name));
        h = hash_bytes(h, std::string_view(ty.description));
        h = hash_message_element(h, ty.element);
        h = hash_u8(h, reliable_code(ty.reliable));
        h = hash_u8(h, ty.priority);
        h = hash_u8(h, e2e_encryption_policy_code(ty.e2e_encryption));
        for (const auto& ep : ty.endpoints) h = hash_u32(h, ep.value);
    }
    return h;
}

size_t schema_bytes_used() { return EMBEDDED_SCHEMA_OWNED_BYTES.load(std::memory_order_relaxed); }

bool endpoint_exists(DataEndpoint ep) {
    return embedded_overlay_endpoint(ep).has_value() || compiled_endpoint_definition(ep).has_value();
}

bool data_type_exists(DataType ty) { return embedded_type_definition(ty) != nullptr; }

std::optional<OwnedEndpointDefinition> endpoint_definition(DataEndpoint ep) {
    auto def = embedded_overlay_endpoint(ep);
    if (!def) def = compiled_endpoint_definition(ep);
    if (!def) return std::nullopt;
    return own_embedded_endpoint(*def);
}

std::optional<OwnedDataTypeDefinition> data_type_definition(DataType ty) {
    if (const DataTypeDefinition* def = embedded_type_definition(ty)) return own_embedded_type(*def);
    return std::nullopt;
}

std::optional<OwnedEndpointDefinition> endpoint_definition_by_name(std::string_view name) {
    auto id = DataEndpoint::try_named(name);
    if (!id) return std::nullopt;
    return endpoint_definition(*id);
}

std::optional<OwnedDataTypeDefinition> data_type_definition_by_name(std::string_view name) {
    auto id = DataType::try_named(name);
    if (!id) return std::nullopt;
    return data_type_definition(*id);
}

Result<bool> remove_endpoint(DataEndpoint) { return Err(TelemetryError::BadArg()); }
Result<bool> remove_endpoint_by_name(std::string_view) { return Err(TelemetryError::BadArg()); }
Result<bool> remove_data_type(DataType) { return Err(TelemetryError::BadArg()); }
Result<bool> remove_data_type_by_name(std::string_view) { return Err(TelemetryError::BadArg()); }

EndpointMeta get_endpoint_meta(DataEndpoint endpoint_type) {
    auto def = embedded_overlay_endpoint(endpoint_type);
    if (!def) def = compiled_endpoint_definition(endpoint_type);
    if (def) {
        return EndpointMeta{SharedStr::from_static(def->name), SharedStr::from_static(def->description),
                            def->link_local_only};
    }
    return EndpointMeta{SharedStr::from_static("UNKNOWN_ENDPOINT"), SharedStr::from_static(""), false};
}

std::optional<MessageMeta> try_get_message_meta(DataType data_type) {
    const DataTypeDefinition* def = embedded_type_definition(data_type);
    if (def == nullptr) return std::nullopt;
    MessageMeta meta;
    meta.name = SharedStr::from_static(def->name);
    meta.description = SharedStr::from_static(def->description);
    meta.element = def->element;
    meta.endpoints = SharedSlice<DataEndpoint>::from_static(def->endpoints.data(), def->endpoints.size());
    meta.reliable = def->reliable;
    meta.priority = def->priority;
    meta.e2e_encryption = def->e2e_encryption;
    return meta;
}

MessageMeta get_message_meta(DataType data_type) {
    if (auto meta = try_get_message_meta(data_type)) return *meta;
    MessageMeta meta;
    meta.name = SharedStr::from_static("UNKNOWN_TYPE");
    meta.description = SharedStr::from_static("");
    meta.element = MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data);
    return meta;
}

uint32_t max_endpoint_id() {
    auto endpoints = known_endpoints();
    if (endpoints.empty()) return DataEndpoint::TELEMETRY_ERROR.value;
    uint32_t max = 0;
    for (const auto& def : endpoints) max = std::max(max, def.id.value);
    return max;
}

uint32_t max_data_type_id() {
    auto types = known_data_types();
    if (types.empty()) return DataType::DISCOVERY_SCHEMA.value;
    uint32_t max = 0;
    for (const auto& def : types) max = std::max(max, def.id.value);
    return max;
}

}  // namespace sedsnet::config

#endif  // !SEDSNET_FEATURE_STD
