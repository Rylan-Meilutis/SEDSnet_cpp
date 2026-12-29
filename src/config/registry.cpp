// Port of src/config/registry.rs: hosted (std) schema registry storage.
#include "config/registry.hpp"
#include "platform.hpp"

#if SEDSNET_FEATURE_STD

#include <algorithm>
#include <cstdlib>

namespace sedsnet::config {

namespace {

constexpr DataEndpoint kErrorEp[] = {DataEndpoint::TELEMETRY_ERROR};
constexpr DataEndpoint kTimeSyncEp[] = {DataEndpoint::TIME_SYNC};
constexpr DataEndpoint kDiscoveryEp[] = {DataEndpoint::DISCOVERY};

constexpr MessageElement dyn(MessageDataType dt, MessageClass cls = MessageClass::Data) {
    return MessageElement::Dynamic(dt, cls);
}
constexpr MessageElement stat(size_t n, MessageDataType dt) { return MessageElement::Static(n, dt, MessageClass::Data); }

void sort_endpoints(std::vector<std::pair<DataEndpoint, EndpointMeta>>& v) {
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first.value < b.first.value; });
}
void sort_types(std::vector<std::pair<DataType, MessageMeta>>& v) {
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first.value < b.first.value; });
}

uint32_t saturating_add1(uint32_t v) { return v == UINT32_MAX ? v : v + 1; }

EndpointMeta endpoint_meta_of(const OwnedEndpointDefinition& def) {
    return EndpointMeta{SharedStr(def.name), SharedStr(def.description), def.link_local_only};
}

MessageMeta message_meta_of(const OwnedDataTypeDefinition& def) {
    MessageMeta meta;
    meta.name = SharedStr(def.name);
    meta.description = SharedStr(def.description);
    meta.element = def.element;
    meta.endpoints = SharedSlice<DataEndpoint>::copy_from(std::span<const DataEndpoint>(def.endpoints));
    meta.reliable = def.reliable;
    meta.priority = def.priority;
    meta.e2e_encryption = def.e2e_encryption;
    return meta;
}

OwnedEndpointDefinition owned_endpoint_of(DataEndpoint id, const EndpointMeta& meta) {
    return OwnedEndpointDefinition{id, meta.name.to_string(), meta.description.to_string(), meta.link_local_only};
}

OwnedDataTypeDefinition owned_type_of(DataType id, const MessageMeta& meta) {
    OwnedDataTypeDefinition def;
    def.id = id;
    def.name = meta.name.to_string();
    def.description = meta.description.to_string();
    def.element = meta.element;
    def.endpoints = meta.endpoints.to_vec();
    def.reliable = meta.reliable;
    def.priority = meta.priority;
    def.e2e_encryption = meta.e2e_encryption;
    return def;
}

Result<void> register_runtime_json_config(Registry& reg, const char* env_key, bool link_local_overlay,
                                          size_t max_schema_bytes, const char* compiled_fallback) {
    const char* path = std::getenv(env_key);
    if (path == nullptr) {
        // C++ port: CMake's SEDSNET_SCHEMA_PATH / SEDSNET_IPC_SCHEMA_PATH
        // seed the registry when the runtime variable is unset.
        path = compiled_fallback;
    }
    if (path == nullptr) return Err(TelemetryError::Io("schema json path"));
    return register_schema_json_file_into(reg, path, link_local_overlay, max_schema_bytes, SCHEMA_JSON_CHUNK_BYTES);
}

}  // namespace

