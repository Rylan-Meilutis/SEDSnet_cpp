// Port of src/config/ids.rs.
#include "config/ids.hpp"
#include "platform.hpp"

#include <cstdlib>

#include "config.hpp"
#include "config/embedded_store.hpp"
#include "config/registry.hpp"

namespace sedsnet::config {

std::optional<DataEndpoint> DataEndpoint::try_from_u32(uint32_t x) {
    if (endpoint_exists(DataEndpoint(x))) return DataEndpoint(x);
    return std::nullopt;
}

std::optional<DataEndpoint> DataEndpoint::try_named(std::string_view name) {
#if SEDSNET_FEATURE_STD
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->endpoints) {
        if (meta.name == name) return id;
    }
    return std::nullopt;
#else
    using namespace embedded;
    if (auto def = embedded_overlay_endpoint_by_name(name)) return def->id;
    for (auto list : {&builtin_endpoints, &schema_endpoints}) {
        for (const auto& def : (*list)()) {
            if (def.name == name && endpoint_visible_at(def, EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire))) {
                return def.id;
            }
        }
    }
    return std::nullopt;
#endif
}

DataEndpoint DataEndpoint::named(std::string_view name) {
    auto ep = try_named(name);
    if (!ep) SEDSNET_PANIC("unknown data endpoint: {name}");  // "unknown data endpoint: {name}"
    return *ep;
}

std::optional<std::string> DataEndpoint::debug_name() const {
    if (*this == TELEMETRY_ERROR) return std::string("SEDSNET_ERROR");
    if (*this == TIME_SYNC) return std::string("SEDSNET_TIME_SYNC");
    if (*this == DISCOVERY) return std::string("SEDSNET_DISCOVERY");
    EndpointMeta meta = get_endpoint_meta(*this);
    if (meta.name_ref() != "UNKNOWN_ENDPOINT") return std::string(meta.name_ref());
    return std::nullopt;
}

std::string DataEndpoint::debug_string() const {
    if (auto name = debug_name()) return *name;
    return "DataEndpoint(" + std::to_string(value) + ")";
}

std::optional<DataType> DataType::try_from_u32(uint32_t x) {
    if (data_type_exists(DataType(x))) return DataType(x);
    return std::nullopt;
}

std::optional<DataType> DataType::try_named(std::string_view name) {
#if SEDSNET_FEATURE_STD
    auto reg = registry_lock();
    for (const auto& [id, meta] : reg->types) {
        if (meta.name == name) return id;
    }
    return std::nullopt;
#else
    using namespace embedded;
    if (auto def = embedded_overlay_type_by_name(name)) return def->id;
    for (auto list : {&builtin_types, &schema_types}) {
        for (const auto& def : (*list)()) {
            if (def.name == name && type_visible_at(def, EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire))) {
                return def.id;
            }
        }
    }
    return std::nullopt;
#endif
}

DataType DataType::named(std::string_view name) {
    auto ty = try_named(name);
    if (!ty) SEDSNET_PANIC("unknown data type: {name}");  // "unknown data type: {name}"
    return *ty;
}

std::string DataType::debug_string() const {
    switch (value) {
        case 0: return "SEDSNET_ERROR";
        case 1: return "ReliableAck";
        case 2: return "ReliablePacketRequest";
        case 3: return "ReliablePartialAck";
        case 4: return "SedsnetTimeSyncAnnounce";
        case 5: return "SedsnetTimeSyncRequest";
        case 6: return "SedsnetTimeSyncResponse";
        case 7: return "SedsnetDiscoveryAnnounce";
        case 8: return "SedsnetDiscoveryTimeSyncSources";
        case 9: return "SedsnetDiscoveryTopology";
        case 10: return "SedsnetDiscoverySchema";
        case 11: return "SedsnetDiscoveryTopologyRequest";
        case 12: return "SedsnetDiscoverySchemaRequest";
        case 13: return "SedsnetManagedVariableRequest";
        case 14: return "SedsnetManagedVariableValue";
        case 15: return "SedsnetDiscoveryLeave";
        case 16: return "SedsnetDiscoveryLinkCapabilities";
        case 17: return "SedsnetDiscoveryAddress";
        case 18: return "SedsnetP2pMessage";
        default: break;
    }
    MessageMeta meta = get_message_meta(*this);
    if (meta.name_ref() != "UNKNOWN_TYPE") return std::string(meta.name_ref());
    return "DataType(" + std::to_string(value) + ")";
}

}  // namespace sedsnet::config
