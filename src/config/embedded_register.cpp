// Port of src/config/embedded_register.rs: no_std registration entry points
// and the compiled built-in catalog.
//
// Embedded catalog: upstream's build.rs generates
// `EMBEDDED_SCHEMA_ENDPOINTS` / `EMBEDDED_SCHEMA_TYPES` from
// telemetry_config.json (or SEDSNET_EMBEDDED_SCHEMA_PATH). Here
// scripts/gen_embedded_schema.py writes the same tables as
// `kEmbeddedSchemaEndpoints` / `kEmbeddedSchemaTypes` (sorted by id), and
// cmake/EmbeddedSchema.cmake points SEDSNET_EMBEDDED_SCHEMA_HEADER at the
// generated header, which is included below inside namespace
// sedsnet::config::embedded. Without a schema the macro is undefined and the
// flash catalog is empty (upstream's behaviour without a
// telemetry_config.json).
#include "config/embedded_store.hpp"

#if !SEDSNET_FEATURE_STD

#include <string>

#include "lock.hpp"
#include "memory_admission.hpp"

namespace sedsnet::config::embedded {

namespace {
constexpr DataEndpoint kErrorEp[] = {DataEndpoint::TELEMETRY_ERROR};
constexpr DataEndpoint kTimeSyncEp[] = {DataEndpoint::TIME_SYNC};
constexpr DataEndpoint kDiscoveryEp[] = {DataEndpoint::DISCOVERY};

using MDT = MessageDataType;
using RM = ReliableMode;
constexpr MessageElement dyn(MDT dt, MessageClass cls = MessageClass::Data) { return MessageElement::Dynamic(dt, cls); }
constexpr MessageElement stat(size_t n, MDT dt) { return MessageElement::Static(n, dt, MessageClass::Data); }
constexpr auto OFF = E2eEncryptionPolicy::PreferOff;

constexpr EndpointDefinition kBuiltinEndpoints[] = {
    {DataEndpoint::TELEMETRY_ERROR, "SEDSNET_ERROR", "", false},
    {DataEndpoint::TIME_SYNC, "SEDSNET_TIME_SYNC", "", false},
    {DataEndpoint::DISCOVERY, "SEDSNET_DISCOVERY", "", false},
};

// Dense by protocol identity: index == id (checked below).
constexpr DataTypeDefinition kBuiltinTypes[] = {
    {DataType::TELEMETRY_ERROR, "SEDSNET_ERROR", "", dyn(MDT::String, MessageClass::Error), kErrorEp, RM::None, 255, OFF},
    {DataType::RELIABLE_ACK, "SEDSNET_RELIABLE_ACK", "", stat(2, MDT::UInt32), kErrorEp, RM::None, 250, OFF},
    {DataType::RELIABLE_PACKET_REQUEST, "SEDSNET_RELIABLE_PACKET_REQUEST", "", stat(2, MDT::UInt32), kErrorEp, RM::None, 250, OFF},
    {DataType::RELIABLE_PARTIAL_ACK, "SEDSNET_RELIABLE_PARTIAL_ACK", "", stat(2, MDT::UInt32), kErrorEp, RM::None, 250, OFF},
    {DataType::TIME_SYNC_ANNOUNCE, "SEDSNET_TIME_SYNC_ANNOUNCE", "", stat(2, MDT::UInt64), kTimeSyncEp, RM::None, 245, OFF},
    {DataType::TIME_SYNC_REQUEST, "SEDSNET_TIME_SYNC_REQUEST", "", stat(2, MDT::UInt64), kTimeSyncEp, RM::None, 245, OFF},
    {DataType::TIME_SYNC_RESPONSE, "SEDSNET_TIME_SYNC_RESPONSE", "", stat(4, MDT::UInt64), kTimeSyncEp, RM::None, 245, OFF},
    {DataType::DISCOVERY_ANNOUNCE, "SEDSNET_DISCOVERY_ANNOUNCE", "", dyn(MDT::UInt32), kDiscoveryEp, RM::None, 240, OFF},
    {DataType::DISCOVERY_TIMESYNC_SOURCES, "SEDSNET_DISCOVERY_TIMESYNC_SOURCES", "", dyn(MDT::UInt8), kDiscoveryEp, RM::None, 240, OFF},
    {DataType::DISCOVERY_TOPOLOGY, "SEDSNET_DISCOVERY_TOPOLOGY", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 240, OFF},
    {DataType::DISCOVERY_SCHEMA, "SEDSNET_DISCOVERY_SCHEMA", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 241, OFF},
    {DataType::DISCOVERY_TOPOLOGY_REQUEST, "SEDSNET_DISCOVERY_TOPOLOGY_REQUEST", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 242, OFF},
    {DataType::DISCOVERY_SCHEMA_REQUEST, "SEDSNET_DISCOVERY_SCHEMA_REQUEST", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 242, OFF},
    {DataType::MANAGED_VARIABLE_REQUEST, "SEDSNET_MANAGED_VARIABLE_REQUEST", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 243, OFF},
    {DataType::MANAGED_VARIABLE_VALUE, "SEDSNET_MANAGED_VARIABLE_VALUE", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 243, OFF},
    {DataType::DISCOVERY_LEAVE, "SEDSNET_DISCOVERY_LEAVE", "", dyn(MDT::UInt8), kDiscoveryEp, RM::None, 244, OFF},
    {DataType::DISCOVERY_LINK_CAPABILITIES, "SEDSNET_DISCOVERY_LINK_CAPABILITIES", "", dyn(MDT::UInt8), kDiscoveryEp, RM::None, 240, OFF},
    {DataType::DISCOVERY_ADDRESS, "SEDSNET_DISCOVERY_ADDRESS", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 244, OFF},
    {DataType::P2P_MESSAGE, "SEDSNET_P2P_MESSAGE", "", dyn(MDT::UInt8), kDiscoveryEp, RM::Ordered, 246, OFF},
};
static_assert(sizeof(kBuiltinTypes) / sizeof(kBuiltinTypes[0]) == 19);

}  // namespace

#ifdef SEDSNET_EMBEDDED_SCHEMA_HEADER
#include SEDSNET_EMBEDDED_SCHEMA_HEADER
std::span<const EndpointDefinition> schema_endpoints() { return kEmbeddedSchemaEndpoints; }
std::span<const DataTypeDefinition> schema_types() { return kEmbeddedSchemaTypes; }
#else
std::span<const EndpointDefinition> schema_endpoints() { return {}; }
std::span<const DataTypeDefinition> schema_types() { return {}; }
#endif

std::span<const EndpointDefinition> builtin_endpoints() { return kBuiltinEndpoints; }
std::span<const DataTypeDefinition> builtin_types() { return kBuiltinTypes; }

std::vector<EndpointDefinition> embedded_static_endpoints() {
    std::vector<EndpointDefinition> out(builtin_endpoints().begin(), builtin_endpoints().end());
    out.insert(out.end(), schema_endpoints().begin(), schema_endpoints().end());
    return out;
}

std::vector<DataTypeDefinition> embedded_static_data_types() {
    std::vector<DataTypeDefinition> out(builtin_types().begin(), builtin_types().end());
    out.insert(out.end(), schema_types().begin(), schema_types().end());
    return out;
}

}  // namespace sedsnet::config::embedded

