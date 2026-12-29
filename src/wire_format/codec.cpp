// Port of src/wire_format/codec.rs (and the ULEB128 helpers of
// src/wire_format.rs): byte cursor, wire contract, encrypted payload and
// reliable header codecs, CRC framing and the sender address book.
#include <map>

#include "crc32.hpp"
#include "crypto.hpp"
#include "side_transport/frame.hpp"
#include "varint.hpp"
#include "wire_format.hpp"

#if SEDSNET_FEATURE_STD
#include <mutex>
#endif

namespace sedsnet::wire_format {

void write_uleb128(uint64_t v, HeaderWriter& out) {
    while (true) {
        uint8_t byte = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        if (v != 0) byte |= 0x80;
        out.push(byte);
        if (v == 0) break;
    }
}

Result<uint64_t> read_uleb128(ByteReader& r) { return varint::read_u64(r.buf, r.off); }

namespace {

Result<void> write_wire_shape(const MessageElement& shape, HeaderWriter& out) {
    uint8_t dt = config::message_data_type_code(shape.data_type());
    uint8_t cls = config::message_class_code(shape.message_type());
    uint8_t packed = static_cast<uint8_t>(dt | (cls << 4));
    if (shape.is_static()) packed |= 1 << 6;
    out.push(packed);
    if (shape.is_static()) write_uleb128(static_cast<uint64_t>(shape.count), out);
    return Ok();
}

Result<MessageElement> decode_wire_shape(ByteReader& r) {
    SEDS_TRY_ASSIGN(auto b, r.read_bytes(1));
    uint8_t packed = b[0];
    auto dt = config::message_data_type_from_code(packed & 0x0F);
    if (!dt) return Err(TelemetryError::Unpack("wire shape type"));
    auto cls = config::message_class_from_code((packed >> 4) & 0x03);
    if (!cls) return Err(TelemetryError::Unpack("wire shape class"));
    if ((packed & (1 << 6)) != 0) {
        SEDS_TRY_ASSIGN(uint64_t count, read_uleb128(r));
        if (count > SIZE_MAX) return Err(TelemetryError::Unpack("wire shape count"));
        return MessageElement::Static(static_cast<size_t>(count), *dt, *cls);
    }
    return MessageElement::Dynamic(*dt, *cls);
}

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
/// `#[cfg(all(test, feature = "std"))] CRC_VERIFICATIONS`.
thread_local size_t t_crc_verifications = 0;
#endif

#if SEDSNET_FEATURE_STD
struct AddressBook {
    std::mutex mutex;
    std::map<uint32_t, SharedStr> names;
};
AddressBook& address_book() {
    static AddressBook* book = new AddressBook();
    return *book;
}
#endif

SharedStr format_sender_address(uint32_t addr) { return SharedStr("@addr:" + std::to_string(addr)); }

}  // namespace

Result<void> write_wire_contract(std::optional<MessageElement> shape, std::span<const uint64_t> target_senders,
                                 bool has_reliable_header, HeaderWriter& out) {
    uint8_t flags = 0;
    if (!target_senders.empty()) flags |= CONTRACT_FLAG_TARGETS;
    if (shape) flags |= CONTRACT_FLAG_SHAPE;
    if (has_reliable_header) flags |= CONTRACT_FLAG_RELIABLE_HEADER;
    out.push(flags);
    if (shape) SEDS_TRY(write_wire_shape(*shape, out));
    if (!target_senders.empty()) {
        write_uleb128(target_senders.size(), out);
        for (uint64_t hash : target_senders) {
            uint8_t le[8];
            write_le<uint64_t>(hash, le);
            out.extend_from_slice(le);
        }
    }
    return Ok();
}

size_t wire_contract_size(std::optional<MessageElement> shape, std::span<const uint64_t> target_senders) {
    size_t shape_len = 0;
    if (shape) shape_len = shape->is_static() ? 1 + uleb128_size(shape->count) : 1;
    size_t targets_len =
        target_senders.empty() ? 0 : uleb128_size(target_senders.size()) + target_senders.size() * 8;
    return 1 + shape_len + targets_len;
}

size_t contract_field_size(std::optional<MessageElement> shape, std::span<const uint64_t> targets) {
    size_t body = wire_contract_size(shape, targets);
    return uleb128_size(body) + body;
}

Result<WireContract> decode_wire_contract(std::optional<std::span<const uint8_t>> contract) {
    if (!contract) return WireContract{};
    SEDS_TRY_ASSIGN(auto split, split_contract(*contract));
    WireContract out;
    out.shape = split.first;
    if (!split.second.empty()) {
        std::span<const uint8_t> targets = split.second;
        size_t n = targets.size() / 8;
        out.target_senders = SharedSlice<uint64_t>::build(n, [&](uint64_t* dst) {
            for (size_t i = 0; i < n; ++i) dst[i] = read_le<uint64_t>(targets.data() + i * 8);
        });
    }
    return out;
}

Result<std::pair<std::optional<MessageElement>, std::span<const uint8_t>>> split_contract(
    std::span<const uint8_t> body) {
    ByteReader cr(body);
    SEDS_TRY_ASSIGN(auto fb, cr.read_bytes(1));
    uint8_t flags = fb[0];
    if ((flags & ~(CONTRACT_FLAG_TARGETS | CONTRACT_FLAG_SHAPE | CONTRACT_FLAG_RELIABLE_HEADER)) != 0) {
        return Err(TelemetryError::Unpack("wire contract flags"));
    }
    std::optional<MessageElement> shape;
    if ((flags & CONTRACT_FLAG_SHAPE) != 0) {
        SEDS_TRY_ASSIGN(shape, decode_wire_shape(cr));
    }
    std::span<const uint8_t> targets;
    if ((flags & CONTRACT_FLAG_TARGETS) != 0) {
        SEDS_TRY_ASSIGN(uint64_t count, read_uleb128(cr));
        if (count > SIZE_MAX || count == 0 || count > cr.remaining() / 8) {
            return Err(TelemetryError::Unpack("wire contract target count"));
        }
        SEDS_TRY_ASSIGN(targets, cr.read_bytes(static_cast<size_t>(count) * 8));
    }
    if (cr.remaining() != 0) return Err(TelemetryError::Unpack("wire contract trailing bytes"));
    return std::make_pair(shape, targets);
}

uint32_t crc32_bytes(std::span<const uint8_t> data) { return crc32::crc32(data); }

void append_crc32(std::vector<uint8_t>& out) {
    uint32_t crc = crc32_bytes(out);
    push_le<uint32_t>(out, crc);
}

SharedSlice<uint8_t> join_frame_with_crc(std::span<const uint8_t> header, std::span<const uint8_t> payload) {
    return join_frame_parts_with_crc({header, payload});
}

SharedSlice<uint8_t> join_frame_parts_with_crc(std::initializer_list<std::span<const uint8_t>> parts) {
    return side_transport::frame_with_crc_from_parts(parts);
}

Result<std::pair<std::span<const uint8_t>, uint32_t>> split_crc32(std::span<const uint8_t> buf) {
    if (buf.size() < CRC32_BYTES) return Err(TelemetryError::Unpack("short buffer"));
    size_t data_len = buf.size() - CRC32_BYTES;
    uint32_t crc = read_le<uint32_t>(buf.data() + data_len);
    return std::make_pair(buf.first(data_len), crc);
}

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
size_t crc_verification_count() { return t_crc_verifications; }
#endif

Result<std::span<const uint8_t>> verify_crc32(std::span<const uint8_t> buf) {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    t_crc_verifications += 1;
#endif
    SEDS_TRY_ASSIGN(auto split, split_crc32(buf));
    uint32_t actual = crc32_bytes(split.first);
    if (actual != split.second) return Err(TelemetryError::Unpack("crc32 mismatch"));
    return split.first;
}

Result<std::span<const uint8_t>> admitted_data(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(auto split, split_crc32(buf));
    return split.first;
}

Result<std::span<const uint8_t>> frame_data(std::span<const uint8_t> buf, bool verify) {
    return verify ? verify_crc32(buf) : admitted_data(buf);
}

Result<void> verify_frame_crc(std::span<const uint8_t> buf) {
    SEDS_TRY(verify_crc32(buf));
    return Ok();
}

std::array<uint8_t, E2E_NONCE_LEN> e2e_nonce_for_packet(const Packet& pkt) {
    std::array<uint8_t, E2E_NONCE_LEN> nonce{};
    uint32_t source = packet::sender_address_u32(pkt.sender());
    uint32_t rotated = (source << 16) | (source >> 16);
    write_le<uint32_t>(pkt.data_type().as_u32() ^ rotated, nonce.data());
    uint8_t ts[8];
    write_le<uint64_t>(pkt.timestamp() & 0x0000FFFFFFFFFFFFull, ts);
    std::memcpy(nonce.data() + 4, ts, 6);
    write_le<uint16_t>(pkt.nonce(), nonce.data() + 10);
    return nonce;
}

Result<void> write_encrypted_payload(const Packet& pkt, uint32_t key_id, std::span<const uint8_t> plaintext_wire_payload,
                                     std::vector<uint8_t>& out) {
    size_t aad_end = out.size();
    auto nonce = e2e_nonce_for_packet(pkt);
    std::array<uint8_t, 30> fields{};
    HeaderWriter writer(fields, 0);
    write_uleb128(key_id, writer);
    write_uleb128(plaintext_wire_payload.size(), writer);
    write_uleb128(nonce.size(), writer);
    auto written = writer.written();
    out.insert(out.end(), written.begin(), written.end());
    out.insert(out.end(), nonce.begin(), nonce.end());
    size_t tag_len_at = out.size();
    size_t ciphertext_at = tag_len_at + 1 + E2E_TAG_CAP;
    out.resize(ciphertext_at + plaintext_wire_payload.size(), 0);
    std::span<uint8_t> whole(out);
    SEDS_TRY_ASSIGN(auto lens, crypto::seal_with_registered_crypto(
                                   key_id, nonce, whole.first(aad_end), plaintext_wire_payload,
                                   whole.subspan(ciphertext_at), whole.subspan(tag_len_at + 1, E2E_TAG_CAP)));
    size_t ciphertext_len = lens.first;
    size_t tag_len = lens.second;
    if (ciphertext_len > plaintext_wire_payload.size() || tag_len > E2E_TAG_CAP) {
        return Err(TelemetryError::SizeMismatchError());
    }
    out[tag_len_at] = static_cast<uint8_t>(tag_len);
    size_t gap = E2E_TAG_CAP - tag_len;
    if (gap != 0) {
        std::memmove(out.data() + ciphertext_at - gap, out.data() + ciphertext_at, ciphertext_len);
    }
    out.resize(ciphertext_at - gap + ciphertext_len);
    return Ok();
}

Result<std::vector<uint8_t>> read_encrypted_payload(ByteReader& r, std::span<const uint8_t> aad,
                                                    size_t plaintext_len) {
    SEDS_TRY_ASSIGN(uint64_t key_id_raw, read_uleb128(r));
    if (key_id_raw > UINT32_MAX) return Err(TelemetryError::Unpack("e2e key id too large"));
    uint32_t key_id = static_cast<uint32_t>(key_id_raw);
    SEDS_TRY_ASSIGN(uint64_t wire_payload_len_raw, read_uleb128(r));
    if (wire_payload_len_raw > SIZE_MAX) return Err(TelemetryError::Unpack("e2e payload length"));
    size_t wire_payload_len = static_cast<size_t>(wire_payload_len_raw);
    if (wire_payload_len > plaintext_len) return Err(TelemetryError::Unpack("bad e2e payload length"));
    SEDS_TRY_ASSIGN(uint64_t nonce_len_raw, read_uleb128(r));
    if (nonce_len_raw > SIZE_MAX) return Err(TelemetryError::Unpack("e2e nonce length"));
    size_t nonce_len = static_cast<size_t>(nonce_len_raw);
    if (nonce_len == 0 || nonce_len > 64) return Err(TelemetryError::Unpack("bad e2e nonce length"));
    SEDS_TRY_ASSIGN(auto nonce, r.read_bytes(nonce_len));
    SEDS_TRY_ASSIGN(uint64_t tag_len_raw, read_uleb128(r));
    if (tag_len_raw > SIZE_MAX) return Err(TelemetryError::Unpack("e2e tag length"));
    size_t tag_len = static_cast<size_t>(tag_len_raw);
    if (tag_len == 0 || tag_len > E2E_TAG_CAP) return Err(TelemetryError::Unpack("bad e2e tag length"));
    SEDS_TRY_ASSIGN(auto tag, r.read_bytes(tag_len));
    size_t ciphertext_len = r.remaining();
    SEDS_TRY_ASSIGN(auto ciphertext, r.read_bytes(ciphertext_len));
    std::vector<uint8_t> plaintext(wire_payload_len, 0);
    SEDS_TRY_ASSIGN(size_t opened_len,
                    crypto::open_with_registered_crypto(key_id, nonce, aad, ciphertext, tag, plaintext));
    if (opened_len != wire_payload_len) return Err(TelemetryError::SizeMismatchError());
    return plaintext;
}

size_t reliable_wire_size(ReliableHeader h) {
    bool seq_present = h.seq != 0;
    bool ack_present = h.ack != 0 || (h.flags & RELIABLE_FLAG_ACK_ONLY) != 0;
    return 1 + (seq_present ? uleb128_size(h.seq) : 0) + (ack_present ? uleb128_size(h.ack) : 0);
}

void write_reliable_header_encoded(ReliableHeader h, HeaderWriter& out) {
    bool seq_present = h.seq != 0;
    bool ack_present = h.ack != 0 || (h.flags & RELIABLE_FLAG_ACK_ONLY) != 0;
    uint8_t wire_flags = h.flags & RELIABLE_PUBLIC_FLAGS_MASK;
    if (seq_present) wire_flags |= RELIABLE_WIRE_FLAG_SEQ_PRESENT;
    if (ack_present) wire_flags |= RELIABLE_WIRE_FLAG_ACK_PRESENT;
    out.push(wire_flags);
    if (seq_present) write_uleb128(h.seq, out);
    if (ack_present) write_uleb128(h.ack, out);
}

void write_origin(std::optional<ReliableOrigin> origin, HeaderWriter& out) {
    if (origin) {
        uint8_t bytes[4];
        write_le<uint16_t>(origin->epoch, bytes);
        write_le<uint16_t>(origin->seq, bytes + 2);
        out.extend_from_slice(bytes);
    } else {
        const uint8_t zero[2] = {0, 0};
        out.extend_from_slice(zero);
    }
}

Result<std::optional<ReliableOrigin>> read_origin(ByteReader& r) {
    SEDS_TRY_ASSIGN(auto e, r.read_bytes(2));
    uint16_t epoch = read_le<uint16_t>(e.data());
    if (epoch == 0) return std::optional<ReliableOrigin>();
    SEDS_TRY_ASSIGN(auto s, r.read_bytes(2));
    uint16_t seq = read_le<uint16_t>(s.data());
    if (seq == 0) return Err(TelemetryError::Unpack("frame origin"));
    return std::optional<ReliableOrigin>(ReliableOrigin{epoch, seq});
}

Result<ReliableHeader> read_reliable_header_encoded(ByteReader& r) {
    SEDS_TRY_ASSIGN(auto fb, r.read_bytes(1));
    uint8_t wire_flags = fb[0];
    if ((wire_flags & ~(RELIABLE_PUBLIC_FLAGS_MASK | RELIABLE_WIRE_FLAG_SEQ_PRESENT | RELIABLE_WIRE_FLAG_ACK_PRESENT)) !=
        0) {
        return Err(TelemetryError::Unpack("reliable header flags"));
    }
    uint32_t seq = 0;
    if ((wire_flags & RELIABLE_WIRE_FLAG_SEQ_PRESENT) != 0) {
        SEDS_TRY_ASSIGN(uint64_t v, read_uleb128(r));
        if (v > UINT32_MAX) return Err(TelemetryError::Unpack("reliable seq too large"));
        seq = static_cast<uint32_t>(v);
    }
    uint32_t ack = 0;
    if ((wire_flags & RELIABLE_WIRE_FLAG_ACK_PRESENT) != 0) {
        SEDS_TRY_ASSIGN(uint64_t v, read_uleb128(r));
        if (v > UINT32_MAX) return Err(TelemetryError::Unpack("reliable ack too large"));
        ack = static_cast<uint32_t>(v);
    }
    return ReliableHeader{static_cast<uint8_t>(wire_flags & RELIABLE_PUBLIC_FLAGS_MASK), seq, ack};
}

uint32_t source_address_for_sender(std::string_view sender) {
    uint32_t addr = packet::sender_address_u32(sender);
    remember_source_address(addr, sender);
    return addr;
}

#if SEDSNET_FEATURE_STD
void remember_source_address(uint32_t addr, std::string_view sender) {
    AddressBook& book = address_book();
    std::lock_guard<std::mutex> lk(book.mutex);
    // `entry(addr).or_insert_with(..)`: the name is copied only when new.
    if (book.names.find(addr) == book.names.end()) book.names.emplace(addr, SharedStr(sender));
}

SharedStr sender_name_for_address(uint32_t addr) {
    AddressBook& book = address_book();
    std::lock_guard<std::mutex> lk(book.mutex);
    auto it = book.names.find(addr);
    if (it != book.names.end()) return it->second;
    return format_sender_address(addr);
}
#else
void remember_source_address(uint32_t, std::string_view) {}
SharedStr sender_name_for_address(uint32_t addr) { return format_sender_address(addr); }
#endif

}  // namespace sedsnet::wire_format
