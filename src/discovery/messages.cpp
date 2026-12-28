// Port of src/discovery/messages.rs: announce, request, leave, link
// capability, address, managed variable and time source discovery messages.
#include <algorithm>
#include <cstring>

#include "discovery.hpp"
#include "macros.hpp"
#include "small_sort.hpp"

namespace sedsnet::discovery {

using namespace codec;

namespace {

size_t remaining(std::span<const uint8_t> payload, size_t cursor) {
    return payload.size() > cursor ? payload.size() - cursor : 0;
}

Result<Packet> discovery_packet(DataType ty, std::string_view sender, uint64_t timestamp_ms,
                                std::vector<uint8_t> payload) {
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    return Packet::make(ty, eps, sender, timestamp_ms, SharedSlice<uint8_t>::from_vector(std::move(payload)));
}

template <class T>
void sort_dedup(std::vector<T>& v) {
    small_sort::sort(std::span<T>(v));
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

void push_link_capabilities(std::vector<uint8_t>& payload, const LinkCapabilities& caps) {
    payload.push_back(caps.version);
    push_le<uint32_t>(payload, caps.flags);
    payload.push_back(caps.profile);
    push_le<uint32_t>(payload, caps.max_frame_bytes);
    push_le<uint32_t>(payload, caps.compact_header_target_bytes);
    push_le<uint32_t>(payload, caps.max_side_transport_templates);
}

Result<LinkCapabilities> decode_link_capabilities_payload(std::span<const uint8_t> payload) {
    if (payload.size() != 18) return Err(TelemetryError::Unpack("discovery link capabilities width"));
    LinkCapabilities caps;
    caps.version = payload[0];
    caps.flags = read_le<uint32_t>(payload.data() + 1);
    caps.profile = payload[5];
    caps.max_frame_bytes = read_le<uint32_t>(payload.data() + 6);
    caps.compact_header_target_bytes = read_le<uint32_t>(payload.data() + 10);
    caps.max_side_transport_templates = read_le<uint32_t>(payload.data() + 14);
    return caps;
}

Result<std::span<const uint8_t>> borrowed_u32s(std::span<const uint8_t> payload, size_t& cursor, size_t count,
                                               const char* label) {
    if (count > remaining(payload, cursor) / 4) return Err(TelemetryError::Unpack(label));
    size_t start = cursor;
    cursor += count * 4;
    return payload.subspan(start, count * 4);
}

Result<Packet> build_timesync_sources(std::string_view sender, uint64_t timestamp_ms,
                                      std::vector<std::string_view> deduped) {
    small_sort::sort(std::span<std::string_view>(deduped));
    deduped.erase(std::unique(deduped.begin(), deduped.end()), deduped.end());
    std::vector<uint8_t> payload;
    push_le<uint32_t>(payload, static_cast<uint32_t>(deduped.size()));
    for (std::string_view source : deduped) {
        if (static_cast<uint64_t>(source.size()) > UINT32_MAX) {
            return Err(TelemetryError::Pack("discovery source id too long"));
        }
        push_le<uint32_t>(payload, static_cast<uint32_t>(source.size()));
        payload.insert(payload.end(), source.begin(), source.end());
    }
    return discovery_packet(DataType::DISCOVERY_TIMESYNC_SOURCES, sender, timestamp_ms, std::move(payload));
}

}  // namespace

Result<Packet> build_discovery_announce(std::string_view sender, uint64_t timestamp_ms,
                                        std::span<const DataEndpoint> endpoints) {
    std::vector<uint32_t> words;
    words.reserve(endpoints.size());
    for (DataEndpoint ep : endpoints) words.push_back(ep.as_u32());
    return discovery_packet(DataType::DISCOVERY_ANNOUNCE, sender, timestamp_ms, detail::encode_u32_slice_le(words));
}

Result<std::vector<DataEndpoint>> decode_discovery_announce(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_ANNOUNCE) return Err(TelemetryError::InvalidType());
    return decode_discovery_payload(pkt.payload());
}

Result<std::vector<DataEndpoint>> decode_discovery_payload(std::span<const uint8_t> payload) {
    if (payload.size() % 4 != 0) return Err(TelemetryError::Unpack("discovery payload width"));
    std::vector<DataEndpoint> endpoints;
    endpoints.reserve(payload.size() / 4);
    for (size_t off = 0; off + 4 <= payload.size(); off += 4) {
        DataEndpoint ep(read_le<uint32_t>(payload.data() + off));
        if (is_discovery_endpoint(ep)) continue;
        endpoints.push_back(ep);
    }
    sort_dedup(endpoints);
    return endpoints;
}

Result<Packet> build_discovery_timesync_sources(std::string_view sender, uint64_t timestamp_ms,
                                                std::span<const std::string_view> sources) {
    return build_timesync_sources(sender, timestamp_ms, std::vector<std::string_view>(sources.begin(), sources.end()));
}

Result<Packet> build_discovery_timesync_sources(std::string_view sender, uint64_t timestamp_ms,
                                                std::span<const std::string> sources) {
    std::vector<std::string_view> views(sources.begin(), sources.end());
    return build_timesync_sources(sender, timestamp_ms, std::move(views));
}

Result<Packet> build_discovery_topology_request(std::string_view sender, uint64_t timestamp_ms) {
    return discovery_packet(DataType::DISCOVERY_TOPOLOGY_REQUEST, sender, timestamp_ms, {});
}

Result<Packet> build_discovery_schema_request(std::string_view sender, uint64_t timestamp_ms) {
    return discovery_packet(DataType::DISCOVERY_SCHEMA_REQUEST, sender, timestamp_ms, {});
}

std::optional<std::span<const uint8_t>> schema_request_targets(std::span<const uint8_t> payload) {
    static constexpr uint8_t MAGIC[4] = {'S', 'R', 'Q', 0x01};
    if (payload.size() < 5 || std::memcmp(payload.data(), MAGIC, 4) != 0) return std::nullopt;
    size_t count = payload[4];
    if (count == 0 || count > SCHEMA_REQUEST_MAX_TARGETS || payload.size() != 5 + count * 4) return std::nullopt;
    std::span<const uint8_t> targets = payload.subspan(5);
    static constexpr uint8_t ZERO[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* target = targets.data() + i * 4;
        if (std::memcmp(target, ZERO, 4) == 0) return std::nullopt;
        for (size_t old = 0; old < i; ++old) {
            if (std::memcmp(targets.data() + old * 4, target, 4) == 0) return std::nullopt;
        }
    }
    return targets;
}

Result<Packet> build_scoped_discovery_schema_request(std::string_view sender, uint64_t timestamp_ms,
                                                     std::span<const uint32_t> addresses) {
    if (addresses.empty() || addresses.size() > SCHEMA_REQUEST_MAX_TARGETS) return Err(TelemetryError::BadArg());
    std::vector<uint8_t> body;
    body.reserve(5 + addresses.size() * 4);
    body.insert(body.end(), {'S', 'R', 'Q', 0x01});
    body.push_back(static_cast<uint8_t>(addresses.size()));
    for (uint32_t address : addresses) push_le<uint32_t>(body, address);
    if (!schema_request_targets(body)) return Err(TelemetryError::BadArg());
    return discovery_packet(DataType::DISCOVERY_SCHEMA_REQUEST, sender, timestamp_ms, std::move(body));
}

Result<Packet> build_discovery_leave(std::string_view sender, uint64_t timestamp_ms) {
    return discovery_packet(DataType::DISCOVERY_LEAVE, sender, timestamp_ms, {});
}

Result<Packet> build_discovery_link_capabilities(std::string_view sender, uint64_t timestamp_ms,
                                                 LinkCapabilities capabilities) {
    std::vector<uint8_t> payload;
    payload.reserve(18);
    push_link_capabilities(payload, capabilities);
    return discovery_packet(DataType::DISCOVERY_LINK_CAPABILITIES, sender, timestamp_ms, std::move(payload));
}

Result<LinkCapabilities> decode_discovery_link_capabilities(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_LINK_CAPABILITIES) return Err(TelemetryError::InvalidType());
    return decode_link_capabilities_payload(pkt.payload());
}