namespace sedsnet::config {

using namespace embedded;

Result<DataEndpoint> register_endpoint(std::string_view name, bool link_local_only) {
    return register_endpoint_with_description(name, "", link_local_only);
}

Result<DataType> register_data_type(std::string_view name, MessageElement element,
                                    std::span<const DataEndpoint> endpoints, ReliableMode reliable,
                                    uint8_t priority) {
    return register_data_type_with_description(name, "", element, endpoints, reliable, priority);
}

Result<DataType> register_data_type_with_description(std::string_view name, std::string_view description,
                                                     MessageElement element, std::span<const DataEndpoint> endpoints,
                                                     ReliableMode reliable, uint8_t priority) {
    return register_data_type_with_description_and_e2e_encryption(name, description, element, endpoints, reliable,
                                                                  priority, E2eEncryptionPolicy::PreferOff);
}

Result<DataType> register_data_type_id(DataType id, std::string_view name, MessageElement element,
                                       std::span<const DataEndpoint> endpoints, ReliableMode reliable,
                                       uint8_t priority) {
    return register_data_type_id_with_description(id, name, "", element, endpoints, reliable, priority);
}

Result<DataType> register_data_type_id_with_description(DataType id, std::string_view name,
                                                        std::string_view description, MessageElement element,
                                                        std::span<const DataEndpoint> endpoints,
                                                        ReliableMode reliable, uint8_t priority) {
    return register_data_type_id_with_description_and_e2e_encryption(id, name, description, element, endpoints,
                                                                     reliable, priority,
                                                                     E2eEncryptionPolicy::PreferOff);
}

Result<DataEndpoint> register_endpoint_with_description(std::string_view name, std::string_view description,
                                                        bool link_local_only) {
    return register_endpoint_id_with_description(DataEndpoint(schema_identity::endpoint_id(name)), name, description,
                                                 link_local_only);
}

Result<DataEndpoint> register_endpoint_id(DataEndpoint id, std::string_view name, bool link_local_only) {
    return register_endpoint_id_with_description(id, name, "", link_local_only);
}

Result<void> register_endpoint_definition(const EndpointDefinition& def) {
    SEDS_TRY(register_endpoint_id_with_description(def.id, def.name, def.description, def.link_local_only));
    return Ok();
}

Result<DataEndpoint> register_endpoint_id_with_description(DataEndpoint id, std::string_view name,
                                                           std::string_view description, bool link_local_only) {
    if (schema_identity::resolve_endpoint(name, id.value).is_err()) return Err(TelemetryError::BadArg());
    OwnedEndpointDefinition def{id, std::string(name), std::string(description), link_local_only};
    telemetry_lock();
    auto result = [&]() -> Result<DataEndpoint> {
        if (auto existing = endpoint_definition(id)) {
            if (*existing == def) return id;
            return Err(TelemetryError::BadArg());
        }
        if (embedded_endpoint_name_exists(name)) return Err(TelemetryError::BadArg());
        size_t cost = embedded_endpoint_allocation_cost(def);
        if (tuning_detail::saturating_add(schema_bytes_used(), cost) > MAX_QUEUE_BUDGET) {
            return Err(TelemetryError::PacketTooLarge("Schema exceeds maximum shared queue budget"));
        }
        SEDS_TRY(memory_admission::check(tuning_detail::saturating_add(cost, 512), cost));
        push_embedded_endpoint(std::move(def));
        EMBEDDED_SCHEMA_OWNED_BYTES.fetch_add(cost, std::memory_order_relaxed);
        return id;
    }();
    telemetry_unlock();
    return result;
}

Result<DataEndpoint> ensure_endpoint_id(DataEndpoint id, bool link_local_only) {
    if (endpoint_exists(id)) return id;
    return register_endpoint_id(id, "ENDPOINT_" + std::to_string(id.value), link_local_only);
}

Result<DataType> register_data_type_with_description_and_e2e_encryption(
    std::string_view name, std::string_view description, MessageElement element,
    std::span<const DataEndpoint> endpoints, ReliableMode reliable, uint8_t priority,
    E2eEncryptionPolicy e2e_encryption) {
    return register_data_type_id_with_description_and_e2e_encryption(
        DataType(schema_identity::type_id(name)), name, description, element, endpoints, reliable, priority,
        e2e_encryption);
}

Result<void> register_data_type_definition(const DataTypeDefinition& def) {
    SEDS_TRY(register_data_type_id_with_description_and_e2e_encryption(
        def.id, def.name, def.description, def.element, def.endpoints, def.reliable, def.priority,
        def.e2e_encryption));
    return Ok();
}

Result<void> set_data_type_e2e_encryption_policy(DataType, E2eEncryptionPolicy) {
    return Err(TelemetryError::BadArg());
}

Result<DataType> register_data_type_id_with_description_and_e2e_encryption(
    DataType id, std::string_view name, std::string_view description, MessageElement element,
    std::span<const DataEndpoint> endpoints, ReliableMode reliable, uint8_t priority,
    E2eEncryptionPolicy e2e_encryption) {
    if (schema_identity::resolve_type(name, id.value).is_err()) return Err(TelemetryError::BadArg());
    OwnedDataTypeDefinition def;
    def.id = id;
    def.name = std::string(name);
    def.description = std::string(description);
    def.element = element;
    def.endpoints.assign(endpoints.begin(), endpoints.end());
    def.reliable = reliable;
    def.priority = priority;
    def.e2e_encryption = e2e_encryption;
    telemetry_lock();
    auto result = [&]() -> Result<DataType> {
        if (auto existing = data_type_definition(id)) {
            if (*existing == def) return id;
            return Err(TelemetryError::BadArg());
        }
        if (embedded_type_name_exists(name)) return Err(TelemetryError::BadArg());
        size_t cost = embedded_type_allocation_cost(def);
        if (tuning_detail::saturating_add(schema_bytes_used(), cost) > MAX_QUEUE_BUDGET) {
            return Err(TelemetryError::PacketTooLarge("Schema exceeds maximum shared queue budget"));
        }
        SEDS_TRY(memory_admission::check(tuning_detail::saturating_add(cost, 512), cost));
        push_embedded_type(std::move(def));
        EMBEDDED_SCHEMA_OWNED_BYTES.fetch_add(cost, std::memory_order_relaxed);
        return id;
    }();
    telemetry_unlock();
    return result;
}

}  // namespace sedsnet::config

#endif  // !SEDSNET_FEATURE_STD
