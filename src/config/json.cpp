// Port of src/config/json.rs: JSON schema seeding.
//
// Upstream deserializes with serde derive + serde_json; the typed readers
// below reproduce those derive semantics on json::JsonParser: struct
// fields may arrive as a JSON object (any order; duplicates rejected;
// `Option` fields missing => None; unknown fields ignored, or rejected for
// `JsonType`'s `deny_unknown_fields`) or as a JSON array in declaration
// order (fields without `#[serde(default)]` required, no extra elements);
// `JsonElement` is internally tagged by "kind"; `ReliableMode` accepts
// "Off"/"Ordered"/"Unordered" or the externally tagged `{"Ordered": null}`.
#include "config.hpp"
#include "config/registry.hpp"
#include "config/shared.hpp"
#include "json_value.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>

namespace sedsnet::config {

namespace {

using json::JsonNumber;
using json::JsonParser;
using json::JsonValue;

// ---------------------------------------------------------------------------
// serde model types
// ---------------------------------------------------------------------------

struct JsonEndpoint {
    std::optional<uint32_t> id;
    std::optional<std::string> rust;
    std::string name;
    std::optional<std::string> description;
    std::optional<bool> link_local_only;
    std::optional<std::string> broadcast_mode;
};

struct JsonElement {
    bool is_static = false;
    std::string data_type;
    std::optional<size_t> count;
};

struct JsonType {
    std::optional<uint32_t> id;
    std::optional<std::string> rust;
    std::string name;
    std::optional<std::string> description;
    std::string cls;
    JsonElement element;
    std::vector<std::string> endpoints;
    ReliableMode reliable = ReliableMode::None;
    std::optional<uint8_t> priority;
    std::optional<std::string> e2e_encryption;
};

struct JsonConfig {
    std::vector<JsonEndpoint> endpoints;
    std::vector<JsonType> types;
};

// ---------------------------------------------------------------------------
// Typed field readers
// ---------------------------------------------------------------------------

bool read_uint(JsonParser& p, uint64_t max, uint64_t& out) {
    int c = p.peek_ws();
    if (c != '-' && !(c >= '0' && c <= '9')) return false;  // invalid type
    JsonNumber n;
    if (!p.parse_number(n)) return false;
    if (n.kind != JsonNumber::Kind::U64 || n.u > max) return false;
    out = n.u;
    return true;
}

template <class T>
bool read_opt_uint(JsonParser& p, std::optional<T>& out) {
    if (p.peek_ws() == 'n') {
        out.reset();
        return p.parse_null();
    }
    uint64_t v = 0;
    if (!read_uint(p, std::numeric_limits<T>::max(), v)) return false;
    out = static_cast<T>(v);
    return true;
}

bool read_opt_string(JsonParser& p, std::optional<std::string>& out) {
    if (p.peek_ws() == 'n') {
        out.reset();
        return p.parse_null();
    }
    std::string s;
    if (!p.parse_string(s)) return false;
    out = std::move(s);
    return true;
}

bool read_opt_bool(JsonParser& p, std::optional<bool>& out) {
    if (p.peek_ws() == 'n') {
        out.reset();
        return p.parse_null();
    }
    bool b = false;
    if (!p.parse_bool(b)) return false;
    out = b;
    return true;
}

bool read_string_vec(JsonParser& p, std::vector<std::string>& out) {
    if (p.peek_ws() != '[') return false;
    if (!p.enter()) return false;
    p.eat();
    bool first = true;
    while (true) {
        int next = p.array_next(first);
        if (next < 0) return false;
        if (next == 0) break;
        first = false;
        std::string s;
        if (!p.parse_string(s)) return false;
        out.push_back(std::move(s));
    }
    p.leave();
    return true;
}

bool reliable_from_name(std::string_view name, ReliableMode& out) {
    if (name == "Off") {
        out = ReliableMode::None;
    } else if (name == "Ordered") {
        out = ReliableMode::Ordered;
    } else if (name == "Unordered") {
        out = ReliableMode::Unordered;
    } else {
        return false;
    }
    return true;
}

bool read_reliable(JsonParser& p, ReliableMode& out) {
    int c = p.peek_ws();
    if (c == '"') {
        std::string name;
        return p.parse_string(name) && reliable_from_name(name, out);
    }
    if (c == '{') {
        if (!p.enter()) return false;
        p.eat();
        std::string name;
        if (p.object_next(true, name) != 1) return false;
        if (!reliable_from_name(name, out)) return false;
        if (!p.parse_null()) return false;  // unit variant
        if (p.peek_ws() != '}') return false;
        p.eat();
        p.leave();
        return true;
    }
    return false;
}

// Content -> field conversions (internally tagged enum fields).
bool content_string(const JsonValue& v, std::string& out) {
    if (v.kind != JsonValue::Kind::String) return false;
    out = v.s;
    return true;
}

bool content_opt_usize(const JsonValue& v, std::optional<size_t>& out) {
    if (v.kind == JsonValue::Kind::Null) {
        out.reset();
        return true;
    }
    if (v.kind != JsonValue::Kind::U64) return false;
    if (v.u > std::numeric_limits<size_t>::max()) return false;
    out = static_cast<size_t>(v.u);
    return true;
}

bool element_from_fields(bool is_static, const std::vector<std::pair<std::string, JsonValue>>& fields,
                         JsonElement& out) {
    out.is_static = is_static;
    bool have_data_type = false;
    bool have_count = false;
    for (const auto& [key, value] : fields) {
        if (key == "data_type") {
            if (have_data_type) return false;  // duplicate field
            have_data_type = true;
            if (!content_string(value, out.data_type)) return false;
        } else if (is_static && key == "count") {
            if (have_count) return false;
            have_count = true;
            if (!content_opt_usize(value, out.count)) return false;
        }
        // other keys: ignored
    }
    return have_data_type;
}

bool read_element(JsonParser& p, JsonElement& out) {
    JsonValue content;
    if (!p.parse_content(content)) return false;
    auto variant = [](const std::string& tag, bool& is_static) {
        if (tag == "Static") {
            is_static = true;
            return true;
        }
        if (tag == "Dynamic") {
            is_static = false;
            return true;
        }
        return false;
    };
    if (content.kind == JsonValue::Kind::Object) {
        std::optional<std::string> tag;
        std::vector<std::pair<std::string, JsonValue>> rest;
        for (auto& [key, value] : content.object) {
            if (key == "kind") {
                if (tag.has_value()) return false;  // duplicate field `kind`
                if (value.kind != JsonValue::Kind::String) return false;
                tag = value.s;
                // The tag is deserialized as the variant identifier at once.
                bool ignored = false;
                if (!variant(*tag, ignored)) return false;
            } else {
                rest.emplace_back(key, std::move(value));
            }
        }
        if (!tag) return false;  // missing field `kind`
        bool is_static = false;
        variant(*tag, is_static);
        return element_from_fields(is_static, rest, out);
    }
    if (content.kind == JsonValue::Kind::Array) {
        if (content.array.empty()) return false;
        const JsonValue& tag = content.array[0];
        if (tag.kind != JsonValue::Kind::String) return false;
        bool is_static = false;
        if (!variant(tag.s, is_static)) return false;
        out.is_static = is_static;
        size_t fields = is_static ? 2 : 1;
        if (content.array.size() != 1 + fields) return false;  // invalid length
        if (!content_string(content.array[1], out.data_type)) return false;
        if (is_static && !content_opt_usize(content.array[2], out.count)) return false;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Struct readers
// ---------------------------------------------------------------------------

/// Reads `[a, b, ...]`-form struct fields: `field(i)` reads field i when an
/// element is present, `missing(i)` decides whether a missing field is allowed
/// (it has `#[serde(default)]`).
template <class ReadField, class DefaultOk>
bool read_struct_seq(JsonParser& p, size_t field_count, ReadField&& field, DefaultOk&& default_ok) {
    if (!p.enter()) return false;
    p.eat();
    bool exhausted = false;
    bool first = true;
    for (size_t i = 0; i < field_count; ++i) {
        if (!exhausted) {
            int next = p.array_next(first);
            if (next < 0) return false;
            if (next == 0) {
                exhausted = true;
            } else {
                first = false;
                if (!field(i)) return false;
                continue;
            }
        }
        if (!default_ok(i)) return false;  // invalid length
    }
    if (!exhausted) {
        // `end_seq`: no further elements.
        if (p.array_next(first) != 0) return false;
    }
    p.leave();
    return true;
}

bool read_endpoint(JsonParser& p, JsonEndpoint& out) {
    int c = p.peek_ws();
    if (c == '[') {
        // id, rust, name, description, link_local_only, broadcast_mode
        return read_struct_seq(
            p, 6,
            [&](size_t i) {
                switch (i) {
                    case 0: return read_opt_uint(p, out.id);
                    case 1: return read_opt_string(p, out.rust);
                    case 2: return p.parse_string(out.name);
                    case 3: return read_opt_string(p, out.description);
                    case 4: return read_opt_bool(p, out.link_local_only);
                    default: return read_opt_string(p, out.broadcast_mode);
                }
            },
            [](size_t i) { return i != 1 && i != 2; });
    }
    if (c != '{') return false;
    if (!p.enter()) return false;
    p.eat();
    bool seen[6] = {};
    bool first = true;
    while (true) {
        std::string key;
        int next = p.object_next(first, key);
        if (next < 0) return false;
        if (next == 0) break;
        first = false;
        int field = -1;
        if (key == "id") field = 0;
        else if (key == "rust") field = 1;
        else if (key == "name") field = 2;
        else if (key == "description" || key == "doc") field = 3;
        else if (key == "link_local_only") field = 4;
        else if (key == "broadcast_mode") field = 5;
        if (field < 0) {
            if (!p.ignore_value()) return false;
            continue;
        }
        if (seen[field]) return false;  // duplicate field
        seen[field] = true;
        bool ok = false;
        switch (field) {
            case 0: ok = read_opt_uint(p, out.id); break;
            case 1: ok = read_opt_string(p, out.rust); break;
            case 2: ok = p.parse_string(out.name); break;
            case 3: ok = read_opt_string(p, out.description); break;
            case 4: ok = read_opt_bool(p, out.link_local_only); break;
            default: ok = read_opt_string(p, out.broadcast_mode); break;
        }
        if (!ok) return false;
    }
    p.leave();
    return seen[2];  // `name` is required
}

bool read_type(JsonParser& p, JsonType& out) {
    // Field order: id, rust, name, description, class, element, endpoints,
    // reliable, priority, e2e_encryption.
    auto read_field = [&](size_t i) -> bool {
        switch (i) {
            case 0: return read_opt_uint(p, out.id);
            case 1: return read_opt_string(p, out.rust);
            case 2: return p.parse_string(out.name);
            case 3: return read_opt_string(p, out.description);
            case 4: return p.parse_string(out.cls);
            case 5: return read_element(p, out.element);
            case 6: return read_string_vec(p, out.endpoints);
            case 7: return read_reliable(p, out.reliable);
            case 8: return read_opt_uint(p, out.priority);
            default: return read_opt_string(p, out.e2e_encryption);
        }
    };
    int c = p.peek_ws();
    if (c == '[') {
        return read_struct_seq(p, 10, read_field, [](size_t i) { return i == 0 || i == 3 || i == 8 || i == 9; });
    }
    if (c != '{') return false;
    if (!p.enter()) return false;
    p.eat();
    bool seen[10] = {};
    bool first = true;
    while (true) {
        std::string key;
        int next = p.object_next(first, key);
        if (next < 0) return false;
        if (next == 0) break;
        first = false;
        int field = -1;
        if (key == "id") field = 0;
        else if (key == "rust") field = 1;
        else if (key == "name") field = 2;
        else if (key == "description" || key == "doc") field = 3;
        else if (key == "class") field = 4;
        else if (key == "element") field = 5;
        else if (key == "endpoints") field = 6;
        else if (key == "reliable") field = 7;
        else if (key == "priority") field = 8;
        else if (key == "e2e_encryption") field = 9;
        if (field < 0) return false;  // deny_unknown_fields
        if (seen[field]) return false;
        seen[field] = true;
        if (!read_field(static_cast<size_t>(field))) return false;
    }
    p.leave();
    // Required: name, class, element, endpoints, reliable.
    return seen[2] && seen[4] && seen[5] && seen[6] && seen[7];
}

template <class T, class Read>
bool read_vec(JsonParser& p, std::vector<T>& out, Read&& read) {
    if (p.peek_ws() != '[') return false;
    if (!p.enter()) return false;
    p.eat();
    bool first = true;
    while (true) {
        int next = p.array_next(first);
        if (next < 0) return false;
        if (next == 0) break;
        first = false;
        T item;
        if (!read(p, item)) return false;
        out.push_back(std::move(item));
    }
    p.leave();
    return true;
}

bool read_config(JsonParser& p, JsonConfig& out) {
    int c = p.peek_ws();
    if (c == '[') {
        return read_struct_seq(
            p, 2,
            [&](size_t i) {
                return i == 0 ? read_vec(p, out.endpoints, read_endpoint) : read_vec(p, out.types, read_type);
            },
            [](size_t) { return false; });
    }
    if (c != '{') return false;
    if (!p.enter()) return false;
    p.eat();
    bool seen[2] = {};
    bool first = true;
    while (true) {
        std::string key;
        int next = p.object_next(first, key);
        if (next < 0) return false;
        if (next == 0) break;
        first = false;
        if (key == "endpoints") {
            if (seen[0]) return false;
            seen[0] = true;
            if (!read_vec(p, out.endpoints, read_endpoint)) return false;
        } else if (key == "types") {
            if (seen[1]) return false;
            seen[1] = true;
            if (!read_vec(p, out.types, read_type)) return false;
        } else if (!p.ignore_value()) {
            return false;
        }
    }
    p.leave();
    return seen[0] && seen[1];
}

// ---------------------------------------------------------------------------
// Value parsers (json.rs)
// ---------------------------------------------------------------------------

Result<E2eEncryptionPolicy> parse_e2e_encryption_policy(const std::optional<std::string>& raw) {
    std::string_view v = raw ? std::string_view(*raw) : std::string_view("PreferOff");
    if (v == "PreferOff" || v == "prefer_off" || v == "off" || v == "false") return E2eEncryptionPolicy::PreferOff;
    if (v == "PreferOn" || v == "prefer_on" || v == "preferred" || v == "true") return E2eEncryptionPolicy::PreferOn;
    if (v == "RequireOn" || v == "require_on" || v == "required") return E2eEncryptionPolicy::RequireOn;
    return Err(TelemetryError::BadArg());
}

Result<MessageClass> parse_message_class(std::string_view s) {
    if (s == "Data") return MessageClass::Data;
    if (s == "Error") return MessageClass::Error;
    if (s == "Warning") return MessageClass::Warning;
    return Err(TelemetryError::BadArg());
}

Result<MessageDataType> parse_message_data_type(std::string_view s) {
    static constexpr std::pair<std::string_view, MessageDataType> kTypes[] = {
        {"Float64", MessageDataType::Float64}, {"Float32", MessageDataType::Float32},
        {"UInt8", MessageDataType::UInt8},     {"UInt16", MessageDataType::UInt16},
        {"UInt32", MessageDataType::UInt32},   {"UInt64", MessageDataType::UInt64},
        {"UInt128", MessageDataType::UInt128}, {"Int8", MessageDataType::Int8},
        {"Int16", MessageDataType::Int16},     {"Int32", MessageDataType::Int32},
        {"Int64", MessageDataType::Int64},     {"Int128", MessageDataType::Int128},
        {"Bool", MessageDataType::Bool},       {"String", MessageDataType::String},
        {"Binary", MessageDataType::Binary},   {"NoData", MessageDataType::NoData},
    };
    for (const auto& [name, dt] : kTypes) {
        if (s == name) return dt;
    }
    return Err(TelemetryError::BadArg());
}

Result<MessageElement> element_of(const JsonElement& element, MessageClass cls) {
    SEDS_TRY_ASSIGN(MessageDataType dt, parse_message_data_type(element.data_type));
    if (element.is_static) return MessageElement::Static(element.count.value_or(1), dt, cls);
    return MessageElement::Dynamic(dt, cls);
}

Result<OwnedRuntimeSchemaSnapshot> json_config_to_snapshot(JsonConfig cfg, bool link_local_overlay) {
    std::vector<std::pair<std::string, DataEndpoint>> endpoint_ids;
    OwnedRuntimeSchemaSnapshot snapshot;
    snapshot.endpoints.reserve(cfg.endpoints.size());
    for (auto& ep : cfg.endpoints) {
        std::string rust_name = ep.rust ? *ep.rust : ep.name;
        bool link_local = link_local_overlay || ep.link_local_only.value_or(false) ||
                          (ep.broadcast_mode && *ep.broadcast_mode == "Never");
        auto resolved = schema_identity::resolve_endpoint(ep.name, ep.id);
        if (resolved.is_err()) return Err(TelemetryError::BadArg());
        DataEndpoint id(resolved.id);
        snapshot.endpoints.push_back(
            OwnedEndpointDefinition{id, ep.name, ep.description.value_or(std::string()), link_local});
        for (const std::string& alias : {rust_name, snapshot.endpoints.back().name}) {
            for (const auto& [known, known_id] : endpoint_ids) {
                if (known == alias && known_id != id) return Err(TelemetryError::BadArg());
            }
            endpoint_ids.emplace_back(alias, id);
        }
    }
    snapshot.types.reserve(cfg.types.size());
    for (auto& ty : cfg.types) {
        std::vector<DataEndpoint> endpoints_for_type;
        for (const auto& name : ty.endpoints) {
            std::optional<DataEndpoint> found;
            for (const auto& [ep_name, id] : endpoint_ids) {
                if (ep_name == name) {
                    found = id;
                    break;
                }
            }
            endpoints_for_type.push_back(found ? *found : DataEndpoint::identity(name));
        }
        auto resolved = schema_identity::resolve_type(ty.name, ty.id);
        if (resolved.is_err()) return Err(TelemetryError::BadArg());
        SEDS_TRY_ASSIGN(MessageClass cls, parse_message_class(ty.cls));
        SEDS_TRY_ASSIGN(MessageElement element, element_of(ty.element, cls));
        OwnedDataTypeDefinition def;
        def.id = DataType(resolved.id);
        def.name = ty.name;
        def.description = ty.description.value_or(std::string());
        def.element = element;
        def.endpoints = std::move(endpoints_for_type);
        def.reliable = ty.reliable;
        def.priority = ty.priority.value_or(0);
        SEDS_TRY_ASSIGN(def.e2e_encryption, parse_e2e_encryption_policy(ty.e2e_encryption));
        snapshot.types.push_back(std::move(def));
    }
    SEDS_TRY(shared::validate_schema_identities(snapshot, false));
    return snapshot;
}

#if SEDSNET_FEATURE_STD

size_t schema_json_max_input_bytes(size_t max_schema_bytes) {
    return std::max(tuning_detail::saturating_mul(max_schema_bytes, SCHEMA_JSON_INPUT_MULTIPLIER),
                    SCHEMA_JSON_CHUNK_BYTES);
}

/// `StreamingSchemaState`.
struct StreamingSchemaState {
    Registry& reg;
    std::vector<std::pair<std::string, DataEndpoint>> aliases;
    size_t alias_bytes = 0;
    std::vector<DataEndpoint> added_endpoints;
    std::vector<DataType> added_types;
    std::vector<DataType> seen_types;
    uint32_t initial_next_endpoint_id;
    uint32_t initial_next_type_id;
    bool link_local_overlay;
    size_t max_schema_bytes;
    bool saw_endpoints = false;
    bool saw_types = false;
    std::optional<TelemetryError> error;

    Result<void> ensure_budget(size_t additional) const {
        if (tuning_detail::saturating_add(tuning_detail::saturating_add(reg.schema_byte_cost(), alias_bytes),
                                          additional) > max_schema_bytes) {
            return Err(TelemetryError::PacketTooLarge("Schema exceeds maximum shared queue budget"));
        }
        return Ok();
    }

    Result<void> add_endpoint(JsonEndpoint ep) {
        std::string rust_name = ep.rust ? *ep.rust : ep.name;
        for (const auto& [alias, id] : aliases) {
            if (alias == rust_name || alias == ep.name) return Err(TelemetryError::BadArg());
        }
        auto resolved = schema_identity::resolve_endpoint(ep.name, ep.id);
        if (resolved.is_err()) return Err(TelemetryError::BadArg());
        DataEndpoint id(resolved.id);
        bool existed = std::any_of(reg.endpoints.begin(), reg.endpoints.end(),
                                   [&](const auto& e) { return e.first == id; });
        std::string description = ep.description.value_or(std::string());
        size_t retained = existed ? 0 : shared::endpoint_schema_byte_cost(ep.name.size(), description.size());
        SEDS_TRY(ensure_budget(tuning_detail::saturating_add(retained, rust_name.size())));
        SEDS_TRY(reg.register_owned_endpoint(OwnedEndpointDefinition{
            id, ep.name, description,
            link_local_overlay || ep.link_local_only.value_or(false) ||
                (ep.broadcast_mode && *ep.broadcast_mode == "Never")}));
        if (!existed) added_endpoints.push_back(id);
        std::string canonical_name;
        for (const auto& [known, meta] : reg.endpoints) {
            if (known == id) {
                canonical_name = meta.name.to_string();
                break;
            }
        }
        for (const std::string& alias : {rust_name, canonical_name}) {
            for (const auto& [known, known_id] : aliases) {
                if (known == alias && known_id != id) return Err(TelemetryError::BadArg());
            }
            bool present = std::any_of(aliases.begin(), aliases.end(), [&](const auto& a) { return a.first == alias; });
            if (!present) {
                SEDS_TRY(ensure_budget(alias.size()));
                alias_bytes = tuning_detail::saturating_add(alias_bytes, alias.size());
                aliases.emplace_back(alias, id);
            }
        }
        return Ok();
    }

    Result<void> add_type(JsonType ty) {
        std::vector<DataEndpoint> endpoints;
        for (const auto& name : ty.endpoints) {
            std::optional<DataEndpoint> found;
            for (const auto& [alias, id] : aliases) {
                if (alias == name) {
                    found = id;
                    break;
                }
            }
            if (!found) {
                for (const auto& [id, meta] : reg.endpoints) {
                    if (meta.name == std::string_view(name)) {
                        found = id;
                        break;
                    }
                }
            }
            endpoints.push_back(found ? *found : DataEndpoint::identity(name));
        }
        auto resolved = schema_identity::resolve_type(ty.name, ty.id);
        if (resolved.is_err()) return Err(TelemetryError::BadArg());
        DataType id(resolved.id);
        if (std::find(seen_types.begin(), seen_types.end(), id) != seen_types.end()) {
            return Err(TelemetryError::BadArg());
        }
        SEDS_TRY(ensure_budget(sizeof(DataType)));
        alias_bytes = tuning_detail::saturating_add(alias_bytes, sizeof(DataType));
        seen_types.push_back(id);
        bool existed =
            std::any_of(reg.types.begin(), reg.types.end(), [&](const auto& t) { return t.first == id; });
        std::string description = ty.description.value_or(std::string());
        if (!existed) {
            SEDS_TRY(ensure_budget(shared::type_schema_byte_cost(ty.name.size(), description.size(), endpoints.size())));
        }
        SEDS_TRY_ASSIGN(MessageClass cls, parse_message_class(ty.cls));
        SEDS_TRY_ASSIGN(MessageElement element, element_of(ty.element, cls));
        OwnedDataTypeDefinition def;
        def.id = id;
        def.name = ty.name;
        def.description = description;
        def.element = element;
        def.endpoints = std::move(endpoints);
        def.reliable = ty.reliable;
        def.priority = ty.priority.value_or(0);
        SEDS_TRY_ASSIGN(def.e2e_encryption, parse_e2e_encryption_policy(ty.e2e_encryption));
        SEDS_TRY(reg.register_owned_type(std::move(def)));
        if (!existed) added_types.push_back(id);
        return Ok();
    }

    void rollback() {
        reg.types.erase(std::remove_if(reg.types.begin(), reg.types.end(),
                                       [&](const auto& t) {
                                           return std::find(added_types.begin(), added_types.end(), t.first) !=
                                                  added_types.end();
                                       }),
                        reg.types.end());
        reg.endpoints.erase(std::remove_if(reg.endpoints.begin(), reg.endpoints.end(),
                                           [&](const auto& e) {
                                               return std::find(added_endpoints.begin(), added_endpoints.end(),
                                                                e.first) != added_endpoints.end();
                                           }),
                            reg.endpoints.end());
        reg.next_endpoint_id = initial_next_endpoint_id;
        reg.next_type_id = initial_next_type_id;
    }
};

/// The serde-driven visit of `register_schema_json_reader_into`: `false` on
/// any deserialization error (`state.error` set when a registration failed).
bool stream_schema(JsonParser& p, StreamingSchemaState& state) {
    if (p.peek_ws() != '{') return false;
    if (!p.enter()) return false;
    p.eat();
    bool first = true;
    while (true) {
        std::string key;
        int next = p.object_next(first, key);
        if (next < 0) return false;
        if (next == 0) break;
        first = false;
        if (key == "endpoints") {
            state.saw_endpoints = true;
            if (p.peek_ws() != '[') return false;
            if (!p.enter()) return false;
            p.eat();
            bool first_ep = true;
            while (true) {
                int more = p.array_next(first_ep);
                if (more < 0) return false;
                if (more == 0) break;
                first_ep = false;
                JsonEndpoint endpoint;
                if (!read_endpoint(p, endpoint)) return false;
                auto added = state.add_endpoint(std::move(endpoint));
                if (added.is_err()) {
                    state.error = std::move(added).error();
                    return false;
                }
            }
            p.leave();
        } else if (key == "types") {
            if (!state.saw_endpoints) {
                state.error = TelemetryError::BadArg();  // endpoints must precede types
                return false;
            }
            state.saw_types = true;
            if (p.peek_ws() != '[') return false;
            if (!p.enter()) return false;
            p.eat();
            bool first_ty = true;
            while (true) {
                int more = p.array_next(first_ty);
                if (more < 0) return false;
                if (more == 0) break;
                first_ty = false;
                JsonType ty;
                if (!read_type(p, ty)) return false;
                auto added = state.add_type(std::move(ty));
                if (added.is_err()) {
                    state.error = std::move(added).error();
                    return false;
                }
            }
            p.leave();
        } else if (!p.ignore_value()) {
            return false;
        }
    }
    p.leave();
    return true;
}

#endif  // SEDSNET_FEATURE_STD

}  // namespace

#if SEDSNET_FEATURE_STD

Result<void> register_schema_json_str(std::string_view json) {
    return register_schema_json_bytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(json.data()), json.size()));
}

Result<void> register_schema_json_bytes(std::span<const uint8_t> json) {
    return register_schema_json_bytes_with_budget(json, MAX_QUEUE_BUDGET);
}

Result<void> register_schema_json_bytes_with_budget(std::span<const uint8_t> json, size_t max_schema_bytes) {
    size_t max_input_bytes = schema_json_max_input_bytes(max_schema_bytes);
    if (json.size() > max_input_bytes) {
        return Err(TelemetryError::PacketTooLarge("Schema JSON exceeds bounded input size"));
    }
    auto reg = registry_lock();
    return register_schema_json_reader_into(reg.mut(), json, false, max_schema_bytes);
}

Result<void> register_schema_json_file(const std::string& path) {
    return register_schema_json_file_with_budget(path, MAX_QUEUE_BUDGET);
}

Result<void> register_schema_json_file_with_budget(const std::string& path, size_t max_schema_bytes) {
    auto reg = registry_lock();
    return register_schema_json_file_into(reg.mut(), path, false, max_schema_bytes, SCHEMA_JSON_CHUNK_BYTES);
}

Result<void> register_schema_json_path(std::string_view path) { return register_schema_json_file(std::string(path)); }

Result<void> register_schema_json_reader_into(Registry& reg, std::span<const uint8_t> json, bool link_local_overlay,
                                              size_t max_schema_bytes) {
    StreamingSchemaState state{reg, {}, 0, {}, {}, {}, reg.next_endpoint_id, reg.next_type_id,
                               link_local_overlay, max_schema_bytes, false, false, std::nullopt};
    JsonParser parser(json);
    bool parsed = stream_schema(parser, state) && parser.at_end();
    if (!parsed || !state.saw_endpoints || !state.saw_types) {
        TelemetryError err = state.error ? std::move(*state.error) : TelemetryError::Unpack("schema json");
        state.rollback();
        return Err(std::move(err));
    }
    return Ok();
}

Result<void> register_schema_json_file_into(Registry& reg, const std::string& path, bool link_local_overlay,
                                            size_t max_schema_bytes, size_t chunk_bytes) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return Err(TelemetryError::Io("schema json file"));
    size_t max_input_bytes = schema_json_max_input_bytes(max_schema_bytes);
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return Err(TelemetryError::Io("schema json metadata"));
    }
    long size = std::ftell(file);
    if (size < 0) {
        std::fclose(file);
        return Err(TelemetryError::Io("schema json metadata"));
    }
    if (static_cast<uint64_t>(size) > static_cast<uint64_t>(max_input_bytes)) {
        std::fclose(file);
        return Err(TelemetryError::PacketTooLarge("Schema JSON exceeds bounded input size"));
    }
    std::fseek(file, 0, SEEK_SET);
    // Read at most max_input_bytes + 1 bytes in `chunk_bytes` steps (upstream
    // streams the same bounded input through a BufReader).
    std::vector<uint8_t> bytes;
    size_t limit = tuning_detail::saturating_add(max_input_bytes, 1);
    size_t chunk = std::max<size_t>(chunk_bytes, 1);
    std::vector<uint8_t> buf(chunk);
    while (bytes.size() < limit) {
        size_t want = std::min(chunk, limit - bytes.size());
        size_t got = std::fread(buf.data(), 1, want, file);
        if (got == 0) break;
        bytes.insert(bytes.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(got));
    }
    std::fclose(file);
    return register_schema_json_reader_into(reg, bytes, link_local_overlay, max_schema_bytes);
}

