// Port of src/c_api/schema.rs: runtime schema registration and
// endpoint/data type queries.
#include "../c_api.hpp"
#include "platform.hpp"

#include "../binding_options.hpp"

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace {

SedsEndpointInfo missing_endpoint_info(uint32_t id) {
    SedsEndpointInfo out{};
    out.exists = false;
    out.id = id;
    out.link_local_only = false;
    out.name = nullptr;
    out.name_len = 0;
    out.description = nullptr;
    out.description_len = 0;
    return out;
}

SedsDataTypeInfo missing_type_info(uint32_t id) {
    SedsDataTypeInfo out{};
    out.exists = false;
    out.id = id;
    out.is_static = false;
    out.element_count = 0;
    out.message_data_type = 0;
    out.message_class = 0;
    out.reliable = 0;
    out.priority = 0;
    out.e2e_encryption = 0;
    out.fixed_size = 0;
    out.endpoints = nullptr;
    out.num_endpoints = 0;
    out.name = nullptr;
    out.name_len = 0;
    out.description = nullptr;
    out.description_len = 0;
    return out;
}

SedsEndpointInfo endpoint_info(const config::OwnedEndpointDefinition& def) {
    // The registry keeps the shared name/description alive until the entry is
    // removed or replaced; the views point into those shared strings.
    const EndpointMeta meta = get_endpoint_meta(def.id);
    const std::string_view name = meta.name_ref();
    const std::string_view description = meta.description_ref();
    SedsEndpointInfo out{};
    out.exists = true;
    out.id = def.id.as_u32();
    out.link_local_only = def.link_local_only;
    out.name = name.data();
    out.name_len = name.size();
    out.description = description.data();
    out.description_len = description.size();
    return out;
}

}  // namespace

extern "C" SEDSNET_EXPORT int32_t seds_dtype_expected_size(uint32_t ty_u32) {
    auto ty = dtype_from_u32(ty_u32);
    if (ty.is_err()) return status_from_err(TelemetryError::InvalidType());
    if (auto sz = binding_options::fixed_payload_size_if_static(ty.value())) return static_cast<int32_t>(*sz);
    return 0;
}

extern "C" SEDSNET_EXPORT bool seds_endpoint_exists(uint32_t endpoint) { return config::endpoint_exists(DataEndpoint(endpoint)); }

extern "C" SEDSNET_EXPORT bool seds_dtype_exists(uint32_t ty) { return config::data_type_exists(DataType(ty)); }

/// Sets a type's signed scheduling class: < 0 urgent, >= 0 ordinary schema
/// order. Returns false when the urgent table is full.
extern "C" SEDSNET_EXPORT bool seds_dtype_set_scheduling_class(uint32_t ty, int8_t cls) {
    return set_type_scheduling_class(DataType(ty), cls);
}

/// Derive an order-independent identity without requiring local registration.
extern "C" SEDSNET_EXPORT SedsResult seds_endpoint_identity(const char* name, size_t name_len, uint32_t* out) {
    if (name == nullptr || name_len == 0 || out == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::InvalidUtf8()));
    *out = DataEndpoint::identity(*n).value;
    return as_seds_result(0);
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_identity(const char* name, size_t name_len, uint32_t* out) {
    if (name == nullptr || name_len == 0 || out == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::InvalidUtf8()));
    *out = DataType::identity(*n).value;
    return as_seds_result(0);
}

