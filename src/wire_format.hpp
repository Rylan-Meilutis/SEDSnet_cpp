// Port of src/wire_format.rs and src/wire_format/*: the canonical frame
// format (pack, unpack, peek, sizes, headers, envelopes, codecs).
//
// Canonical frame layout (SEDSnet 10):
//
//   [FLAGS: u8]
//       0x01 payload compressed            (logical size field present)
//       0x02 reliable header present
//       0x04 wire contract present         (inline shape / frozen targets)
//       0x08 packet nonce present
//       0x10 E2E-sealed payload            (logical size field present)
//       0x60 endpoint encoding:
//            0x00 schema default, 0x20 exactly one ID, 0x40 counted list;
//            0x60 never starts a canonical frame (side-transport markers)
//       0x80 time-base epoch present
//   VARINT(type)
//   VARINT(source address)
//   [VARINT(time epoch)]                   1..=65534, flag 0x80
//   [VARINT(endpoint count)]               encoding 0x40
//   [VARINT(endpoint ID)...]               encodings 0x20 / 0x40, sorted, unique
//   [VARINT(contract length), CONTRACT]    flag 0x04
//   VARINT(timestamp ms)
//   [VARINT(logical payload size)]         flags 0x01 / 0x10
//   [VARINT(nonce)]                        flag 0x08
//   [RELIABLE HEADER]                      flag 0x02 or the contract declares it:
//       [FLAGS: u8] 0x01 ACK-only, 0x02 unordered, 0x80 unsequenced,
//                   0x04 hop seq present, 0x08 ACK present
//       [VARINT(hop seq)] [VARINT(ack)]
//   [ORIGIN]                               every type but 1..=18, not ACK-only:
//       [epoch: u16 LE] [seq: u16 LE, only when the epoch is nonzero]
//   PAYLOAD                                runs to the CRC
//   CRC32 (LE)                             over every prior byte
//
// Borrowed views (`FrameHeader`, `RoutingEnvelope`, `RoutingFrameInfo`,
// `TargetSenderSet`) point into the caller's frame bytes, which must outlive
// them (the Rust lifetime `'a`).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "endpoint_list.hpp"
#include "error.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "shared_bytes.hpp"
#include "wire_format/types.hpp"

namespace sedsnet::wire_format {

/// `TelemetryEnvelope`: header-only view of a packed packet.
struct TelemetryEnvelope {
    DataType ty;
    SharedSlice<DataEndpoint> endpoints;
    SharedStr sender;
    uint32_t source_address = 0;
    uint64_t timestamp_ms = 0;
    uint16_t time_epoch = 0;
    std::optional<MessageElement> wire_shape;
    SharedSlice<uint64_t> target_senders;