Registry Registry::make() {
    Registry reg;
    auto ep = [&](DataEndpoint id, std::string_view name) {
        auto r = reg.register_endpoint_definition(EndpointDefinition{id, name, "", false});
        if (r.is_err()) SEDSNET_PANIC("built-in endpoint");  // "built-in endpoint"
    };
    ep(DataEndpoint::TELEMETRY_ERROR, "SEDSNET_ERROR");
    ep(DataEndpoint::TIME_SYNC, "SEDSNET_TIME_SYNC");
    ep(DataEndpoint::DISCOVERY, "SEDSNET_DISCOVERY");

    auto ty = [&](DataType id, std::string_view name, MessageElement element, std::span<const DataEndpoint> eps,
                  ReliableMode reliable, uint8_t priority) {
        auto r = reg.register_type_definition(
            DataTypeDefinition{id, name, "", element, eps, reliable, priority, E2eEncryptionPolicy::PreferOff});
        if (r.is_err()) SEDSNET_PANIC("built-in type");  // "built-in type"
    };
    using MDT = MessageDataType;
    using RM = ReliableMode;
    ty(DataType::TELEMETRY_ERROR, "SEDSNET_ERROR", dyn(MDT::String, MessageClass::Error), kErrorEp, RM::None, 255);
    ty(DataType::RELIABLE_ACK, "SEDSNET_RELIABLE_ACK", stat(2, MDT::UInt32), kErrorEp, RM::None, 250);
    ty(DataType::RELIABLE_PACKET_REQUEST, "SEDSNET_RELIABLE_PACKET_REQUEST", stat(2, MDT::UInt32), kErrorEp,
       RM::None, 250);
    ty(DataType::RELIABLE_PARTIAL_ACK, "SEDSNET_RELIABLE_PARTIAL_ACK", stat(2, MDT::UInt32), kErrorEp, RM::None,
       250);
    ty(DataType::TIME_SYNC_ANNOUNCE, "SEDSNET_TIME_SYNC_ANNOUNCE", stat(2, MDT::UInt64), kTimeSyncEp, RM::None, 245);
    ty(DataType::TIME_SYNC_REQUEST, "SEDSNET_TIME_SYNC_REQUEST", stat(2, MDT::UInt64), kTimeSyncEp, RM::None, 245);
    ty(DataType::TIME_SYNC_RESPONSE, "SEDSNET_TIME_SYNC_RESPONSE", stat(4, MDT::UInt64), kTimeSyncEp, RM::None, 245);
    ty(DataType::DISCOVERY_ANNOUNCE, "SEDSNET_DISCOVERY_ANNOUNCE", dyn(MDT::UInt32), kDiscoveryEp, RM::None, 240);
    ty(DataType::DISCOVERY_TIMESYNC_SOURCES, "SEDSNET_DISCOVERY_TIMESYNC_SOURCES", dyn(MDT::UInt8), kDiscoveryEp,
       RM::None, 240);
    ty(DataType::DISCOVERY_TOPOLOGY, "SEDSNET_DISCOVERY_TOPOLOGY", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 240);
    ty(DataType::DISCOVERY_SCHEMA, "SEDSNET_DISCOVERY_SCHEMA", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 241);
    ty(DataType::DISCOVERY_TOPOLOGY_REQUEST, "SEDSNET_DISCOVERY_TOPOLOGY_REQUEST", dyn(MDT::UInt8), kDiscoveryEp,
       RM::Ordered, 242);
    ty(DataType::DISCOVERY_SCHEMA_REQUEST, "SEDSNET_DISCOVERY_SCHEMA_REQUEST", dyn(MDT::UInt8), kDiscoveryEp,
       RM::Ordered, 242);
    ty(DataType::MANAGED_VARIABLE_REQUEST, "SEDSNET_MANAGED_VARIABLE_REQUEST", dyn(MDT::UInt8), kDiscoveryEp,
       RM::Ordered, 243);
    ty(DataType::MANAGED_VARIABLE_VALUE, "SEDSNET_MANAGED_VARIABLE_VALUE", dyn(MDT::UInt8), kDiscoveryEp,
       RM::Ordered, 243);
    ty(DataType::DISCOVERY_LEAVE, "SEDSNET_DISCOVERY_LEAVE", dyn(MDT::UInt8), kDiscoveryEp, RM::None, 244);
    ty(DataType::DISCOVERY_LINK_CAPABILITIES, "SEDSNET_DISCOVERY_LINK_CAPABILITIES", dyn(MDT::UInt8), kDiscoveryEp,
       RM::None, 240);
    ty(DataType::DISCOVERY_ADDRESS, "SEDSNET_DISCOVERY_ADDRESS", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 244);
    ty(DataType::P2P_MESSAGE, "SEDSNET_P2P_MESSAGE", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 246);

#ifdef SEDSNET_CFG_SCHEMA_PATH
    const char* schema_fallback = SEDSNET_CFG_SCHEMA_PATH;
#else
    const char* schema_fallback = nullptr;
#endif
#ifdef SEDSNET_CFG_IPC_SCHEMA_PATH
    const char* ipc_fallback = SEDSNET_CFG_IPC_SCHEMA_PATH;
#else
    const char* ipc_fallback = nullptr;
#endif
    (void)register_runtime_json_config(reg, "SEDSNET_STATIC_SCHEMA_PATH", false, MAX_QUEUE_BUDGET, schema_fallback);
    (void)register_runtime_json_config(reg, "SEDSNET_STATIC_IPC_SCHEMA_PATH", true, MAX_QUEUE_BUDGET, ipc_fallback);
    return reg;
}

