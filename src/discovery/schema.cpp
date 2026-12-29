// Port of src/discovery/schema.rs: schema discovery payloads (encoding,
// bounded decoding and change scanning).
#include <algorithm>

#include "discovery.hpp"
#include "macros.hpp"
#include "memory_admission.hpp"

namespace sedsnet::discovery {

using namespace codec;
using config::OwnedDataTypeDefinition;
using config::OwnedEndpointDefinition;
using config::OwnedRuntimeSchemaSnapshot;

namespace {

size_t remaining(std::span<const uint8_t> payload, size_t cursor) {
    return payload.size() > cursor ? payload.size() - cursor : 0;
}

size_t sat_add(size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; }
size_t sat_mul(size_t a, size_t b) { return (b != 0 && a > SIZE_MAX / b) ? SIZE_MAX : a * b; }

Result<Packet> schema_packet(std::string_view sender, uint64_t timestamp_ms, SharedSlice<uint8_t> payload) {
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    return Packet::make(DataType::DISCOVERY_SCHEMA, eps, sender, timestamp_ms, std::move(payload));
}

void push_element(std::vector<uint8_t>& payload, const MessageElement& element) {
    if (element.is_static()) {
        payload.push_back(0);
        push_le<uint32_t>(payload, static_cast<uint32_t>(element.count));
    } else {
        payload.push_back(1);
        push_le<uint32_t>(payload, 0);
    }
    payload.push_back(config::message_data_type_code(element.data_type()));
    payload.push_back(config::message_class_code(element.message_type()));
}

}  // namespace

Result<std::pair<bool, OwnedRuntimeSchemaSnapshot>> scan_schema_changes(std::span<const uint8_t> payload,
                                                                       bool retain) {
    OwnedRuntimeSchemaSnapshot changed;
    size_t cursor = 0;
    SEDS_TRY_ASSIGN(uint32_t version, read_u32(payload, cursor, "discovery schema version"));
    if (version != 3) return Err(TelemetryError::Unpack("discovery schema version"));

    SEDS_TRY_ASSIGN(uint32_t endpoint_count32, read_u32(payload, cursor, "discovery schema endpoint count"));
    size_t endpoint_count = endpoint_count32;
    if (endpoint_count > remaining(payload, cursor) / 13) {
        return Err(TelemetryError::Unpack("discovery schema endpoint count"));
    }
    bool all_known = true;
    for (size_t n = 0; n < endpoint_count; ++n) {
        SEDS_TRY_ASSIGN(uint32_t raw_id, read_u32(payload, cursor, "discovery schema endpoint id"));
        DataEndpoint id(raw_id);
        bool known = config::endpoint_exists(id);
        EndpointMeta meta = config::get_endpoint_meta(id);
        SEDS_TRY_ASSIGN(uint8_t flags, read_u8(payload, cursor, "discovery schema endpoint flags"));
        bool link_local_only = flags != 0;
        SEDS_TRY_ASSIGN(std::string_view name,
                        borrowed_schema_string(payload, cursor, "discovery schema endpoint name"));
        bool equivalent = known && meta.name.view() == name && (!link_local_only || meta.link_local_only);
        SEDS_TRY(skip_string(payload, cursor, "discovery schema endpoint description"));
        all_known = all_known && equivalent;
        if (retain && !equivalent) {
            size_t bytes = sat_add(name.size(), detail::OWNED_ENDPOINT_DEFINITION_BYTES);
            SEDS_TRY(memory_admission::check(sat_add(sat_mul(bytes, 3), 1024), sat_add(bytes, 128)));
            changed.endpoints.push_back(OwnedEndpointDefinition{id, std::string(name), std::string(), link_local_only});
        }
    }

    SEDS_TRY_ASSIGN(uint32_t type_count32, read_u32(payload, cursor, "discovery schema type count"));
    size_t type_count = type_count32;
    if (type_count > remaining(payload, cursor) / 19) return Err(TelemetryError::Unpack("discovery schema type count"));
    for (size_t n = 0; n < type_count; ++n) {
        SEDS_TRY_ASSIGN(uint32_t raw_id, read_u32(payload, cursor, "discovery schema type id"));
        DataType id(raw_id);
        std::optional<MessageMeta> meta = config::try_get_message_meta(id);
        SEDS_TRY_ASSIGN(std::string_view name, borrowed_schema_string(payload, cursor, "discovery schema type name"));
        SEDS_TRY(skip_string(payload, cursor, "discovery schema type description"));
        SEDS_TRY_ASSIGN(uint8_t element_kind, read_u8(payload, cursor, "discovery schema element kind"));
        if (element_kind > 1) return Err(TelemetryError::Unpack("discovery schema element kind"));
        SEDS_TRY_ASSIGN(uint32_t count, read_u32(payload, cursor, "discovery schema element count"));
        SEDS_TRY_ASSIGN(uint8_t dt_code, read_u8(payload, cursor, "discovery schema data type"));
        auto data_type = config::message_data_type_from_code(dt_code);
        if (!data_type) return Err(TelemetryError::Unpack("discovery schema data type"));
        SEDS_TRY_ASSIGN(uint8_t class_code, read_u8(payload, cursor, "discovery schema class"));
        auto cls = config::message_class_from_code(class_code);
        if (!cls) return Err(TelemetryError::Unpack("discovery schema class"));
        SEDS_TRY_ASSIGN(uint8_t reliable_code, read_u8(payload, cursor, "discovery schema reliable"));
        auto reliable = config::reliable_from_code(reliable_code);
        if (!reliable) return Err(TelemetryError::Unpack("discovery schema reliable"));
        SEDS_TRY_ASSIGN(uint8_t priority, read_u8(payload, cursor, "discovery schema priority"));
        SEDS_TRY_ASSIGN(uint8_t e2e_code, read_u8(payload, cursor, "discovery schema e2e cryptography"));
        auto encryption = config::e2e_encryption_policy_from_code(e2e_code);
        if (!encryption) return Err(TelemetryError::Unpack("discovery schema e2e cryptography"));
        SEDS_TRY_ASSIGN(uint32_t type_endpoint_count32,
                        read_u32(payload, cursor, "discovery schema type endpoint count"));
        size_t type_endpoint_count = type_endpoint_count32;
        if (type_endpoint_count > remaining(payload, cursor) / 4) {
            return Err(TelemetryError::Unpack("discovery schema type endpoint count"));
        }
        MessageElement element = element_kind == 0 ? MessageElement::Static(count, *data_type, *cls)
                                                   : MessageElement::Dynamic(*data_type, *cls);
        bool equivalent = meta.has_value() && meta->name.view() == name && meta->element == element &&
                          meta->reliable == *reliable && meta->priority >= priority &&
                          meta->e2e_encryption == *encryption;
        size_t endpoints_start = cursor;
        for (size_t e = 0; e < type_endpoint_count; ++e) {
            SEDS_TRY_ASSIGN(uint32_t raw_ep, read_u32(payload, cursor, "discovery schema type endpoint"));
            DataEndpoint ep(raw_ep);
            std::span<const DataEndpoint> known_eps = meta ? meta->endpoints.span() : std::span<const DataEndpoint>();
            equivalent = equivalent && meta.has_value() &&
                         std::find(known_eps.begin(), known_eps.end(), ep) != known_eps.end();
        }
        all_known = all_known && equivalent;
        if (retain && !equivalent) {
            size_t bytes =
                sat_add(sat_add(name.size(), sat_mul(type_endpoint_count, 4)), detail::OWNED_DATA_TYPE_DEFINITION_BYTES);
            // Decode only this changed definition; known entries stay borrowed.
            SEDS_TRY(memory_admission::check(sat_add(sat_mul(bytes, 3), 1024), sat_add(bytes, 128)));
            SEDS_TRY_ASSIGN(std::vector<DataEndpoint> endpoints,
                            detail::bounded_wire_vec<DataEndpoint>(payload, endpoints_start, type_endpoint_count, 4,
                                                                   "discovery schema type endpoint count"));
            for (size_t off = endpoints_start; off + 4 <= cursor; off += 4) {
                endpoints.push_back(DataEndpoint(read_le<uint32_t>(payload.data() + off)));
            }
            OwnedDataTypeDefinition def;
            def.id = id;
            def.name = std::string(name);
            def.element = element;
            def.endpoints = std::move(endpoints);
            def.reliable = *reliable;
            def.priority = priority;
            def.e2e_encryption = *encryption;
            changed.types.push_back(std::move(def));
        }
    }
    if (cursor != payload.size()) return Err(TelemetryError::Unpack("discovery schema trailing bytes"));
    return std::make_pair(all_known, std::move(changed));
}

Result<bool> discovery_schema_payload_is_fully_known(std::span<const uint8_t> payload) {
    SEDS_TRY_ASSIGN(auto scanned, scan_schema_changes(payload, false));
    return scanned.first;
}

Result<OwnedRuntimeSchemaSnapshot> decode_schema_changes(std::span<const uint8_t> payload) {
    SEDS_TRY_ASSIGN(auto scanned, scan_schema_changes(payload, true));
    return std::move(scanned.second);
}

Result<Packet> build_discovery_schema(std::string_view sender, uint64_t timestamp_ms) {
#if SEDSNET_FEATURE_STD
    return build_discovery_schema_from_owned_snapshot(sender, timestamp_ms, config::export_schema());
#else
    SEDS_TRY_ASSIGN(SharedSlice<uint8_t> payload, config::encode_embedded_schema_payload());
    return schema_packet(sender, timestamp_ms, std::move(payload));
#endif
}

Result<Packet> build_discovery_schema_from_snapshot(std::string_view sender, uint64_t timestamp_ms,
                                                    const config::RuntimeSchemaSnapshot& schema) {
    std::vector<uint8_t> payload;
    push_le<uint32_t>(payload, 3);
    push_le<uint32_t>(payload, static_cast<uint32_t>(schema.endpoints.size()));
    for (const auto& ep : schema.endpoints) {
        push_le<uint32_t>(payload, ep.id.as_u32());
        payload.push_back(ep.link_local_only ? 1 : 0);
        SEDS_TRY(encode_string(payload, ep.name));
#if SEDSNET_FEATURE_STD
        SEDS_TRY(encode_string(payload, ep.description));
#else
        SEDS_TRY(encode_string(payload, ""));
#endif
    }
    push_le<uint32_t>(payload, static_cast<uint32_t>(schema.types.size()));
    for (const auto& ty : schema.types) {
        push_le<uint32_t>(payload, ty.id.as_u32());
        SEDS_TRY(encode_string(payload, ty.name));
#if SEDSNET_FEATURE_STD
        SEDS_TRY(encode_string(payload, ty.description));
#else
        SEDS_TRY(encode_string(payload, ""));
#endif
        push_element(payload, ty.element);
        payload.push_back(config::reliable_code(ty.reliable));
        payload.push_back(ty.priority);
        payload.push_back(config::e2e_encryption_policy_code(ty.e2e_encryption));
        push_le<uint32_t>(payload, static_cast<uint32_t>(ty.endpoints.size()));
        for (DataEndpoint ep : ty.endpoints) push_le<uint32_t>(payload, ep.as_u32());
    }
    return schema_packet(sender, timestamp_ms, SharedSlice<uint8_t>::from_vector(std::move(payload)));
}

Result<Packet> build_discovery_schema_from_owned_snapshot(std::string_view sender, uint64_t timestamp_ms,
                                                          const OwnedRuntimeSchemaSnapshot& schema) {
    std::vector<uint8_t> payload;
    push_le<uint32_t>(payload, 3);
    push_le<uint32_t>(payload, static_cast<uint32_t>(schema.endpoints.size()));
    for (const auto& ep : schema.endpoints) {
        push_le<uint32_t>(payload, ep.id.as_u32());
        payload.push_back(ep.link_local_only ? 1 : 0);
        SEDS_TRY(encode_string(payload, ep.name));
        // Descriptions are documentation, not routing metadata: omitted so
        // schema sync does not consume constrained link capacity.
        SEDS_TRY(encode_string(payload, ""));
    }
    push_le<uint32_t>(payload, static_cast<uint32_t>(schema.types.size()));
    for (const auto& ty : schema.types) {
        push_le<uint32_t>(payload, ty.id.as_u32());
        SEDS_TRY(encode_string(payload, ty.name));
        SEDS_TRY(encode_string(payload, ""));
        push_element(payload, ty.element);
        payload.push_back(config::reliable_code(ty.reliable));
        payload.push_back(ty.priority);
        payload.push_back(config::e2e_encryption_policy_code(ty.e2e_encryption));
        push_le<uint32_t>(payload, static_cast<uint32_t>(ty.endpoints.size()));
        for (DataEndpoint ep : ty.endpoints) push_le<uint32_t>(payload, ep.as_u32());
    }
    return schema_packet(sender, timestamp_ms, SharedSlice<uint8_t>::from_vector(std::move(payload)));
}

Result<OwnedRuntimeSchemaSnapshot> decode_discovery_schema(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_SCHEMA) return Err(TelemetryError::InvalidType());
    return decode_discovery_schema_payload(pkt.payload());
}