    friend bool operator==(const TelemetryEnvelope& a, const TelemetryEnvelope& b) {
        return a.ty == b.ty && a.endpoints == b.endpoints && a.sender == b.sender &&
               a.source_address == b.source_address && a.timestamp_ms == b.timestamp_ms &&
               a.time_epoch == b.time_epoch && a.wire_shape == b.wire_shape && a.target_senders == b.target_senders;
    }
};

/// `LAST_CONTROL_TYPE_ID`.
inline constexpr uint32_t LAST_CONTROL_TYPE_ID = 18;
/// `type_carries_origin`: every type but the built-in control types 1..=18.
constexpr bool type_carries_origin(uint32_t ty) { return ty == 0 || ty > LAST_CONTROL_TYPE_ID; }

inline constexpr uint8_t RELIABLE_FLAG_ACK_ONLY = 0x01;
inline constexpr uint8_t RELIABLE_FLAG_UNORDERED = 0x02;
inline constexpr uint8_t RELIABLE_FLAG_UNSEQUENCED = 0x80;
/// `RELIABLE_HEADER_BYTES` (legacy fixed form).
inline constexpr size_t RELIABLE_HEADER_BYTES = 1 + 4 + 4;
/// `CRC32_BYTES`.
inline constexpr size_t CRC32_BYTES = 4;

// Frame flag bits (private consts of wire_format.rs, shared by its submodules).
inline constexpr uint8_t FLAG_COMPRESSED_PAYLOAD = 0x01;
inline constexpr uint8_t FLAG_RELIABLE_HEADER_PRESENT = 0x02;
inline constexpr uint8_t FLAG_WIRE_CONTRACT = 0x04;
inline constexpr uint8_t FLAG_PACKET_NONCE = 0x08;
inline constexpr uint8_t FLAG_E2E_ENCRYPTED_PAYLOAD = 0x10;
inline constexpr uint8_t FLAG_ENDPOINTS_MASK = 0x60;
inline constexpr uint8_t ENDPOINTS_ONE = 0x20;
inline constexpr uint8_t ENDPOINTS_LIST = 0x40;
inline constexpr uint8_t FLAG_TIME_EPOCH = 0x80;
inline constexpr uint8_t FLAGS_SIZED_PAYLOAD = FLAG_COMPRESSED_PAYLOAD | FLAG_E2E_ENCRYPTED_PAYLOAD;
/// `NON_CANONICAL_MARKER`.
inline constexpr uint8_t NON_CANONICAL_MARKER = 0x60;
/// `is_marker_byte`: `first` marks a side-transport frame.
constexpr bool is_marker_byte(uint8_t first) { return (first & NON_CANONICAL_MARKER) == NON_CANONICAL_MARKER; }
inline constexpr uint8_t CONTRACT_FLAG_TARGETS = 0x01;
inline constexpr uint8_t CONTRACT_FLAG_SHAPE = 0x02;
inline constexpr uint8_t CONTRACT_FLAG_RELIABLE_HEADER = 0x04;
inline constexpr uint8_t RELIABLE_WIRE_FLAG_SEQ_PRESENT = 0x04;
inline constexpr uint8_t RELIABLE_WIRE_FLAG_ACK_PRESENT = 0x08;
inline constexpr uint8_t RELIABLE_PUBLIC_FLAGS_MASK =
    RELIABLE_FLAG_ACK_ONLY | RELIABLE_FLAG_UNORDERED | RELIABLE_FLAG_UNSEQUENCED;
inline constexpr size_t E2E_NONCE_LEN = 12;
inline constexpr size_t E2E_TAG_CAP = 32;
static_assert(E2E_TAG_CAP < 0x80, "the tag length is written as a single ULEB128 byte");
/// `HEADER_STACK_BYTES`.
inline constexpr size_t HEADER_STACK_BYTES = 64;

/// `WireContract`.
struct WireContract {
    std::optional<MessageElement> shape;
    std::optional<SharedSlice<uint64_t>> target_senders;
    friend bool operator==(const WireContract&, const WireContract&) = default;
};

/// `HeaderWriter`: a frame header in a stack buffer, spilling to a vector.
class HeaderWriter {
public:
    HeaderWriter(std::span<uint8_t> stack, size_t capacity) : buf_(stack) {
        if (capacity > stack.size()) {
            spilled_ = true;
            spill_.reserve(capacity);
        }
    }
    std::span<const uint8_t> written() const {
        if (spilled_) return std::span<const uint8_t>(spill_);
        return std::span<const uint8_t>(buf_.data(), len_);
    }
    void push(uint8_t byte) {
        if (spilled_) {
            spill_.push_back(byte);
        } else if (len_ < buf_.size()) {
            buf_[len_++] = byte;
        } else {
            spill(std::span<const uint8_t>(&byte, 1));
        }
    }
    void extend_from_slice(std::span<const uint8_t> bytes) {
        if (spilled_) {
            spill_.insert(spill_.end(), bytes.begin(), bytes.end());
        } else if (len_ + bytes.size() <= buf_.size()) {
            if (!bytes.empty()) std::memcpy(buf_.data() + len_, bytes.data(), bytes.size());
            len_ += bytes.size();
        } else {
            spill(bytes);
        }
    }

private:
    void spill(std::span<const uint8_t> bytes) {
        std::vector<uint8_t> s;
        s.reserve((len_ + bytes.size()) * 2);
        s.insert(s.end(), buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(len_));
        s.insert(s.end(), bytes.begin(), bytes.end());
        spill_ = std::move(s);
        spilled_ = true;
    }

