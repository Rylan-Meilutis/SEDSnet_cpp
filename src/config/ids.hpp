// Port of src/config/ids.rs: runtime endpoint and data type identifiers.
//
// Naming: the Rust tuple field `.0` is `.value`; the SCREAMING_CASE
// associated constants are kept (`DataType::RELIABLE_ACK`); upstream's
// CamelCase aliases (`DataType::ReliableAck`) map onto them by name.
#pragma once

#include <compare>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "schema_identity.hpp"
#include "shared_slice.hpp"

namespace sedsnet::config {

struct DataEndpoint {
    uint32_t value = 0;

    constexpr DataEndpoint() = default;
    constexpr explicit DataEndpoint(uint32_t v) : value(v) {}

    /// Stable identity for a name (`DataEndpoint::identity`).
    static constexpr DataEndpoint identity(std::string_view name) {
        return DataEndpoint(schema_identity::endpoint_id(name));
    }

    static const DataEndpoint TIME_SYNC;
    static const DataEndpoint DISCOVERY;
    static const DataEndpoint TELEMETRY_ERROR;

    constexpr uint32_t as_u32() const { return value; }

    /// `try_from_u32`: `Some` when the endpoint is registered.
    static std::optional<DataEndpoint> try_from_u32(uint32_t x);
    /// `try_named`: the registered endpoint with this name.
    static std::optional<DataEndpoint> try_named(std::string_view name);
    /// `named`: like `try_named`, aborting on an unknown name (upstream panics).
    static DataEndpoint named(std::string_view name);

    /// `Debug` form: the built-in or registered name, else `DataEndpoint(<id>)`.
    std::string debug_string() const;
    /// `with_debug_name`: the name `Debug` prints, or nullopt for `DataEndpoint(<id>)`.
    std::optional<std::string> debug_name() const;

    // message_meta.rs: registry metadata accessors.
    /// `as_str`: registered name (`"UNKNOWN_ENDPOINT"` when unknown).
    SharedStr as_str() const;
    /// `description`.
    SharedStr description() const;
    /// `is_link_local_only`.
    bool is_link_local_only() const;

    friend constexpr bool operator==(DataEndpoint a, DataEndpoint b) { return a.value == b.value; }
    friend constexpr auto operator<=>(DataEndpoint a, DataEndpoint b) { return a.value <=> b.value; }
};

inline constexpr DataEndpoint DataEndpoint::TIME_SYNC{200};
inline constexpr DataEndpoint DataEndpoint::DISCOVERY{201};
inline constexpr DataEndpoint DataEndpoint::TELEMETRY_ERROR{202};

struct DataType {
    uint32_t value = 0;

    constexpr DataType() = default;
    constexpr explicit DataType(uint32_t v) : value(v) {}

    /// Stable identity for a name (`DataType::identity`).
    static constexpr DataType identity(std::string_view name) { return DataType(schema_identity::type_id(name)); }

    static const DataType TELEMETRY_ERROR;
    static const DataType RELIABLE_ACK;
    static const DataType RELIABLE_PACKET_REQUEST;
    static const DataType RELIABLE_PARTIAL_ACK;
    static const DataType TIME_SYNC_ANNOUNCE;
    static const DataType TIME_SYNC_REQUEST;
    static const DataType TIME_SYNC_RESPONSE;
    static const DataType DISCOVERY_ANNOUNCE;
    static const DataType DISCOVERY_TIMESYNC_SOURCES;
    static const DataType DISCOVERY_TOPOLOGY;
    static const DataType DISCOVERY_SCHEMA;
    static const DataType DISCOVERY_TOPOLOGY_REQUEST;
    static const DataType DISCOVERY_SCHEMA_REQUEST;
    static const DataType MANAGED_VARIABLE_REQUEST;
    static const DataType MANAGED_VARIABLE_VALUE;
    static const DataType DISCOVERY_LEAVE;
    static const DataType DISCOVERY_LINK_CAPABILITIES;
    static const DataType DISCOVERY_ADDRESS;
    static const DataType P2P_MESSAGE;

    constexpr uint32_t as_u32() const { return value; }

    /// `try_from_u32`: `Some` when the type is registered.
    static std::optional<DataType> try_from_u32(uint32_t x);
    /// `try_named`.
    static std::optional<DataType> try_named(std::string_view name);
    /// `named`: aborts on an unknown name (upstream panics).
    static DataType named(std::string_view name);

    /// `Debug` form.
    std::string debug_string() const;

    // message_meta.rs
    /// `as_str`: registered name (`"UNKNOWN_TYPE"` when unknown).
    SharedStr as_str() const;
    /// `description`.
    SharedStr description() const;

    friend constexpr bool operator==(DataType a, DataType b) { return a.value == b.value; }
    friend constexpr auto operator<=>(DataType a, DataType b) { return a.value <=> b.value; }
};

inline constexpr DataType DataType::TELEMETRY_ERROR{0};
inline constexpr DataType DataType::RELIABLE_ACK{1};
inline constexpr DataType DataType::RELIABLE_PACKET_REQUEST{2};
inline constexpr DataType DataType::RELIABLE_PARTIAL_ACK{3};
inline constexpr DataType DataType::TIME_SYNC_ANNOUNCE{4};
inline constexpr DataType DataType::TIME_SYNC_REQUEST{5};
inline constexpr DataType DataType::TIME_SYNC_RESPONSE{6};
inline constexpr DataType DataType::DISCOVERY_ANNOUNCE{7};
inline constexpr DataType DataType::DISCOVERY_TIMESYNC_SOURCES{8};
inline constexpr DataType DataType::DISCOVERY_TOPOLOGY{9};
inline constexpr DataType DataType::DISCOVERY_SCHEMA{10};
inline constexpr DataType DataType::DISCOVERY_TOPOLOGY_REQUEST{11};
inline constexpr DataType DataType::DISCOVERY_SCHEMA_REQUEST{12};
inline constexpr DataType DataType::MANAGED_VARIABLE_REQUEST{13};
inline constexpr DataType DataType::MANAGED_VARIABLE_VALUE{14};
inline constexpr DataType DataType::DISCOVERY_LEAVE{15};
inline constexpr DataType DataType::DISCOVERY_LINK_CAPABILITIES{16};
inline constexpr DataType DataType::DISCOVERY_ADDRESS{17};
inline constexpr DataType DataType::P2P_MESSAGE{18};

}  // namespace sedsnet::config

namespace sedsnet {
using config::DataEndpoint;
using config::DataType;
}  // namespace sedsnet

template <>
struct std::hash<sedsnet::config::DataEndpoint> {
    size_t operator()(sedsnet::config::DataEndpoint e) const noexcept { return std::hash<uint32_t>()(e.value); }
};
template <>
struct std::hash<sedsnet::config::DataType> {
    size_t operator()(sedsnet::config::DataType t) const noexcept { return std::hash<uint32_t>()(t.value); }
};