Result<Packet> build_discovery_address(std::string_view sender, uint64_t timestamp_ms,
                                       const AddressAdvertisement& ad) {
    std::vector<uint8_t> payload;
    payload.push_back(2);
    payload.push_back(ad.mode);
    payload.push_back(ad.state);
    push_le<uint32_t>(payload, ad.address);
    push_le<uint32_t>(payload, ad.requested_address);
    push_le<uint64_t>(payload, ad.birth_ms);
    push_le<uint64_t>(payload, ad.owner_hash);
    SEDS_TRY(encode_string(payload, ad.hostname));
    std::vector<DataEndpoint> endpoints = ad.reachable_endpoints;
    std::erase_if(endpoints, [](DataEndpoint ep) { return is_discovery_endpoint(ep); });
    sort_dedup(endpoints);
    if (static_cast<uint64_t>(endpoints.size()) > UINT32_MAX) {
        return Err(TelemetryError::Pack("discovery address endpoint count"));
    }
    push_le<uint32_t>(payload, static_cast<uint32_t>(endpoints.size()));
    for (DataEndpoint ep : endpoints) push_le<uint32_t>(payload, ep.as_u32());
    std::vector<DataType> network_variables = ad.reachable_network_variables;
    sort_dedup(network_variables);
    if (static_cast<uint64_t>(network_variables.size()) > UINT32_MAX) {
        return Err(TelemetryError::Pack("discovery address network variable count"));
    }
    push_le<uint32_t>(payload, static_cast<uint32_t>(network_variables.size()));
    for (DataType ty : network_variables) push_le<uint32_t>(payload, ty.as_u32());
    std::vector<std::string> sources = ad.reachable_timesync_sources;
    sort_dedup_strings(sources);
    if (static_cast<uint64_t>(sources.size()) > UINT32_MAX) {
        return Err(TelemetryError::Pack("discovery address source count"));
    }
    push_le<uint32_t>(payload, static_cast<uint32_t>(sources.size()));
    for (const std::string& source : sources) SEDS_TRY(encode_string(payload, source));
    push_link_capabilities(payload, ad.link_capabilities);
    return discovery_packet(DataType::DISCOVERY_ADDRESS, sender, timestamp_ms, std::move(payload));
}