    std::span<uint8_t> buf_;
    size_t len_ = 0;
    bool spilled_ = false;
    std::vector<uint8_t> spill_;
};

/// `ByteReader`: tiny cursor over a byte slice.
struct ByteReader {
    std::span<const uint8_t> buf;
    size_t off = 0;

    explicit ByteReader(std::span<const uint8_t> b) : buf(b) {}
    ByteReader(std::span<const uint8_t> b, size_t o) : buf(b), off(o) {}
    size_t remaining() const { return buf.size() > off ? buf.size() - off : 0; }
    /// `read_bytes`: `Unpack("short read")` when fewer than `n` remain.
    Result<std::span<const uint8_t>> read_bytes(size_t n) {
        if (remaining() < n) return Err(TelemetryError::Unpack("short read"));
        auto s = buf.subspan(off, n);
        off += n;
        return s;
    }
};

/// `write_uleb128`.
void write_uleb128(uint64_t v, HeaderWriter& out);
/// `read_uleb128`.
Result<uint64_t> read_uleb128(ByteReader& r);
/// `uleb128_size`.
constexpr size_t uleb128_size(uint64_t v) {
    size_t n = 1;
    while (v >= 0x80) {
        v >>= 7;
        n += 1;
    }
    return n;
}

// ===========================================================================
// codec.rs
// ===========================================================================

Result<void> write_wire_contract(std::optional<MessageElement> shape, std::span<const uint64_t> target_senders,
                                 bool has_reliable_header, HeaderWriter& out);
size_t wire_contract_size(std::optional<MessageElement> shape, std::span<const uint64_t> target_senders);
size_t contract_field_size(std::optional<MessageElement> shape, std::span<const uint64_t> targets);
Result<WireContract> decode_wire_contract(std::optional<std::span<const uint8_t>> contract);
/// `split_contract`: (shape, encoded target hashes).
Result<std::pair<std::optional<MessageElement>, std::span<const uint8_t>>> split_contract(
    std::span<const uint8_t> body);
uint32_t crc32_bytes(std::span<const uint8_t> data);
/// `append_crc32` (test helper upstream).
void append_crc32(std::vector<uint8_t>& out);
SharedSlice<uint8_t> join_frame_with_crc(std::span<const uint8_t> header, std::span<const uint8_t> payload);
SharedSlice<uint8_t> join_frame_parts_with_crc(std::initializer_list<std::span<const uint8_t>> parts);
/// `split_crc32`: (data, crc).
Result<std::pair<std::span<const uint8_t>, uint32_t>> split_crc32(std::span<const uint8_t> buf);
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
/// Number of CRC verifications on this thread (`#[cfg(all(test, feature =
/// "std"))] crc_verification_count`).
size_t crc_verification_count();
#endif
Result<std::span<const uint8_t>> verify_crc32(std::span<const uint8_t> buf);
Result<std::span<const uint8_t>> admitted_data(std::span<const uint8_t> buf);
Result<std::span<const uint8_t>> frame_data(std::span<const uint8_t> buf, bool verify);
/// `verify_frame_crc`.
Result<void> verify_frame_crc(std::span<const uint8_t> buf);
/// `e2e_nonce_for_packet`.
std::array<uint8_t, E2E_NONCE_LEN> e2e_nonce_for_packet(const Packet& pkt);
Result<void> write_encrypted_payload(const Packet& pkt, uint32_t key_id, std::span<const uint8_t> plaintext_wire_payload,
                                     std::vector<uint8_t>& out);
Result<std::vector<uint8_t>> read_encrypted_payload(ByteReader& r, std::span<const uint8_t> aad, size_t plaintext_len);
size_t reliable_wire_size(ReliableHeader h);
void write_reliable_header_encoded(ReliableHeader h, HeaderWriter& out);
constexpr size_t origin_wire_size(std::optional<ReliableOrigin> origin) { return origin ? 4 : 2; }
void write_origin(std::optional<ReliableOrigin> origin, HeaderWriter& out);
Result<std::optional<ReliableOrigin>> read_origin(ByteReader& r);
Result<ReliableHeader> read_reliable_header_encoded(ByteReader& r);
/// `source_address_for_sender`: the sender's address, remembered (std).
uint32_t source_address_for_sender(std::string_view sender);
void remember_source_address(uint32_t addr, std::string_view sender);
SharedStr sender_name_for_address(uint32_t addr);

// ===========================================================================
// header.rs
// ===========================================================================

/// `unique_sorted_endpoints`: ascending, distinct.
EndpointList unique_sorted_endpoints(std::span<const DataEndpoint> endpoints);
size_t endpoint_list_size(std::span<const DataEndpoint> eps);
bool endpoints_match_schema(DataType ty, std::span<const DataEndpoint> eps);

/// `FrameHeader`: every header field of a canonical frame.
struct FrameHeader {
    uint8_t flags = 0;
    uint32_t ty = 0;
    uint32_t source_address = 0;
    uint16_t time_epoch = 0;
    std::optional<std::span<const uint8_t>> endpoint_list;
    size_t endpoint_count = 0;
    std::optional<std::span<const uint8_t>> contract;
    size_t static_end = 0;
    uint64_t timestamp_ms = 0;
    std::optional<size_t> size;
    uint16_t nonce = 0;
    size_t reliable_off = 0;
    std::optional<ReliableHeader> reliable;
    size_t origin_off = 0;
    std::optional<ReliableOrigin> origin;
    size_t payload_off = 0;