Result<void> Registry::register_endpoint_definition(const EndpointDefinition& def) {
    return register_owned_endpoint(
        OwnedEndpointDefinition{def.id, std::string(def.name), std::string(def.description), def.link_local_only});
}

Result<void> Registry::register_owned_endpoint(OwnedEndpointDefinition def) {
    if (schema_identity::resolve_endpoint(def.name, def.id.value).is_err()) return Err(TelemetryError::BadArg());
    for (const auto& [id, existing] : endpoints) {
        if (id == def.id) {
            if (existing.name == std::string_view(def.name) &&
                existing.description == std::string_view(def.description) &&
                existing.link_local_only == def.link_local_only) {
                return Ok();
            }
            return Err(TelemetryError::BadArg());
        }
    }
    for (const auto& entry : endpoints) {
        if (entry.second.name == std::string_view(def.name)) return Err(TelemetryError::BadArg());
    }
    next_endpoint_id = std::max(next_endpoint_id, saturating_add1(def.id.value));
    endpoints.emplace_back(def.id, endpoint_meta_of(def));
    sort_endpoints(endpoints);
    return Ok();
}

Result<void> Registry::register_type_definition(const DataTypeDefinition& def) {
    OwnedDataTypeDefinition owned;
    owned.id = def.id;
    owned.name = std::string(def.name);
    owned.description = std::string(def.description);
    owned.element = def.element;
    owned.endpoints.assign(def.endpoints.begin(), def.endpoints.end());
    owned.reliable = def.reliable;
    owned.priority = def.priority;
    owned.e2e_encryption = def.e2e_encryption;
    return register_owned_type(std::move(owned));
}

Result<void> Registry::register_owned_type(OwnedDataTypeDefinition def) {
    if (schema_identity::resolve_type(def.name, def.id.value).is_err()) return Err(TelemetryError::BadArg());
    for (const auto& [id, existing] : types) {
        if (id == def.id) {
            if (existing.name == std::string_view(def.name) &&
                existing.description == std::string_view(def.description) && existing.element == def.element &&
                existing.endpoints == std::span<const DataEndpoint>(def.endpoints) &&
                existing.reliable == def.reliable && existing.priority == def.priority &&
                existing.e2e_encryption == def.e2e_encryption) {
                return Ok();
            }
            return Err(TelemetryError::BadArg());
        }
    }
    for (const auto& entry : types) {
        if (entry.second.name == std::string_view(def.name)) return Err(TelemetryError::BadArg());
    }
    next_type_id = std::max(next_type_id, saturating_add1(def.id.value));
    types.emplace_back(def.id, message_meta_of(def));
    sort_types(types);
    return Ok();
}