std::vector<DataEndpoint> AddressView::endpoints() const {
    std::vector<DataEndpoint> out;
    for (size_t off = 0; off + 4 <= reachable_endpoints.size(); off += 4) {
        DataEndpoint ep(read_le<uint32_t>(reachable_endpoints.data() + off));
        if (!is_discovery_endpoint(ep)) out.push_back(ep);
    }
    return out;
}

std::vector<DataType> AddressView::variables() const {
    std::vector<DataType> out;
    for (size_t off = 0; off + 4 <= reachable_network_variables.size(); off += 4) {
        DataType ty(read_le<uint32_t>(reachable_network_variables.data() + off));
        if (!is_discovery_type(ty)) out.push_back(ty);
    }
    return out;
}

std::vector<std::string_view> AddressView::sources() const {
    std::vector<std::string_view> out;
    size_t cursor = 0;
    while (cursor != reachable_timesync_sources.size()) {
        auto s = borrowed_schema_string(reachable_timesync_sources, cursor, "discovery address source");
        if (s.is_err()) break;
        if (!s.value().empty()) out.push_back(s.value());
    }
    return out;
}

Result<AddressView> decode_address_view(std::span<const uint8_t> payload) {
    size_t cursor = 0;
    SEDS_TRY_ASSIGN(uint8_t version, read_u8(payload, cursor, "discovery address version"));
    if (version != 1 && version != 2) return Err(TelemetryError::Unpack("discovery address version"));
    AddressView view;
    SEDS_TRY_ASSIGN(view.mode, read_u8(payload, cursor, "discovery address mode"));
    SEDS_TRY_ASSIGN(view.state, read_u8(payload, cursor, "discovery address state"));
    SEDS_TRY_ASSIGN(view.address, read_u32(payload, cursor, "discovery address current"));
    SEDS_TRY_ASSIGN(view.requested_address, read_u32(payload, cursor, "discovery address requested"));
    if (remaining(payload, cursor) < 8) return Err(TelemetryError::Unpack("discovery address birth"));
    view.birth_ms = read_le<uint64_t>(payload.data() + cursor);
    cursor += 8;
    if (remaining(payload, cursor) < 8) return Err(TelemetryError::Unpack("discovery address owner"));
    view.owner_hash = read_le<uint64_t>(payload.data() + cursor);
    cursor += 8;
    SEDS_TRY_ASSIGN(view.hostname, borrowed_schema_string(payload, cursor, "discovery address hostname"));
    SEDS_TRY_ASSIGN(uint32_t endpoint_count, read_u32(payload, cursor, "discovery address endpoint count"));
    SEDS_TRY_ASSIGN(view.reachable_endpoints,
                    borrowed_u32s(payload, cursor, endpoint_count, "discovery address endpoint count"));
    if (version >= 2) {
        SEDS_TRY_ASSIGN(uint32_t count, read_u32(payload, cursor, "discovery address network variable count"));
        SEDS_TRY_ASSIGN(view.reachable_network_variables,
                        borrowed_u32s(payload, cursor, count, "discovery address network variable count"));
    }
    SEDS_TRY_ASSIGN(uint32_t count, read_u32(payload, cursor, "discovery address source count"));
    if (count > remaining(payload, cursor) / 4) return Err(TelemetryError::Unpack("discovery address source count"));
    size_t source_start = cursor;
    for (uint32_t i = 0; i < count; ++i) {
        SEDS_TRY(borrowed_schema_string(payload, cursor, "discovery address source"));
    }
    view.reachable_timesync_sources = payload.subspan(source_start, cursor - source_start);
    // Both wire messages carry the same fixed 18-byte link contract.
    SEDS_TRY_ASSIGN(view.link_capabilities, decode_link_capabilities_payload(payload.subspan(cursor)));
    if (view.hostname.empty() || view.address == 0) return Err(TelemetryError::Unpack("bad discovery address"));
    return view;
}

