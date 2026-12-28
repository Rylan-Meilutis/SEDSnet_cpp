// PARTIAL PORT: src/discovery.rs (+ the parts of src/discovery/codec.rs and
// src/discovery/messages.rs the foundation layer needs).
// Ported: the LINK_CAPABILITY_* / LINK_PROFILE_* / ADDRESS_* constants,
// `LinkCapabilities`, `is_discovery_endpoint`, `is_announcer_bootstrap_type`,
// `is_periodic_discovery_request_type`, `is_discovery_type`,
// `AddressView` + `decode_address_view`, `decode_discovery_link_capabilities`
// and the codec readers `read_u8` / `read_u32` / `borrowed_schema_string`.
// Still missing: every other item of discovery.rs (topology/route/schema
// types, `AddressAdvertisement`, stats, ...), the remaining builders and
// decoders of discovery/messages.rs (announce, topology, schema, leave,
// link-capabilities and address builders, `decode_discovery_address`, ...),
// the rest of discovery/codec.rs, and discovery/{schema,topology,...}.rs.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "config/ids.hpp"
#include "error.hpp"
#include "packet.hpp"

namespace sedsnet::discovery {

inline constexpr uint32_t LINK_CAPABILITY_HEADER_TEMPLATES = 0x00000001;
inline constexpr uint32_t LINK_CAPABILITY_CHUNKING = 0x00000002;
inline constexpr uint32_t LINK_CAPABILITY_RELIABILITY = 0x00000004;
inline constexpr uint32_t LINK_CAPABILITY_CRYPTO = 0x00000008;
inline constexpr uint32_t LINK_CAPABILITY_END_TO_END_RELIABILITY = 0x00000010;
inline constexpr uint32_t LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS = 0x00000020;
inline constexpr uint32_t LINK_CAPABILITY_PAYLOAD_COMPRESSION = 0x00000040;
inline constexpr uint32_t LINK_CAPABILITY_FEC = 0x00000080;
inline constexpr uint32_t LINK_CAPABILITY_FEC_DECODE = 0x00000100;
inline constexpr uint32_t LINK_CAPABILITY_BATCH_DELTA = 0x00000200;
inline constexpr uint32_t LINK_CAPABILITY_BATCH_LZ = 0x00000400;
inline constexpr uint32_t LINK_CAPABILITY_BATCH_ZSTD = 0x00000800;

inline constexpr uint8_t LINK_PROFILE_CANONICAL = 0;
inline constexpr uint8_t LINK_PROFILE_TEMPLATE = 1;
inline constexpr uint8_t LINK_PROFILE_IPV6_LIKE = 2;
inline constexpr uint8_t LINK_PROFILE_IPV4_LIKE = 3;

inline constexpr uint8_t ADDRESS_MODE_DYNAMIC = 0;
inline constexpr uint8_t ADDRESS_MODE_REQUESTED = 1;
inline constexpr uint8_t ADDRESS_MODE_STATIC = 2;
inline constexpr uint8_t ADDRESS_STATE_REQUEST = 0;
inline constexpr uint8_t ADDRESS_STATE_APPROVED = 1;

/// `LinkCapabilities`.
struct LinkCapabilities {
    uint8_t version = 0;
    uint32_t flags = 0;
    uint8_t profile = 0;
    uint32_t max_frame_bytes = 0;
    uint32_t compact_header_target_bytes = 0;
    uint32_t max_side_transport_templates = 0;
    friend bool operator==(const LinkCapabilities&, const LinkCapabilities&) = default;
};

/// `is_discovery_endpoint`.
constexpr bool is_discovery_endpoint(DataEndpoint ep) { return ep == DataEndpoint::DISCOVERY; }

/// `is_announcer_bootstrap_type`.
constexpr bool is_announcer_bootstrap_type(DataType ty) {
    return ty == DataType::DISCOVERY_ADDRESS || ty == DataType::DISCOVERY_ANNOUNCE ||
           ty == DataType::DISCOVERY_TIMESYNC_SOURCES || ty == DataType::DISCOVERY_TOPOLOGY;
}

/// `is_periodic_discovery_request_type`.
constexpr bool is_periodic_discovery_request_type(DataType ty) {
    return ty == DataType::DISCOVERY_TOPOLOGY_REQUEST || ty == DataType::DISCOVERY_SCHEMA_REQUEST;
}

/// `is_discovery_type`: discovery control packet types.
constexpr bool is_discovery_type(DataType ty) {
    return ty == DataType::DISCOVERY_ANNOUNCE || ty == DataType::DISCOVERY_TIMESYNC_SOURCES ||
           ty == DataType::DISCOVERY_TOPOLOGY || ty == DataType::DISCOVERY_SCHEMA ||
           ty == DataType::DISCOVERY_TOPOLOGY_REQUEST || ty == DataType::DISCOVERY_SCHEMA_REQUEST ||
           ty == DataType::MANAGED_VARIABLE_REQUEST || ty == DataType::MANAGED_VARIABLE_VALUE ||
           ty == DataType::DISCOVERY_LEAVE || ty == DataType::DISCOVERY_LINK_CAPABILITIES ||
           ty == DataType::DISCOVERY_ADDRESS;
}

/// `AddressView`: borrowed, fully validated address summary (borrows the payload).
struct AddressView {
    std::string_view hostname;
    uint32_t address = 0;
    uint32_t requested_address = 0;
    uint8_t mode = 0;
    uint8_t state = 0;
    uint64_t birth_ms = 0;
    uint64_t owner_hash = 0;
    std::span<const uint8_t> reachable_endpoints;
    std::span<const uint8_t> reachable_network_variables;
    std::span<const uint8_t> reachable_timesync_sources;
    LinkCapabilities link_capabilities;

    std::vector<DataEndpoint> endpoints() const;
    std::vector<DataType> variables() const;
    std::vector<std::string_view> sources() const;
};

/// `decode_address_view`.
Result<AddressView> decode_address_view(std::span<const uint8_t> payload);
/// `decode_discovery_link_capabilities`.
Result<LinkCapabilities> decode_discovery_link_capabilities(const Packet& pkt);

namespace codec {
/// discovery/codec.rs `read_u8`.
Result<uint8_t> read_u8(std::span<const uint8_t> payload, size_t& cursor, const char* label);
/// discovery/codec.rs `read_u32`.
Result<uint32_t> read_u32(std::span<const uint8_t> payload, size_t& cursor, const char* label);
/// discovery/codec.rs `borrowed_schema_string` (u32 length + UTF-8).
Result<std::string_view> borrowed_schema_string(std::span<const uint8_t> payload, size_t& cursor, const char* label);
}  // namespace codec

}  // namespace sedsnet::discovery