Result<void> register_owned_schema_snapshot_into(Registry& reg, OwnedRuntimeSchemaSnapshot snapshot) {
    for (auto& endpoint : snapshot.endpoints) SEDS_TRY(reg.register_owned_endpoint(std::move(endpoint)));
    for (auto& ty : snapshot.types) SEDS_TRY(reg.register_owned_type(std::move(ty)));
    return Ok();
}

void seed_test_schema(std::string_view schema_json, std::string_view ipc_json) {
    static std::once_flag once;
    std::call_once(once, [&]() {
        (void)register_schema_json_str(schema_json);
        auto reg = registry_lock();
        (void)register_schema_json_reader_into(
            reg.mut(), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(ipc_json.data()), ipc_json.size()),
            true, MAX_QUEUE_BUDGET);
    });
}

#else  // embedded

Result<void> register_schema_json_str(std::string_view) { return Err(TelemetryError::BadArg()); }
Result<void> register_schema_json_bytes(std::span<const uint8_t>) { return Err(TelemetryError::BadArg()); }

#endif  // SEDSNET_FEATURE_STD

Result<OwnedRuntimeSchemaSnapshot> schema_snapshot_from_json_bytes(std::span<const uint8_t> json) {
    JsonParser parser(json);
    JsonConfig cfg;
    if (!read_config(parser, cfg) || !parser.at_end()) return Err(TelemetryError::Unpack("schema json"));
    return json_config_to_snapshot(std::move(cfg), false);
}

}  // namespace sedsnet::config
