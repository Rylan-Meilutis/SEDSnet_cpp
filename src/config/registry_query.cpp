// Port of src/config/registry_query.rs: hosted registry lookups, export,
// fingerprinting and removal.
#include "config/registry.hpp"

#if SEDSNET_FEATURE_STD

#include <algorithm>

namespace sedsnet::config {

namespace {

OwnedEndpointDefinition owned_endpoint(DataEndpoint id, const EndpointMeta& meta) {
    return OwnedEndpointDefinition{id, meta.name.to_string(), meta.description.to_string(), meta.link_local_only};
}

OwnedDataTypeDefinition owned_type(DataType id, const MessageMeta& meta) {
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

}  // namespace

OwnedRuntimeSchemaSnapshot export_schema() {
    auto reg = registry_lock();
    OwnedRuntimeSchemaSnapshot out;
    for (const auto& [id, meta] : reg->endpoints) out.endpoints.push_back(owned_endpoint(id, meta));
    for (const auto& [id, meta] : reg->types) out.types.push_back(owned_type(id, meta));
    return out;
}

std::vector<OwnedEndpointDefinition> known_endpoints() { return export_schema().endpoints; }

std::vector<OwnedDataTypeDefinition> known_data_types() { return export_schema().types; }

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
        // std builds do not fold the e2e policy in (embedded builds do).
        for (const auto& ep : ty.endpoints) h = hash_u32(h, ep.value);
    }
    return h;
}

size_t schema_bytes_used() {
    static std::atomic<uint64_t> CACHED{UINT64_MAX};
    uint32_t generation = schema_generation();
    uint64_t cached = CACHED.load(std::memory_order_acquire);
    if (cached != UINT64_MAX && static_cast<uint32_t>(cached >> 32) == generation) {
        return static_cast<size_t>(cached & 0xFFFFFFFFull);
    }
    size_t bytes = 0;
    if (auto view = registry_if_initialized()) {
        std::lock_guard<std::mutex> lk(*view->mutex);
        bytes = view->registry->schema_byte_cost();
    }
    if (static_cast<uint64_t>(bytes) <= UINT32_MAX && bytes != UINT32_MAX) {
        CACHED.store((static_cast<uint64_t>(generation) << 32) | static_cast<uint64_t>(bytes),
                     std::memory_order_release);
    }
    return bytes;
}

bool endpoint_exists(DataEndpoint ep) {
    auto reg = registry_lock();
    return std::any_of(reg->endpoints.begin(), reg->endpoints.end(), [&](const auto& e) { return e.first == ep; });
}

bool data_type_exists(DataType ty) {
    auto reg = registry_lock();
    return std::any_of(reg->types.begin(), reg->types.end(), [&](const auto& e) { return e.first == ty; });
}

EndpointMeta get_endpoint_meta(DataEndpoint endpoint_type) {
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->endpoints) {
        if (id == endpoint_type) return meta;
    }
    return EndpointMeta{SharedStr("UNKNOWN_ENDPOINT"), SharedStr(""), false};
}

std::optional<MessageMeta> try_get_message_meta(DataType data_type) {
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->types) {
        if (id == data_type) return meta;
    }
    return std::nullopt;
}

MessageMeta get_message_meta(DataType data_type) {
    if (auto meta = try_get_message_meta(data_type)) return *meta;
    MessageMeta meta;
    meta.name = SharedStr("UNKNOWN_TYPE");
    meta.description = SharedStr("");
    meta.element = MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data);
    meta.reliable = ReliableMode::None;
    meta.priority = 0;
    meta.e2e_encryption = E2eEncryptionPolicy::PreferOff;
    return meta;
}

uint32_t max_endpoint_id() {
    auto reg = registry_lock();
    uint32_t max = 0;
    for (const auto& e : reg->endpoints) max = std::max(max, e.first.value);
    return max;
}

uint32_t max_data_type_id() {
    auto reg = registry_lock();
    uint32_t max = 0;
    for (const auto& t : reg->types) max = std::max(max, t.first.value);
    return max;
}

std::optional<OwnedEndpointDefinition> endpoint_definition(DataEndpoint ep) {
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->endpoints) {
        if (id == ep) return owned_endpoint(id, meta);
    }
    return std::nullopt;
}

std::optional<OwnedDataTypeDefinition> data_type_definition(DataType ty) {
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->types) {
        if (id == ty) return owned_type(id, meta);
    }
    return std::nullopt;
}

std::optional<OwnedEndpointDefinition> endpoint_definition_by_name(std::string_view name) {
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->endpoints) {
        if (meta.name == name) return owned_endpoint(id, meta);
    }
    return std::nullopt;
}

std::optional<OwnedDataTypeDefinition> data_type_definition_by_name(std::string_view name) {
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->types) {
        if (meta.name == name) return owned_type(id, meta);
    }
    return std::nullopt;
}

Result<bool> remove_endpoint(DataEndpoint ep) {
    if (shared::is_internal_endpoint(ep)) return Err(TelemetryError::BadArg());
    auto reg = registry_lock();
    Registry& r = reg.mut();
    size_t before = r.endpoints.size();
    r.endpoints.erase(std::remove_if(r.endpoints.begin(), r.endpoints.end(),
                                     [&](const auto& e) { return e.first == ep; }),
                      r.endpoints.end());
    if (r.endpoints.size() == before) return false;
    Registry& r2 = reg.mut();
    r2.types.erase(std::remove_if(r2.types.begin(), r2.types.end(),
                                  [&](const auto& t) {
                                      return std::find(t.second.endpoints.begin(), t.second.endpoints.end(), ep) !=
                                             t.second.endpoints.end();
                                  }),
                   r2.types.end());
    return true;
}

Result<bool> remove_endpoint_by_name(std::string_view name) {
    if (auto def = endpoint_definition_by_name(name)) return remove_endpoint(def->id);
    return false;
}

Result<bool> remove_data_type(DataType ty) {
    if (shared::is_internal_data_type(ty)) return Err(TelemetryError::BadArg());
    auto reg = registry_lock();
    Registry& r = reg.mut();
    size_t before = r.types.size();
    r.types.erase(std::remove_if(r.types.begin(), r.types.end(), [&](const auto& t) { return t.first == ty; }),
                  r.types.end());
    return r.types.size() != before;
}

Result<bool> remove_data_type_by_name(std::string_view name) {
    if (auto def = data_type_definition_by_name(name)) return remove_data_type(def->id);
    return false;
}

}  // namespace sedsnet::config

#endif  // SEDSNET_FEATURE_STD
