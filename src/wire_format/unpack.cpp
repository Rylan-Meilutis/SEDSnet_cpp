// Port of src/wire_format/unpack.rs: full packet unpacking (decode).
#include "memory_admission.hpp"
#include "wire_format.hpp"

namespace sedsnet::wire_format {

namespace {

Result<Packet> unpack_packet_frame(std::span<const uint8_t> buf, bool managed, bool verify) {
    using config::tuning_detail::saturating_add;
    using config::tuning_detail::saturating_mul;
    SEDS_TRY_ASSIGN(auto data, frame_data(buf, verify));
    if (data.empty()) return Err(TelemetryError::Unpack("short prelude"));
    SEDS_TRY_ASSIGN(FrameHeader header, parse_frame_header(data));
    uint8_t flags = header.flags;
    bool payload_is_compressed = (flags & FLAG_COMPRESSED_PAYLOAD) != 0;
    bool payload_is_encrypted = (flags & FLAG_E2E_ENCRYPTED_PAYLOAD) != 0;
    if (header.reliable && (header.reliable->flags & RELIABLE_FLAG_ACK_ONLY) != 0) {
        return Err(TelemetryError::Unpack("reliable control frame"));
    }
    std::span<const uint8_t> payload_region = data.subspan(header.payload_off);
    size_t dsz = header.size.value_or(payload_region.size());
    if (payload_is_compressed && payload_region.empty()) return Err(TelemetryError::Unpack("short buffer"));
    SharedStr sender_str = sender_name_for_address(header.source_address);
    std::optional<DataType> known_ty = DataType::try_from_u32(header.ty);
    SEDS_TRY_ASSIGN(SharedSlice<DataEndpoint> eps, endpoints_of_header(header, known_ty));
    size_t nep = eps.size();

    SEDS_TRY_ASSIGN(WireContract contract, decode_wire_contract(header.contract));
    std::optional<DataType> ty_opt = known_ty;
    if (!ty_opt && contract.shape) ty_opt = DataType(header.ty);
    if (!ty_opt) return Err(TelemetryError::InvalidType());
    DataType ty = *ty_opt;
    std::optional<ReliableHeader> reliable_hdr = header.reliable;

    size_t payload_copies = (payload_is_compressed ? 3 : 1) + (payload_is_encrypted ? 1 : 0);
    bool small_ack = (ty == DataType::RELIABLE_ACK || ty == DataType::RELIABLE_PARTIAL_ACK) && dsz <= 32 &&
                     payload_copies == 1;
    size_t owners = contract.target_senders ? contract.target_senders->size() : 0;
    bool discovery_only = eps.size() == 1 && eps[0] == DataEndpoint::DISCOVERY;
    if (memory_admission::supports_work_kinds() && !small_ack && buf.size() <= 128 &&
        (flags & FLAGS_SIZED_PAYLOAD) == 0 &&
        (memory_admission::protected_discovery_request_shape(ty, dsz == 0, discovery_only, owners, contract.shape) ||
         memory_admission::protected_control_shape(ty, nep, owners, contract.shape, reliable_hdr.has_value(),
                                                   managed))) {
        SEDS_TRY(memory_admission::check_small_protected_decode(buf.size()));
    } else {
        SEDS_TRY(memory_admission::check(small_ack ? 512 : saturating_add(saturating_mul(dsz, payload_copies), 512),
                                         saturating_add(dsz, 32)));
    }

    std::vector<uint8_t> payload_wire_owned;
    std::span<const uint8_t> payload_wire = payload_region;
    if (payload_is_encrypted) {
        ByteReader r(data, header.payload_off);
        SEDS_TRY_ASSIGN(payload_wire_owned, read_encrypted_payload(r, data.first(header.payload_off), dsz));
        payload_wire = payload_wire_owned;
    }
    config::StandardSmallPayload payload;
    if (payload_is_compressed) {
        SEDS_TRY_ASSIGN(std::vector<uint8_t> decompressed, payload_compression::decompress(payload_wire, dsz));
        SEDS_TRY(memory_admission::check(saturating_add(dsz, 512), saturating_add(dsz, 32)));
        payload = config::StandardSmallPayload::make(decompressed);
    } else {
        if (payload_wire.size() != dsz) return Err(TelemetryError::Unpack("payload length mismatch"));
        payload = config::StandardSmallPayload::make(payload_wire);
    }

    std::optional<ReliableOrigin> origin = header.origin;
    SEDS_TRY_ASSIGN(Packet pkt, Packet::new_with_owned_wire_contract(ty, std::move(eps), std::move(sender_str),
                                                                     header.timestamp_ms, header.nonce,
                                                                     std::move(payload), contract.shape,
                                                                     std::move(contract.target_senders)));
    pkt.set_time_epoch(header.time_epoch);
    pkt.set_reliable_origin(origin);
    return pkt;
}

}  // namespace

Result<Packet> unpack_packet(std::span<const uint8_t> buf) { return unpack_packet_with_role(buf, false); }

Result<Packet> unpack_packet_with_role(std::span<const uint8_t> buf, bool managed) {
    return unpack_packet_frame(buf, managed, true);
}

Result<Packet> unpack_packet_with_role_unchecked(std::span<const uint8_t> buf, bool managed) {
    return unpack_packet_frame(buf, managed, false);
}

}  // namespace sedsnet::wire_format