size_t Registry::schema_byte_cost() const {
    // `.sum::<usize>()` (plain addition) for each list, then a saturating join.
    size_t ep_total = 0;
    for (const auto& [id, meta] : endpoints) {
        ep_total += shared::endpoint_schema_byte_cost(meta.name.len(), meta.description.len());
    }
    size_t ty_total = 0;
    for (const auto& [id, meta] : types) {
        ty_total += shared::type_schema_byte_cost(meta.name.len(), meta.description.len(), meta.endpoints.len());
    }
    return tuning_detail::saturating_add(ep_total, ty_total);
}

SchemaMergeDecision Registry::merge_endpoint_definition(OwnedEndpointDefinition def) {
    std::optional<size_t> id_match, name_match;
    for (size_t i = 0; i < endpoints.size(); ++i) {
        if (!id_match && endpoints[i].first == def.id) id_match = i;
        if (!name_match && endpoints[i].second.name == std::string_view(def.name)) name_match = i;
    }
    std::optional<size_t> conflict;
    if (id_match && name_match && *id_match != *name_match) {
        conflict = std::min(*id_match, *name_match);
    } else if (id_match) {
        conflict = id_match;
    } else if (name_match) {
        conflict = name_match;
    }
    if (!conflict) {
        next_endpoint_id = std::max(next_endpoint_id, saturating_add1(def.id.value));
        endpoints.emplace_back(def.id, endpoint_meta_of(def));
        sort_endpoints(endpoints);
        return SchemaMergeDecision::Added;
    }
    size_t idx = *conflict;
    OwnedEndpointDefinition existing_def = owned_endpoint_of(endpoints[idx].first, endpoints[idx].second);
    if (shared::endpoint_def_equivalent(existing_def, def)) return SchemaMergeDecision::Unchanged;
    OwnedEndpointDefinition merged = shared::merge_endpoint_metadata(existing_def, def);
    if (!shared::endpoint_def_equivalent(existing_def, merged)) {
        endpoints[idx] = std::make_pair(merged.id, endpoint_meta_of(merged));
        sort_endpoints(endpoints);
        next_endpoint_id = std::max(next_endpoint_id, saturating_add1(merged.id.value));
        return SchemaMergeDecision::ReplacedLocal;
    }
    return SchemaMergeDecision::KeptLocal;
}

SchemaMergeDecision Registry::merge_type_definition(OwnedDataTypeDefinition def) {
    std::optional<size_t> id_match, name_match;
    for (size_t i = 0; i < types.size(); ++i) {
        if (!id_match && types[i].first == def.id) id_match = i;
        if (!name_match && types[i].second.name == std::string_view(def.name)) name_match = i;
    }
    std::optional<size_t> conflict;
    if (id_match && name_match && *id_match != *name_match) {
        conflict = std::min(*id_match, *name_match);
    } else if (id_match) {
        conflict = id_match;
    } else if (name_match) {
        conflict = name_match;
    }
    if (!conflict) {
        next_type_id = std::max(next_type_id, saturating_add1(def.id.value));
        types.emplace_back(def.id, message_meta_of(def));
        sort_types(types);
        return SchemaMergeDecision::Added;
    }
    size_t idx = *conflict;
    OwnedDataTypeDefinition existing_def = owned_type_of(types[idx].first, types[idx].second);
    if (shared::type_def_equivalent(existing_def, def)) return SchemaMergeDecision::Unchanged;
    OwnedDataTypeDefinition merged = shared::merge_type_metadata(existing_def, def);
    if (!shared::type_def_equivalent(existing_def, merged)) {
        types[idx] = std::make_pair(merged.id, message_meta_of(merged));
        sort_types(types);
        next_type_id = std::max(next_type_id, saturating_add1(merged.id.value));
        return SchemaMergeDecision::ReplacedLocal;
    }
    return SchemaMergeDecision::KeptLocal;
}

}  // namespace sedsnet::config

#endif  // SEDSNET_FEATURE_STD