    bool has_origin_field() const { return origin_off != payload_off; }
    bool contract_declares_reliable() const {
        return contract && !contract->empty() && ((*contract)[0] & CONTRACT_FLAG_RELIABLE_HEADER) != 0;
    }
};

/// `endpoints_of_header`.
Result<SharedSlice<DataEndpoint>> endpoints_of_header(const FrameHeader& header, std::optional<DataType> ty);
/// `parse_frame_header`: the header of a canonical frame's data (CRC removed).
Result<FrameHeader> parse_frame_header(std::span<const uint8_t> data);
Result<uint32_t> data_type_id_from_wire(uint64_t ty_v);

// ===========================================================================
// envelope.rs
// ===========================================================================

struct TargetSenderSet;

/// `RoutingEnvelope`: validated routing metadata borrowing the frame.
struct RoutingEnvelope {
    DataType ty;
    std::optional<std::span<const uint8_t>> endpoint_list;
    std::optional<SharedSlice<DataEndpoint>> schema_endpoints;
    uint32_t source_address = 0;
    uint64_t timestamp_ms = 0;
    uint16_t time_epoch = 0;
    std::optional<MessageElement> wire_shape;
    bool is_reliable = false;
    std::span<const uint8_t> targets;
    bool has_reliable_header = false;