extern "C" SEDSNET_EXPORT SedsResult seds_endpoint_register(uint32_t endpoint, const char* name, size_t name_len, bool link_local_only) {
    if (name == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::Unpack("endpoint name")));
    auto r = config::register_endpoint_id(DataEndpoint(endpoint), *n, link_local_only);
    return as_seds_result(r.is_ok() ? 0 : status_from_err(r.error()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_endpoint_register_ex(uint32_t endpoint, const char* name, size_t name_len,
                                             const char* description, size_t description_len,
                                             bool link_local_only) {
    if (name == nullptr || (description == nullptr && description_len != 0)) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::Unpack("endpoint name")));
    std::string_view desc;
    if (description_len != 0) {
        auto d = utf8_arg(description, description_len);
        if (!d) return as_seds_result(status_from_err(TelemetryError::Unpack("endpoint description")));
        desc = *d;
    }
    auto r = config::register_endpoint_id_with_description(DataEndpoint(endpoint), *n, desc, link_local_only);
    return as_seds_result(r.is_ok() ? 0 : status_from_err(r.error()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_register_ex(uint32_t ty, const char* name, size_t name_len, const char* description,
                                          size_t description_len, bool is_static, size_t element_count,
                                          uint8_t message_data_type, uint8_t message_class, uint8_t reliable,
                                          uint8_t priority, const uint32_t* endpoints, size_t num_endpoints) {
    if (name == nullptr || (description == nullptr && description_len != 0) ||
        (num_endpoints > 0 && endpoints == nullptr)) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::Unpack("data type name")));
    std::string_view desc;
    if (description_len != 0) {
        auto d = utf8_arg(description, description_len);
        if (!d) return as_seds_result(status_from_err(TelemetryError::Unpack("data type description")));
        desc = *d;
    }
    auto data_type = config::message_data_type_from_code(message_data_type);
    if (!data_type) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto cls = config::message_class_from_code(message_class);
    if (!cls) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto rel = config::reliable_from_code(reliable);
    if (!rel) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto e2e = config::e2e_encryption_policy_from_code(0);
    if (!e2e) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    const MessageElement element =
        is_static ? MessageElement::Static(element_count, *data_type, *cls) : MessageElement::Dynamic(*data_type, *cls);
    std::vector<DataEndpoint> eps;
    eps.reserve(num_endpoints);
    for (size_t i = 0; i < num_endpoints; ++i) eps.emplace_back(endpoints[i]);
    auto r = config::register_data_type_id_with_description_and_e2e_encryption(DataType(ty), *n, desc, element, eps,
                                                                               *rel, priority, *e2e);
    return as_seds_result(r.is_ok() ? 0 : status_from_err(r.error()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_register(uint32_t ty, const char* name, size_t name_len, bool is_static,
                                       size_t element_count, uint8_t message_data_type, uint8_t message_class,
                                       uint8_t reliable, uint8_t priority, const uint32_t* endpoints,
                                       size_t num_endpoints) {
    return as_seds_result(seds_dtype_register_ex(ty, name, name_len, nullptr, 0, is_static, element_count, message_data_type,
                                  message_class, reliable, priority, endpoints, num_endpoints));
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_set_e2e_encryption_policy(uint32_t ty, uint8_t policy) {
    auto p = config::e2e_encryption_policy_from_code(policy);
    if (!p) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(ok_or_status(config::set_data_type_e2e_encryption_policy(DataType(ty), *p)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_schema_register_json_bytes(const uint8_t* json, size_t json_len) {
    if (json == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(ok_or_status(config::register_schema_json_bytes(byte_span(json, json_len))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_schema_register_json_file(const char* path, size_t path_len) {
    if (path == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto p = utf8_arg(path, path_len);
    if (!p) return as_seds_result(status_from_err(TelemetryError::Unpack("schema json path")));
#if SEDSNET_FEATURE_STD
    return as_seds_result(ok_or_status(config::register_schema_json_path(*p)));
#else
    return as_seds_result(status_from_err(TelemetryError::BadArg()));
#endif
}

extern "C" SEDSNET_EXPORT SedsResult seds_endpoint_get_info(uint32_t endpoint, SedsEndpointInfo* out) {
    if (out == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto def = config::endpoint_definition(DataEndpoint(endpoint));
    if (!def) {
        *out = missing_endpoint_info(endpoint);
        return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
    }
    *out = endpoint_info(*def);
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_endpoint_get_info_by_name(const char* name, size_t name_len, SedsEndpointInfo* out) {
    if (name == nullptr || out == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::Unpack("endpoint name")));
    auto def = config::endpoint_definition_by_name(*n);
    if (!def) {
        *out = missing_endpoint_info(0);
        return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
    }
    *out = endpoint_info(*def);
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_get_info(uint32_t ty, uint32_t* endpoints_out, size_t endpoints_cap,
                                       SedsDataTypeInfo* out) {
    if (out == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto meta = config::try_get_message_meta(DataType(ty));
    if (!meta) {
        *out = missing_type_info(ty);
        return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
    }
    const auto eps = meta->endpoints_ref();
    if (endpoints_out != nullptr) {
        if (eps.size() > endpoints_cap) return as_seds_result(status_from_err(TelemetryError::BadArg()));
        for (size_t idx = 0; idx < eps.size(); ++idx) endpoints_out[idx] = eps[idx].as_u32();
    }
    const MessageElement& el = meta->element;
    const bool is_static = el.is_static();
    const size_t count = is_static ? el.count : 0;
    const std::string_view name = meta->name_ref();
    const std::string_view description = meta->description_ref();
    SedsDataTypeInfo info{};
    info.exists = true;
    info.id = ty;
    info.is_static = is_static;
    info.element_count = count;
    info.message_data_type = config::message_data_type_code(el.data_type());
    info.message_class = config::message_class_code(el.message_type());
    info.reliable = config::reliable_code(meta->reliable);
    info.priority = meta->priority;
    info.e2e_encryption = config::e2e_encryption_policy_code(meta->e2e_encryption);
    info.fixed_size = binding_options::fixed_payload_size_if_static(DataType(ty)).value_or(0);
    info.endpoints = endpoints_out;
    info.num_endpoints = eps.size();
    info.name = name.data();
    info.name_len = name.size();
    info.description = description.data();
    info.description_len = description.size();
    *out = info;
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_get_info_by_name(const char* name, size_t name_len, uint32_t* endpoints_out,
                                               size_t endpoints_cap, SedsDataTypeInfo* out) {
    if (name == nullptr || out == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::Unpack("data type name")));
    auto ty = DataType::try_named(*n);
    if (!ty) {
        *out = missing_type_info(0);
        return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
    }
    return as_seds_result(seds_dtype_get_info(ty->as_u32(), endpoints_out, endpoints_cap, out));
}

extern "C" SEDSNET_EXPORT SedsResult seds_endpoint_remove(uint32_t endpoint) {
    auto r = config::remove_endpoint(DataEndpoint(endpoint));
    return as_seds_result(r.is_ok() ? 0 : status_from_err(r.error()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_endpoint_remove_by_name(const char* name, size_t name_len) {
    if (name == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::Unpack("endpoint name")));
    auto r = config::remove_endpoint_by_name(*n);
    return as_seds_result(r.is_ok() ? 0 : status_from_err(r.error()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_remove(uint32_t ty) {
    auto r = config::remove_data_type(DataType(ty));
    return as_seds_result(r.is_ok() ? 0 : status_from_err(r.error()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_dtype_remove_by_name(const char* name, size_t name_len) {
    if (name == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto n = utf8_arg(name, name_len);
    if (!n) return as_seds_result(status_from_err(TelemetryError::Unpack("data type name")));
    auto r = config::remove_data_type_by_name(*n);
    return as_seds_result(r.is_ok() ? 0 : status_from_err(r.error()));
}
