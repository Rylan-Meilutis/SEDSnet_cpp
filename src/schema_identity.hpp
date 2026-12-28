// Port of src/schema_identity.rs (mounted upstream as `config::schema_identity`
// and shared with build.rs): name-derived wire identities.
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace sedsnet::schema_identity {

namespace detail {
constexpr bool equal(std::string_view a, std::string_view b) { return a == b; }
}  // namespace detail

/// `name_id`: FNV-1a (namespaced) folded into the application ID range.
constexpr uint32_t name_id(std::string_view name, uint32_t ns) {
    uint32_t hash = 0x811c9dc5u ^ ns;
    for (char c : name) {
        hash = (hash ^ static_cast<uint32_t>(static_cast<uint8_t>(c))) * 0x01000193u;
    }
    return 0x10000u | (hash & 0x0fffffffu);
}

/// `endpoint_id`.
constexpr uint32_t endpoint_id(std::string_view name) {
    uint32_t hashed = name_id(name, 0x4550);
    std::string_view reserved;
    uint32_t id = 0;
    switch (hashed) {
        case 179412986u: reserved = "SEDSNET_ERROR"; id = 202; break;
        case 108886069u: reserved = "SEDSNET_TIME_SYNC"; id = 200; break;
        case 216355494u: reserved = "SEDSNET_DISCOVERY"; id = 201; break;
        default: return hashed;
    }
    return detail::equal(name, reserved) ? id : hashed;
}

/// `type_id`.
constexpr uint32_t type_id(std::string_view name) {
    uint32_t hashed = name_id(name, 0x5459);
    std::string_view reserved;
    uint32_t id = 0;
    switch (hashed) {
        case 58436129u: reserved = "SEDSNET_ERROR"; id = 0; break;
        case 106117325u: reserved = "SEDSNET_RELIABLE_ACK"; id = 1; break;
        case 196062750u: reserved = "SEDSNET_RELIABLE_PACKET_REQUEST"; id = 2; break;
        case 148884243u: reserved = "SEDSNET_RELIABLE_PARTIAL_ACK"; id = 3; break;
        case 109685708u: reserved = "SEDSNET_TIME_SYNC_ANNOUNCE"; id = 4; break;
        case 170500828u: reserved = "SEDSNET_TIME_SYNC_REQUEST"; id = 5; break;
        case 205765904u: reserved = "SEDSNET_TIME_SYNC_RESPONSE"; id = 6; break;
        case 30659965u: reserved = "SEDSNET_DISCOVERY_ANNOUNCE"; id = 7; break;
        case 235996729u: reserved = "SEDSNET_DISCOVERY_TIMESYNC_SOURCES"; id = 8; break;
        case 240880835u: reserved = "SEDSNET_DISCOVERY_TOPOLOGY"; id = 9; break;
        case 180082409u: reserved = "SEDSNET_DISCOVERY_SCHEMA"; id = 10; break;
        case 9124173u: reserved = "SEDSNET_DISCOVERY_TOPOLOGY_REQUEST"; id = 11; break;
        case 259220559u: reserved = "SEDSNET_DISCOVERY_SCHEMA_REQUEST"; id = 12; break;
        case 190130393u: reserved = "SEDSNET_MANAGED_VARIABLE_REQUEST"; id = 13; break;
        case 148495321u: reserved = "SEDSNET_MANAGED_VARIABLE_VALUE"; id = 14; break;
        case 79804237u: reserved = "SEDSNET_DISCOVERY_LEAVE"; id = 15; break;
        case 155796665u: reserved = "SEDSNET_DISCOVERY_LINK_CAPABILITIES"; id = 16; break;
        case 133165958u: reserved = "SEDSNET_DISCOVERY_ADDRESS"; id = 17; break;
        case 32457485u: reserved = "SEDSNET_P2P_MESSAGE"; id = 18; break;
        default: return hashed;
    }
    return detail::equal(name, reserved) ? id : hashed;
}

/// `Result<u32, &'static str>` of the resolvers.
struct ResolveResult {
    uint32_t id = 0;
    const char* error = nullptr;  // non-null on failure
    bool is_ok() const { return error == nullptr; }
    bool is_err() const { return error != nullptr; }
    friend bool operator==(const ResolveResult& a, const ResolveResult& b) {
        return a.is_ok() == b.is_ok() && (a.is_ok() ? a.id == b.id : std::string_view(a.error) == b.error);
    }
};
inline ResolveResult resolve_ok(uint32_t id) { return ResolveResult{id, nullptr}; }

/// `resolve_endpoint`.
ResolveResult resolve_endpoint(std::string_view name, std::optional<uint32_t> explicit_id);
/// `resolve_type`.
ResolveResult resolve_type(std::string_view name, std::optional<uint32_t> explicit_id);

}  // namespace sedsnet::schema_identity