    /// `endpoint_list_bytes`.
    std::optional<std::span<const uint8_t>> endpoint_list_bytes() const { return endpoint_list; }
    /// `endpoints()`: the endpoint iterator, collected (inline up to four).
    EndpointList endpoints() const;
    /// Calls `f(DataEndpoint)` for each endpoint (allocation-free iteration).
    template <class F>
    void for_each_endpoint(F&& f) const;
    /// `target_senders()`.
    std::vector<uint64_t> target_senders() const;
    size_t target_sender_count() const { return targets.size() / 8; }
    /// `into_owned`.
    TelemetryEnvelope into_owned() const;
    /// `target_sender_set`.
    TargetSenderSet target_sender_set() const;

private:
    SharedSlice<DataEndpoint> owned_endpoints() const;
};

/// `StaticEnvelope`: the schema- and contract-derived part of an envelope.
struct StaticEnvelope {
    std::optional<SharedSlice<DataEndpoint>> schema_endpoints;
    std::optional<MessageElement> wire_shape;
    std::pair<size_t, size_t> targets{0, 0};  // (offset, length) in the frame
    bool has_reliable_header = false;
};

Result<TelemetryEnvelope> peek_envelope(std::span<const uint8_t> buf);
Result<TelemetryEnvelope> peek_envelope_unchecked(std::span<const uint8_t> buf);
Result<StaticEnvelope> static_envelope(std::span<const uint8_t> data, const FrameHeader& header);
/// `routing_parts`.
Result<std::pair<RoutingEnvelope, FrameHeader>> routing_parts(std::span<const uint8_t> data);
/// `envelope_memo::lookup` (upstream tests reach the private memo through
/// `super::*`): the memoized static envelope for `key` under `generation`.
std::optional<StaticEnvelope> envelope_memo_lookup(std::span<const uint8_t> key, uint32_t generation);

// ===========================================================================
// peek.rs
// ===========================================================================

uint64_t packet_identity_hash(const RoutingEnvelope& envelope, uint16_t nonce, size_t dsz,
                              std::span<const uint8_t> payload);
bool frame_is_sealed(std::span<const uint8_t> buf);
std::optional<DataType> scheduling_type(std::span<const uint8_t> buf);
std::optional<uint32_t> chunked_schema_source(std::span<const uint8_t> prefix);
Result<RoutingEnvelope> peek_routing_envelope(std::span<const uint8_t> buf);
Result<RoutingEnvelope> peek_routing_envelope_unchecked(std::span<const uint8_t> buf);

/// `TelemetryFrameInfo`.
struct TelemetryFrameInfo {
    TelemetryEnvelope envelope;
    std::optional<ReliableHeader> reliable;
    bool ack_only() const { return reliable && (reliable->flags & RELIABLE_FLAG_ACK_ONLY) != 0; }
};

/// `TargetSenderSet`: frozen target hashes from a Packet or a wire header.
struct TargetSenderSet {
    bool encoded = false;
    std::span<const uint64_t> hashes;
    std::span<const uint8_t> bytes;

    static TargetSenderSet Hashes(std::span<const uint64_t> v) { return TargetSenderSet{false, v, {}}; }
    static TargetSenderSet Encoded(std::span<const uint8_t> v) { return TargetSenderSet{true, {}, v}; }
    TargetSenderSet skip(size_t count) const;
    std::vector<uint64_t> iter() const;
    bool is_empty() const { return encoded ? bytes.empty() : hashes.empty(); }
    bool contains(uint64_t target) const;
};

/// `RoutingFrameInfo`.
struct RoutingFrameInfo {
    RoutingEnvelope envelope;
    std::optional<ReliableHeader> reliable;
    std::optional<ReliableOrigin> origin_;
    bool empty_payload = false;
    size_t payload_offset = 0;
    uint16_t nonce = 0;

