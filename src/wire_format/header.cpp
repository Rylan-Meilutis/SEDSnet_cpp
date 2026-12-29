// Port of src/wire_format/header.rs: endpoint helpers and frame header parsing.
#include "wire_format.hpp"

namespace sedsnet::wire_format {

namespace {

Result<SharedSlice<DataEndpoint>> endpoint_slice_from_list(size_t count, std::span<const uint8_t> bytes) {
    // `endpoint_arc_from_iter` over `endpoint_list_iter(bytes)`: the
    // iterator stops at the end of the bytes or at the first undecodable ID.
    // The IDs are written straight into the final shared slice
    // (`Arc::new_uninit_slice(count)`), with no temporary vector.
    ByteReader r(bytes);
    size_t written = 0;
    bool overflow = false;
    auto decode_into = [&](DataEndpoint* slots) {
        while (r.remaining() != 0) {
            auto id = read_uleb128(r);
            if (id.is_err() || id.value() > UINT32_MAX) break;
            if (written == count) {
                overflow = true;
                return;
            }
            if (slots != nullptr) slots[written] = DataEndpoint(static_cast<uint32_t>(id.value()));
            ++written;
        }
    };
    SharedSlice<DataEndpoint> out;
    if (count == 0) {
        decode_into(nullptr);  // An empty slice owns no allocation.
    } else {
        out = SharedSlice<DataEndpoint>::build(count, decode_into);
    }
    if (overflow || written != count) return Err(TelemetryError::Unpack("endpoint count mismatch"));
    return out;
}

Result<std::span<const uint8_t>> read_endpoint_list(ByteReader& r, size_t count) {
    size_t start = r.off;
    std::optional<uint32_t> previous;
    for (size_t i = 0; i < count; ++i) {
        SEDS_TRY_ASSIGN(uint64_t raw, read_uleb128(r));
        if (raw > UINT32_MAX) return Err(TelemetryError::Unpack("endpoint too large"));
        uint32_t id = static_cast<uint32_t>(raw);
        if (previous && id <= *previous) {
            return Err(TelemetryError::Unpack("endpoint list is not unique and sorted"));
        }
        previous = id;
    }
    return r.buf.subspan(start, r.off - start);
}

#if SEDSNET_FEATURE_STD
bool endpoint_list_equals(std::span<const uint8_t> bytes, std::span<const DataEndpoint> eps) {
    ByteReader r(bytes);
    size_t i = 0;
    while (r.remaining() != 0) {
        auto id = read_uleb128(r);
        if (id.is_err() || id.value() > UINT32_MAX) break;  // iterator ends
        if (i >= eps.size() || eps[i].value != id.value()) return false;
        ++i;
    }
    return i == eps.size();
}
#endif

Result<SharedSlice<DataEndpoint>> schema_endpoints_from_type(DataType ty) {
    auto meta = config::try_get_message_meta(ty);
    if (!meta) return Err(TelemetryError::InvalidType());
    auto schema = meta->endpoints_ref();
    bool sorted = true;
    for (size_t i = 1; i < schema.size(); ++i) {
        if (!(schema[i - 1].value < schema[i].value)) {
            sorted = false;
            break;
        }
    }
    if (sorted) return meta->endpoints;
    EndpointList unique = unique_sorted_endpoints(schema);
    return SharedSlice<DataEndpoint>::copy_from(unique.as_slice());
}

}  // namespace

EndpointList unique_sorted_endpoints(std::span<const DataEndpoint> endpoints) {
    return EndpointList::sorted_unique(endpoints);
}

size_t endpoint_list_size(std::span<const DataEndpoint> eps) {
    size_t total = 0;
    for (DataEndpoint ep : unique_sorted_endpoints(eps)) total += uleb128_size(ep.value);
    return total;
}

bool endpoints_match_schema(DataType ty, std::span<const DataEndpoint> eps) {
    MessageMeta meta = message_meta(ty);
    EndpointList a = unique_sorted_endpoints(eps);
    EndpointList b = unique_sorted_endpoints(meta.endpoints_ref());
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

Result<SharedSlice<DataEndpoint>> endpoints_of_header(const FrameHeader& header, std::optional<DataType> ty) {
    if (header.endpoint_list) {
#if SEDSNET_FEATURE_STD
        if (ty) {
            if (auto meta = config::try_get_message_meta(*ty)) {
                if (endpoint_list_equals(*header.endpoint_list, meta->endpoints_ref())) return meta->endpoints;
            }
        }
#endif
        return endpoint_slice_from_list(header.endpoint_count, *header.endpoint_list);
    }
    if (!ty) return Err(TelemetryError::InvalidType());
    return schema_endpoints_from_type(*ty);
}

Result<FrameHeader> parse_frame_header(std::span<const uint8_t> data) {
    ByteReader r(data);
    SEDS_TRY_ASSIGN(auto fb, r.read_bytes(1));
    uint8_t flags = fb[0];
    if (is_marker_byte(flags)) return Err(TelemetryError::Unpack("not a canonical frame"));
    SEDS_TRY_ASSIGN(uint64_t ty_raw, read_uleb128(r));
    SEDS_TRY_ASSIGN(uint32_t ty, data_type_id_from_wire(ty_raw));
    SEDS_TRY_ASSIGN(uint64_t source_raw, read_uleb128(r));
    if (source_raw > UINT32_MAX) return Err(TelemetryError::Unpack("source address too large"));
    uint32_t source_address = static_cast<uint32_t>(source_raw);
    uint16_t time_epoch = 0;
    if ((flags & FLAG_TIME_EPOCH) != 0) {
        SEDS_TRY_ASSIGN(uint64_t epoch, read_uleb128(r));
        if (epoch == 0 || epoch > packet::MAX_TIME_EPOCH) return Err(TelemetryError::Unpack("time epoch"));
        time_epoch = static_cast<uint16_t>(epoch);
    }
    std::optional<std::span<const uint8_t>> endpoint_list;
    size_t endpoint_count = 0;
    switch (flags & FLAG_ENDPOINTS_MASK) {
        case ENDPOINTS_ONE: {
            SEDS_TRY_ASSIGN(endpoint_list, read_endpoint_list(r, 1));
            endpoint_count = 1;
            break;
        }
        case ENDPOINTS_LIST: {
            SEDS_TRY_ASSIGN(uint64_t count, read_uleb128(r));
            if (count > UINT8_MAX || count == 1) return Err(TelemetryError::Unpack("endpoint count"));
            SEDS_TRY_ASSIGN(endpoint_list, read_endpoint_list(r, static_cast<size_t>(count)));
            endpoint_count = static_cast<size_t>(count);
            break;
        }
        default: break;
    }
    std::optional<std::span<const uint8_t>> contract;
    if ((flags & FLAG_WIRE_CONTRACT) != 0) {
        SEDS_TRY_ASSIGN(uint64_t len, read_uleb128(r));
        if (len > SIZE_MAX || len == 0) return Err(TelemetryError::Unpack("wire contract length"));
        SEDS_TRY_ASSIGN(contract, r.read_bytes(static_cast<size_t>(len)));
    }
    size_t static_end = r.off;
    SEDS_TRY_ASSIGN(uint64_t timestamp_ms, read_uleb128(r));
    std::optional<size_t> size;
    if ((flags & FLAGS_SIZED_PAYLOAD) != 0) {
        SEDS_TRY_ASSIGN(uint64_t s, read_uleb128(r));
        if (s > SIZE_MAX) return Err(TelemetryError::Unpack("payload too large"));
        size = static_cast<size_t>(s);
    }
    uint16_t nonce = 0;
    if ((flags & FLAG_PACKET_NONCE) != 0) {
        SEDS_TRY_ASSIGN(uint64_t n, read_uleb128(r));
        if (n > UINT16_MAX) return Err(TelemetryError::Unpack("packet nonce too large"));
        nonce = static_cast<uint16_t>(n);
    }
    FrameHeader header;
    header.flags = flags;
    header.ty = ty;
    header.source_address = source_address;
    header.time_epoch = time_epoch;
    header.endpoint_list = endpoint_list;
    header.endpoint_count = endpoint_count;
    header.contract = contract;
    header.static_end = static_end;
    header.timestamp_ms = timestamp_ms;
    header.size = size;
    header.nonce = nonce;
    header.reliable_off = r.off;
    header.origin_off = r.off;
    header.payload_off = r.off;
    bool ack_only = false;
    if ((flags & FLAG_RELIABLE_HEADER_PRESENT) != 0 || header.contract_declares_reliable()) {
        SEDS_TRY_ASSIGN(ReliableHeader reliable, read_reliable_header_encoded(r));
        ack_only = (reliable.flags & RELIABLE_FLAG_ACK_ONLY) != 0;
        header.reliable = reliable;
        header.origin_off = r.off;
    }
    if (type_carries_origin(ty) && !ack_only) {
        SEDS_TRY_ASSIGN(header.origin, read_origin(r));
    }
    header.payload_off = r.off;
    if (endpoint_count == 0 && endpoint_list.has_value() &&
        (!header.reliable || (header.reliable->flags & RELIABLE_FLAG_ACK_ONLY) == 0)) {
        return Err(TelemetryError::EmptyEndpoints());
    }
    return header;
}

Result<uint32_t> data_type_id_from_wire(uint64_t ty_v) {
    if (ty_v > UINT32_MAX) return Err(TelemetryError::Unpack("type too large"));
    return static_cast<uint32_t>(ty_v);
}

}  // namespace sedsnet::wire_format
