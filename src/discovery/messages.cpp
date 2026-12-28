// PARTIAL PORT: src/discovery/messages.rs — only `decode_address_view`
// (with `AddressView`) and `decode_discovery_link_capabilities` are ported;
// see discovery.hpp for what is still missing.
#include "discovery.hpp"

#include "macros.hpp"

namespace sedsnet::discovery {


namespace {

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
    size_t avail = payload.size() > cursor ? payload.size() - cursor : 0;
    if (count > avail / 4) return Err(TelemetryError::Unpack(label));
    size_t start = cursor;
    cursor += count * 4;
    return payload.subspan(start, count * 4);
}

}  // namespace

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
        auto s = codec::borrowed_schema_string(reachable_timesync_sources, cursor, "discovery address source");
        if (s.is_err()) break;
        if (!s.value().empty()) out.push_back(s.value());
    }
    return out;
}

Result<AddressView> decode_address_view(std::span<const uint8_t> payload) {
    using namespace codec;
    size_t cursor = 0;
    SEDS_TRY_ASSIGN(uint8_t version, read_u8(payload, cursor, "discovery address version"));
    if (version != 1 && version != 2) return Err(TelemetryError::Unpack("discovery address version"));
    AddressView view;
    SEDS_TRY_ASSIGN(view.mode, read_u8(payload, cursor, "discovery address mode"));
    SEDS_TRY_ASSIGN(view.state, read_u8(payload, cursor, "discovery address state"));
    SEDS_TRY_ASSIGN(view.address, read_u32(payload, cursor, "discovery address current"));
    SEDS_TRY_ASSIGN(view.requested_address, read_u32(payload, cursor, "discovery address requested"));
    if (payload.size() - cursor < 8) return Err(TelemetryError::Unpack("discovery address birth"));
    view.birth_ms = read_le<uint64_t>(payload.data() + cursor);
    cursor += 8;
    if (payload.size() - cursor < 8) return Err(TelemetryError::Unpack("discovery address owner"));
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
    size_t avail = payload.size() - cursor;
    if (count > avail / 4) return Err(TelemetryError::Unpack("discovery address source count"));
    size_t source_start = cursor;
    for (uint32_t i = 0; i < count; ++i) {
        SEDS_TRY(borrowed_schema_string(payload, cursor, "discovery address source"));
    }
    view.reachable_timesync_sources = payload.subspan(source_start, cursor - source_start);
    SEDS_TRY_ASSIGN(view.link_capabilities, decode_link_capabilities_payload(payload.subspan(cursor)));
    if (view.hostname.empty() || view.address == 0) return Err(TelemetryError::Unpack("bad discovery address"));
    return view;
}

Result<LinkCapabilities> decode_discovery_link_capabilities(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_LINK_CAPABILITIES) return Err(TelemetryError::InvalidType());
    return decode_link_capabilities_payload(pkt.payload());
}

}  // namespace sedsnet::discovery