Result<OwnedRuntimeSchemaSnapshot> decode_discovery_schema_payload(std::span<const uint8_t> payload) {
    size_t cursor = 0;
    SEDS_TRY_ASSIGN(uint32_t version, read_u32(payload, cursor, "discovery schema version"));
#if SEDSNET_FEATURE_STD
    if (version != 1 && version != 2 && version != 3) return Err(TelemetryError::Unpack("discovery schema version"));
#else
    if (version != 3) return Err(TelemetryError::Unpack("discovery schema version"));
#endif

    SEDS_TRY_ASSIGN(uint32_t endpoint_count32, read_u32(payload, cursor, "discovery schema endpoint count"));
    size_t endpoint_count = endpoint_count32;
    SEDS_TRY_ASSIGN(std::vector<OwnedEndpointDefinition> endpoints,
                    detail::bounded_wire_vec<OwnedEndpointDefinition>(payload, cursor, endpoint_count, 13,
                                                                      "discovery schema endpoint count"));
    for (size_t n = 0; n < endpoint_count; ++n) {
        SEDS_TRY_ASSIGN(uint32_t raw_id, read_u32(payload, cursor, "discovery schema endpoint id"));
        SEDS_TRY_ASSIGN(uint8_t flags, read_u8(payload, cursor, "discovery schema endpoint flags"));
        SEDS_TRY_ASSIGN(std::string name, decode_string(payload, cursor, "discovery schema endpoint name"));
        std::string description;
#if SEDSNET_FEATURE_STD
        if (version >= 2) {
            SEDS_TRY_ASSIGN(description, decode_string(payload, cursor, "discovery schema endpoint description"));
        }
#else
        SEDS_TRY(skip_string(payload, cursor, "discovery schema endpoint description"));
#endif
        endpoints.push_back(
            OwnedEndpointDefinition{DataEndpoint(raw_id), std::move(name), std::move(description), flags != 0});
    }

    SEDS_TRY_ASSIGN(uint32_t type_count32, read_u32(payload, cursor, "discovery schema type count"));
    size_t type_count = type_count32;
    SEDS_TRY_ASSIGN(std::vector<OwnedDataTypeDefinition> types,
                    detail::bounded_wire_vec<OwnedDataTypeDefinition>(payload, cursor, type_count, 19,
                                                                      "discovery schema type count"));
    for (size_t n = 0; n < type_count; ++n) {
        SEDS_TRY_ASSIGN(uint32_t raw_id, read_u32(payload, cursor, "discovery schema type id"));
        SEDS_TRY_ASSIGN(std::string name, decode_string(payload, cursor, "discovery schema type name"));
        std::string description;
#if SEDSNET_FEATURE_STD
        if (version >= 2) {
            SEDS_TRY_ASSIGN(description, decode_string(payload, cursor, "discovery schema type description"));
        }
#else
        SEDS_TRY(skip_string(payload, cursor, "discovery schema type description"));
#endif
        SEDS_TRY_ASSIGN(uint8_t element_kind, read_u8(payload, cursor, "discovery schema element kind"));
        SEDS_TRY_ASSIGN(uint32_t count, read_u32(payload, cursor, "discovery schema element count"));
        SEDS_TRY_ASSIGN(uint8_t dt_code, read_u8(payload, cursor, "discovery schema data type"));
        auto data_type = config::message_data_type_from_code(dt_code);
        if (!data_type) return Err(TelemetryError::Unpack("discovery schema data type"));
        SEDS_TRY_ASSIGN(uint8_t class_code, read_u8(payload, cursor, "discovery schema class"));
        auto cls = config::message_class_from_code(class_code);
        if (!cls) return Err(TelemetryError::Unpack("discovery schema class"));
        MessageElement element;
        if (element_kind == 0) {
            element = MessageElement::Static(count, *data_type, *cls);
        } else if (element_kind == 1) {
            element = MessageElement::Dynamic(*data_type, *cls);
        } else {
            return Err(TelemetryError::Unpack("discovery schema element kind"));
        }
        SEDS_TRY_ASSIGN(uint8_t reliable_code, read_u8(payload, cursor, "discovery schema reliable"));
        auto reliable = config::reliable_from_code(reliable_code);
        if (!reliable) return Err(TelemetryError::Unpack("discovery schema reliable"));
        SEDS_TRY_ASSIGN(uint8_t priority, read_u8(payload, cursor, "discovery schema priority"));
        E2eEncryptionPolicy e2e_encryption = E2eEncryptionPolicy::PreferOff;
#if SEDSNET_FEATURE_STD
        if (version >= 3)
#endif
        {
            SEDS_TRY_ASSIGN(uint8_t e2e_code, read_u8(payload, cursor, "discovery schema e2e cryptography"));
            auto policy = config::e2e_encryption_policy_from_code(e2e_code);
            if (!policy) return Err(TelemetryError::Unpack("discovery schema e2e cryptography"));
            e2e_encryption = *policy;
        }
        SEDS_TRY_ASSIGN(uint32_t type_endpoint_count32,
                        read_u32(payload, cursor, "discovery schema type endpoint count"));
        size_t type_endpoint_count = type_endpoint_count32;
        SEDS_TRY_ASSIGN(std::vector<DataEndpoint> type_endpoints,
                        detail::bounded_wire_vec<DataEndpoint>(payload, cursor, type_endpoint_count, 4,
                                                               "discovery schema type endpoint count"));
        for (size_t e = 0; e < type_endpoint_count; ++e) {
            SEDS_TRY_ASSIGN(uint32_t raw_ep, read_u32(payload, cursor, "discovery schema type endpoint"));
            type_endpoints.push_back(DataEndpoint(raw_ep));
        }
        OwnedDataTypeDefinition def;
        def.id = DataType(raw_id);
        def.name = std::move(name);
        def.description = std::move(description);
        def.element = element;
        def.endpoints = std::move(type_endpoints);
        def.reliable = *reliable;
        def.priority = priority;
        def.e2e_encryption = e2e_encryption;
        types.push_back(std::move(def));
    }

    if (cursor != payload.size()) return Err(TelemetryError::Unpack("discovery schema trailing bytes"));
    return OwnedRuntimeSchemaSnapshot{std::move(endpoints), std::move(types)};
}

bool same_schema_snapshot(const Packet& existing, const Packet& incoming) {
    auto eq = [](auto a, auto b) { return std::equal(a.begin(), a.end(), b.begin(), b.end()); };
    return existing.data_type() == DataType::DISCOVERY_SCHEMA && incoming.data_type() == DataType::DISCOVERY_SCHEMA &&
           existing.sender() == incoming.sender() && eq(existing.endpoints(), incoming.endpoints()) &&
           eq(existing.wire_target_senders(), incoming.wire_target_senders()) &&
           eq(existing.payload(), incoming.payload());
}

}  // namespace sedsnet::discovery