    std::optional<ReliableOrigin> origin(std::span<const uint8_t> /*frame*/) const { return origin_; }
    bool ack_only() const { return reliable && (reliable->flags & RELIABLE_FLAG_ACK_ONLY) != 0; }
};

Result<std::optional<std::pair<uint32_t, std::span<const uint8_t>>>> peek_plain_discovery_payload_unchecked(
    std::span<const uint8_t> buf, DataType expected);
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
Result<RoutingFrameInfo> peek_latest_plain_frame_info(std::span<const uint8_t> buf);
#endif
Result<RoutingFrameInfo> peek_routing_frame_info(std::span<const uint8_t> buf);
Result<RoutingFrameInfo> peek_routing_frame_info_unchecked(std::span<const uint8_t> buf);
Result<TelemetryFrameInfo> peek_frame_info_inner(std::span<const uint8_t> data);
Result<TelemetryFrameInfo> peek_frame_info(std::span<const uint8_t> buf);
Result<TelemetryFrameInfo> peek_frame_info_unchecked(std::span<const uint8_t> buf);
#if SEDSNET_FEATURE_STD
Result<std::optional<size_t>> reliable_header_offset(std::span<const uint8_t> buf);
#endif
/// `ReliableSpan`: (offset, encoded length, header).
struct ReliableSpan {
    size_t offset;
    size_t len;
    ReliableHeader header;
};
Result<std::optional<ReliableSpan>> reliable_header_span(std::span<const uint8_t> buf);
Result<bool> rewrite_reliable_header(std::span<uint8_t> buf, uint8_t flags, uint32_t seq, uint32_t ack);
Result<std::optional<SharedSlice<uint8_t>>> with_reliable_origin(std::span<const uint8_t> buf, ReliableOrigin origin);
Result<std::optional<SharedSlice<uint8_t>>> rewrite_reliable_header_owned(std::span<const uint8_t> buf, uint8_t flags,
                                                                 uint32_t seq, uint32_t ack);
/// `plain_packet_id` / `framed_packet_id`.
std::optional<uint64_t> plain_packet_id(std::span<const uint8_t> buf, const RoutingFrameInfo& frame);
std::optional<uint64_t> framed_packet_id(std::span<const uint8_t> buf, const RoutingFrameInfo& frame);

// ===========================================================================
// pack.rs
// ===========================================================================

/// `E2eSealConfig`.
struct E2eSealConfig {
    uint32_t key_id = 0;
};

/// A payload ready for the wire (`(bool, Cow<[u8]>)`): `compressed` and the
/// bytes (owned when compressed, else the packet's payload).
struct WirePayload {
    bool compressed = false;
    std::vector<uint8_t> owned;
    std::span<const uint8_t> view;
    std::span<const uint8_t> bytes() const { return compressed ? std::span<const uint8_t>(owned) : view; }
};

SharedSlice<uint8_t> pack_packet(const Packet& pkt);
SharedSlice<uint8_t> pack_packet_with_reliable(const Packet& pkt, ReliableHeader header);
SharedSlice<uint8_t> pack_reliable_ack(std::string_view sender, DataType ty, uint64_t timestamp_ms, uint32_t ack);
WirePayload payload_for_wire(const Packet& pkt);
/// `pack_packet_with_wire_contract` (test helper upstream).
Result<SharedSlice<uint8_t>> pack_packet_with_wire_contract(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                                   std::optional<MessageElement> shape,
                                                   std::span<const uint64_t> target_senders);
/// `pack_packet_inner_with_contract` (with optional E2E sealing).
Result<SharedSlice<uint8_t>> pack_packet_inner_with_contract(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                                    std::optional<MessageElement> shape,
                                                    std::span<const uint64_t> target_senders,
                                                    std::optional<E2eSealConfig> e2e);
Result<SharedSlice<uint8_t>> pack_routed_packet(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                       std::optional<MessageElement> shape, std::span<const uint64_t> target_senders,
                                       std::optional<E2eSealConfig> e2e);
Result<std::optional<SharedSlice<uint8_t>>> payload_encoding_for_side(std::span<const uint8_t> raw, bool allowed,
                                                             size_t max_decoded_bytes);
Result<size_t> decoded_frame_upper_bound(std::span<const uint8_t> raw);
Result<std::optional<SharedSlice<uint8_t>>> payload_encoding_for_retention(std::span<const uint8_t> raw, size_t budget);
/// `with_plain_packet_parts`: `consume(header, payload)`.
template <class T, class Consume>
Result<T> with_plain_packet_parts(const Packet& pkt, Consume&& consume);
bool packet_endpoints_explicit(const Packet& pkt, std::optional<MessageElement> shape,
                               std::span<const uint64_t> target_senders);
size_t endpoint_field_size(std::span<const DataEndpoint> eps);

namespace detail {
/// The shared frame builder (`with_packet_frame_parts`): calls
/// `consume(header, payload)` once with the encoded header and payload.
template <class T, class Consume>
Result<T> with_packet_frame_parts(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                  std::optional<MessageElement> shape, std::span<const uint64_t> target_senders,
                                  std::optional<E2eSealConfig> e2e, bool compression_allowed, Consume&& consume);
/// Non-template core of the builder: header (and, when sealed, the whole
/// sealed frame body without CRC) plus the payload to append.
struct FrameParts {
    std::vector<uint8_t> header;  // used when spilled or sealed
    std::array<uint8_t, HEADER_STACK_BYTES> stack{};
    size_t stack_len = 0;
    bool use_vector = false;
    WirePayload payload;
    bool sealed = false;
    std::span<const uint8_t> header_bytes() const {
        return use_vector ? std::span<const uint8_t>(header) : std::span<const uint8_t>(stack.data(), stack_len);
    }
    std::span<const uint8_t> payload_bytes() const {
        return sealed ? std::span<const uint8_t>() : payload.bytes();
    }
};
Result<void> build_frame_parts(const Packet& pkt, std::optional<ReliableHeader> reliable,
                               std::optional<MessageElement> shape, std::span<const uint64_t> target_senders,
                               std::optional<E2eSealConfig> e2e, bool compression_allowed, FrameParts& out);
}  // namespace detail

// ===========================================================================
// size.rs
// ===========================================================================

size_t header_size_bytes(const Packet& pkt);
size_t packet_wire_size(const Packet& pkt);
Result<uint64_t> packet_id_from_wire(std::span<const uint8_t> buf);
Result<uint64_t> packet_id_from_wire_unchecked(std::span<const uint8_t> buf);

namespace payload_compression {
/// `compress_if_beneficial`.
WirePayload compress_if_beneficial(std::span<const uint8_t> payload);
/// `decompress`.
Result<std::vector<uint8_t>> decompress(std::span<const uint8_t> compressed, size_t expected_len);
}  // namespace payload_compression

// ===========================================================================
// unpack.rs
// ===========================================================================

Result<Packet> unpack_packet(std::span<const uint8_t> buf);
Result<Packet> unpack_packet_with_role(std::span<const uint8_t> buf, bool managed);
Result<Packet> unpack_packet_with_role_unchecked(std::span<const uint8_t> buf, bool managed);

// ===========================================================================
// Template definitions
// ===========================================================================

template <class F>
void RoutingEnvelope::for_each_endpoint(F&& f) const {
    if (endpoint_list) {
        ByteReader reader(*endpoint_list);
        while (reader.remaining() != 0) {
            auto id = read_uleb128(reader);
            if (id.is_err() || id.value() > UINT32_MAX) return;
            f(DataEndpoint(static_cast<uint32_t>(id.value())));
        }
        return;
    }
    if (!schema_endpoints) return;
    for (DataEndpoint ep : unique_sorted_endpoints(schema_endpoints->span())) f(ep);
}

template <class T, class Consume>
Result<T> detail::with_packet_frame_parts(const Packet& pkt, std::optional<ReliableHeader> reliable,
                                          std::optional<MessageElement> shape,
                                          std::span<const uint64_t> target_senders, std::optional<E2eSealConfig> e2e,
                                          bool compression_allowed, Consume&& consume) {
    FrameParts parts;
    SEDS_TRY(build_frame_parts(pkt, reliable, shape, target_senders, e2e, compression_allowed, parts));
    return consume(parts.header_bytes(), parts.payload_bytes());
}

template <class T, class Consume>
Result<T> with_plain_packet_parts(const Packet& pkt, Consume&& consume) {
    std::optional<ReliableHeader> reliable;
    if (is_reliable_type(pkt.data_type())) reliable = ReliableHeader{RELIABLE_FLAG_UNSEQUENCED, 0, 0};
    return detail::with_packet_frame_parts<T>(pkt, reliable, pkt.wire_shape(), pkt.wire_target_senders(),
                                              std::nullopt, true, std::forward<Consume>(consume));
}

}  // namespace sedsnet::wire_format