Result<AddressAdvertisement> decode_discovery_address(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_ADDRESS) return Err(TelemetryError::InvalidType());
    SEDS_TRY_ASSIGN(AddressView ad, decode_address_view(pkt.payload()));
    SEDS_TRY_ASSIGN(std::vector<DataEndpoint> reachable_endpoints,
                    detail::bounded_wire_vec<DataEndpoint>(ad.reachable_endpoints, 0,
                                                           ad.reachable_endpoints.size() / 4, 4,
                                                           "discovery address endpoint count"));
    for (DataEndpoint ep : ad.endpoints()) reachable_endpoints.push_back(ep);
    sort_dedup(reachable_endpoints);
    SEDS_TRY_ASSIGN(std::vector<DataType> reachable_network_variables,
                    detail::bounded_wire_vec<DataType>(ad.reachable_network_variables, 0,
                                                       ad.reachable_network_variables.size() / 4, 4,
                                                       "discovery address network variable count"));
    for (DataType ty : ad.variables()) reachable_network_variables.push_back(ty);
    sort_dedup(reachable_network_variables);
    std::vector<std::string_view> sources = ad.sources();
    SEDS_TRY_ASSIGN(std::vector<std::string> reachable_timesync_sources,
                    detail::bounded_wire_vec<std::string>(ad.reachable_timesync_sources, 0, sources.size(), 4,
                                                          "discovery address source count"));
    for (std::string_view s : sources) reachable_timesync_sources.emplace_back(s);
    sort_dedup_strings(reachable_timesync_sources);
    AddressAdvertisement out;
    out.hostname = std::string(ad.hostname);
    out.address = ad.address;
    out.requested_address = ad.requested_address;
    out.mode = ad.mode;
    out.state = ad.state;
    out.birth_ms = ad.birth_ms;
    out.owner_hash = ad.owner_hash;
    out.reachable_endpoints = std::move(reachable_endpoints);
    out.reachable_network_variables = std::move(reachable_network_variables);
    out.reachable_timesync_sources = std::move(reachable_timesync_sources);
    out.link_capabilities = ad.link_capabilities;
    return out;
}

Result<Packet> build_managed_variable_request(std::string_view sender, uint64_t timestamp_ms, DataType ty) {
    const uint32_t words[] = {ty.as_u32()};
    return discovery_packet(DataType::MANAGED_VARIABLE_REQUEST, sender, timestamp_ms,
                            detail::encode_u32_slice_le(words));
}

Result<DataType> decode_managed_variable_request(const Packet& pkt) {
    if (pkt.data_type() != DataType::MANAGED_VARIABLE_REQUEST) return Err(TelemetryError::InvalidType());
    std::span<const uint8_t> payload = pkt.payload();
    if (payload.size() != 4) return Err(TelemetryError::Unpack("managed variable request width"));
    // Managed-variable requests are routable by their stable wire id; the
    // relay need not have received that type's schema yet.
    return DataType(read_le<uint32_t>(payload.data()));
}

Result<std::vector<std::string>> decode_discovery_timesync_sources(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_TIMESYNC_SOURCES) return Err(TelemetryError::InvalidType());
    return decode_discovery_timesync_sources_payload(pkt.payload());
}

Result<std::vector<std::string>> decode_discovery_timesync_sources_payload(std::span<const uint8_t> payload) {
    if (payload.size() < 4) return Err(TelemetryError::Unpack("discovery timesync source count"));
    size_t count = read_le<uint32_t>(payload.data());
    size_t cursor = 4;
    SEDS_TRY_ASSIGN(std::vector<std::string> out,
                    detail::bounded_wire_vec<std::string>(payload, cursor, count, 4,
                                                          "discovery timesync source count"));
    for (size_t i = 0; i < count; ++i) {
        if (remaining(payload, cursor) < 4) return Err(TelemetryError::Unpack("discovery timesync source len"));
        size_t len = read_le<uint32_t>(payload.data() + cursor);
        cursor += 4;
        if (remaining(payload, cursor) < len) return Err(TelemetryError::Unpack("discovery timesync source bytes"));
        std::span<const uint8_t> raw = payload.subspan(cursor, len);
        cursor += len;
        if (!packet::detail::utf8_valid(raw)) return Err(TelemetryError::Unpack("discovery timesync source utf8"));
        if (!raw.empty()) out.emplace_back(reinterpret_cast<const char*>(raw.data()), raw.size());
    }
    if (cursor != payload.size()) return Err(TelemetryError::Unpack("discovery timesync trailing bytes"));
    sort_dedup(out);
    return out;
}

}  // namespace sedsnet::discovery
