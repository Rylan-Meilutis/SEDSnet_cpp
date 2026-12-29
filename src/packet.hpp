// Port of src/packet.rs and src/packet/{build,decode,display}.rs: the
// telemetry packet type.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "config.hpp"
#include "error.hpp"
#include "macros.hpp"
#include "message_meta.hpp"
#include "shared_bytes.hpp"
#include "small_payload.hpp"
#include "wire_format/types.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include <memory>

#include "packet_store.hpp"
#endif

namespace sedsnet::packet {

namespace detail {
/// Rust `str::from_utf8` validity.
bool utf8_valid(std::span<const uint8_t> bytes);
}  // namespace detail

/// `MAX_TIME_EPOCH`.
inline constexpr uint16_t MAX_TIME_EPOCH = UINT16_MAX - 1;

/// `next_packet_nonce`: a nonzero nonce from the process sequence (1..=16383).
uint16_t next_packet_nonce();
/// `next_packet_nonce_for`: 0 when `timestamp` is newer than every packet
/// this process made, else the next sequenced nonce.
uint16_t next_packet_nonce_for(uint64_t timestamp);
/// `seed_packet_nonce` (test only upstream).
void seed_packet_nonce(uint32_t seed);

/// `hash_bytes_u64`: the packet-ID hash (not cryptographic).
uint64_t hash_bytes_u64(uint64_t h, std::span<const uint8_t> bytes);
/// `sender_address_u32`: the compact-wire source identity of a sender string.
uint32_t sender_address_u32(std::string_view sender);

/// `size_of::<Packet>()` upstream, for queue byte accounting: fixed fields
/// plus a `StandardSmallPayload`, rounded to `u64` alignment. 160 on 64-bit
/// (168 with `compact-packet-store` and `std`) and 120 on 32-bit ARM for the
/// default `MAX_STACK_PAYLOAD`; checked against rustc 1.99.1 measurements of
/// upstream 6b8f12a for `MAX_STACK_PAYLOAD` = 1..300 (see
/// `rust_layout` in small_payload.hpp).
inline constexpr size_t PACKET_STRUCT_BYTES =
    ((sizeof(void*) == 8 ? 84 : 52) + config::STANDARD_SMALL_PAYLOAD_BYTES + 7) / 8 * 8;

/// `Packet`: payload-bearing packet (validated, shareable).
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
class StoredPacket;
#endif

class Packet {
public:
    Packet() = default;

    // ---- Constructors (build.rs) ----

    /// `validate_payload_against_element`.
    static Result<void> validate_payload_against_element(const MessageElement& element,
                                                         std::span<const uint8_t> payload);

    /// `new_with_wire_contract` (test helper upstream).
    static Result<Packet> new_with_wire_contract(DataType ty, std::span<const DataEndpoint> endpoints,
                                                 std::string_view sender, uint64_t timestamp, uint16_t nonce,
                                                 SharedSlice<uint8_t> payload, std::optional<MessageElement> wire_shape,
                                                 SharedSlice<uint64_t> wire_target_senders);
    /// `new_with_owned_wire_contract`.
    static Result<Packet> new_with_owned_wire_contract(DataType ty, SharedSlice<DataEndpoint> endpoints,
                                                       SharedStr sender, uint64_t timestamp, uint16_t nonce,
                                                       config::StandardSmallPayload payload,
                                                       std::optional<MessageElement> wire_shape,
                                                       std::optional<SharedSlice<uint64_t>> wire_target_senders);
    /// `Packet::new` (Rust `new`): nonce from `next_packet_nonce_for`.
    static Result<Packet> make(DataType ty, std::span<const DataEndpoint> endpoints, std::string_view sender,
                               uint64_t timestamp, SharedSlice<uint8_t> payload);
    /// `new_local`.
    static Result<Packet> new_local(DataType ty, SharedSlice<DataEndpoint> endpoints, SharedStr sender,
                                    uint64_t timestamp, config::StandardSmallPayload payload);
    /// `new_with_nonce`.
    static Result<Packet> new_with_nonce(DataType ty, std::span<const DataEndpoint> endpoints,
                                         std::string_view sender, uint64_t timestamp, uint16_t nonce,
                                         SharedSlice<uint8_t> payload);

    /// `from_prim_le_slice`: numeric values, little-endian, sender = runtime
    /// device identifier. `T` is one of the fixed-width integer/float types,
    /// `u128` or `i128`.
    template <class T>
    static Result<Packet> from_prim_le_slice(DataType ty, std::span<const T> values,
                                             std::span<const DataEndpoint> endpoints, uint64_t timestamp) {
        std::vector<uint8_t> bytes(values.size() * le_width_v<T>);
        for (size_t i = 0; i < values.size(); ++i) write_le<T>(values[i], bytes.data() + i * le_width_v<T>);
        return from_prim_le_bytes(ty, le_width_v<T>, values.size(), std::move(bytes), endpoints, timestamp);
    }

    // `impl_from_prim_slices!` expansions.
    static Result<Packet> from_u8_slice(DataType ty, std::span<const uint8_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<uint8_t>(ty, v, e, ts); }
    static Result<Packet> from_u16_slice(DataType ty, std::span<const uint16_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<uint16_t>(ty, v, e, ts); }
    static Result<Packet> from_i8_slice(DataType ty, std::span<const int8_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<int8_t>(ty, v, e, ts); }
    static Result<Packet> from_i16_slice(DataType ty, std::span<const int16_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<int16_t>(ty, v, e, ts); }
    static Result<Packet> from_u32_slice(DataType ty, std::span<const uint32_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<uint32_t>(ty, v, e, ts); }
    static Result<Packet> from_i32_slice(DataType ty, std::span<const int32_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<int32_t>(ty, v, e, ts); }
    static Result<Packet> from_u64_slice(DataType ty, std::span<const uint64_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<uint64_t>(ty, v, e, ts); }
    static Result<Packet> from_i64_slice(DataType ty, std::span<const int64_t> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<int64_t>(ty, v, e, ts); }
    static Result<Packet> from_u128_slice(DataType ty, std::span<const u128> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<u128>(ty, v, e, ts); }
    static Result<Packet> from_i128_slice(DataType ty, std::span<const i128> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<i128>(ty, v, e, ts); }
    static Result<Packet> from_f32_slice(DataType ty, std::span<const float> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<float>(ty, v, e, ts); }
    static Result<Packet> from_f64_slice(DataType ty, std::span<const double> v, std::span<const DataEndpoint> e, uint64_t ts) { return from_prim_le_slice<double>(ty, v, e, ts); }

    /// `from_no_data`.
    static Result<Packet> from_no_data(DataType ty, std::span<const DataEndpoint> endpoints, uint64_t timestamp);
    /// `from_bool_slice`.
    static Result<Packet> from_bool_slice(DataType ty, std::span<const bool> values,
                                          std::span<const DataEndpoint> endpoints, uint64_t timestamp);
    /// `from_str_slice`.
    static Result<Packet> from_str_slice(DataType ty, std::string_view s, std::span<const DataEndpoint> endpoints,
                                         uint64_t timestamp);

    // ---- Identity / validation ----

    /// `packet_id`.
    uint64_t packet_id() const;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    /// `scoped_packet_id` (crate-visible upstream): `packet_id` read through
    /// a payload pin that lasts only for the call.
    Result<uint64_t> scoped_packet_id() const;
#endif
    /// `validate`.
    Result<void> validate() const;

    // ---- Getters ----
    DataType data_type() const { return ty_; }
    std::string_view sender() const { return sender_.view(); }
    const SharedStr& sender_shared() const { return sender_; }
    std::span<const DataEndpoint> endpoints() const { return endpoints_.span(); }
    const SharedSlice<DataEndpoint>& endpoints_shared() const { return endpoints_; }
    uint64_t timestamp() const { return timestamp_; }
    /// `time_epoch`.
    uint16_t time_epoch() const { return time_epoch_ == 0 ? 0 : static_cast<uint16_t>(time_epoch_ - 1); }
    /// `with_time_epoch`.
    Packet with_time_epoch(uint16_t epoch) const& {
        Packet out = *this;
        out.set_time_epoch(epoch);
        return out;
    }
    Packet with_time_epoch(uint16_t epoch) && {
        set_time_epoch(epoch);
        return std::move(*this);
    }
    /// `time_epoch_stated`.
    bool time_epoch_stated() const { return time_epoch_ != 0; }
    /// `set_time_epoch`.
    void set_time_epoch(uint16_t epoch) {
        time_epoch_ = static_cast<uint16_t>((epoch < MAX_TIME_EPOCH ? epoch : MAX_TIME_EPOCH) + 1);
    }
    uint16_t nonce() const { return nonce_; }
    size_t data_size() const { return payload_.size(); }
    std::span<const uint8_t> payload() const { return payload_.as_slice(); }
    const config::StandardSmallPayload& payload_storage() const { return payload_; }
    /// `read_payload_range`.
    Result<void> read_payload_range(size_t offset, std::span<uint8_t> out) const;
    /// `wire_shape`.
    std::optional<MessageElement> wire_shape() const { return wire_shape_; }
    /// `validate_target_contract_shape`.
    Result<void> validate_target_contract_shape(const MessageElement& shape) const;
    /// `set_prepared_target_contract`.
    void set_prepared_target_contract(const MessageElement& shape, SharedSlice<uint64_t> targets) {
        wire_shape_ = shape;
        wire_target_senders_ = std::move(targets);
    }
    /// `wire_target_senders`.
    std::span<const uint64_t> wire_target_senders() const {
        return wire_target_senders_ ? wire_target_senders_->span() : std::span<const uint64_t>();
    }
    /// `with_nonce`.
    Packet with_nonce(uint16_t nonce) const& {
        Packet out = *this;
        out.nonce_ = nonce;
        return out;
    }
    Packet with_nonce(uint16_t nonce) && {
        nonce_ = nonce;
        return std::move(*this);
    }
    /// `origin` / `reliable_origin`.
    std::optional<wire_format::FrameOrigin> origin() const { return reliable_origin(); }
    std::optional<wire_format::ReliableOrigin> reliable_origin() const {
        if (origin_epoch_ != 0 && origin_seq_ != 0) return wire_format::ReliableOrigin{origin_epoch_, origin_seq_};
        return std::nullopt;
    }
    /// `set_reliable_origin`.
    void set_reliable_origin(std::optional<wire_format::ReliableOrigin> origin) {
        origin_epoch_ = origin ? origin->epoch : 0;
        origin_seq_ = origin ? origin->seq : 0;
    }

    /// `queue_byte_cost_saturated` / `ByteCost::byte_cost`.
    size_t queue_byte_cost_saturated() const;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// `ByteCost::park_for_queue`: release the payload's slice pin, or park a
    /// heap payload in the default arena.
    Result<void> park_for_queue() { return payload_.park_for_queue(); }
#endif
    size_t byte_cost() const { return queue_byte_cost_saturated(); }

    // ---- Typed decoding (decode.rs) ----
    Result<std::vector<float>> data_as_f32() const;
    Result<std::vector<double>> data_as_f64() const;
    Result<std::vector<uint8_t>> data_as_u8() const;
    Result<std::vector<uint16_t>> data_as_u16() const;
    Result<std::vector<uint32_t>> data_as_u32() const;
    Result<std::vector<uint64_t>> data_as_u64() const;
    Result<std::vector<u128>> data_as_u128() const;
    Result<std::vector<int8_t>> data_as_i8() const;
    Result<std::vector<int16_t>> data_as_i16() const;
    Result<std::vector<int32_t>> data_as_i32() const;
    Result<std::vector<int64_t>> data_as_i64() const;
    Result<std::vector<i128>> data_as_i128() const;
    Result<std::vector<bool>> data_as_bool() const;
    Result<std::string> data_as_string() const;
    Result<std::vector<uint8_t>> data_as_binary() const;

    // ---- Formatting (display.rs) ----
    /// `header_string`.
    std::string header_string() const;
    /// `data_as_utf8_ref`.
    std::optional<std::string_view> data_as_utf8_ref() const;
    /// `as_string` (also `Display` / `to_string`).
    std::string as_string() const;
    std::string to_string() const { return as_string(); }
    /// `to_hex_string`.
    std::string to_hex_string() const;

    /// Derived `PartialEq` (origin is never compared; the time epoch compares
    /// its value only).
    friend bool operator==(const Packet& a, const Packet& b);

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    // ---- compact-packet-store consumption (packet.rs) ----
    Result<StoredPacket> into_stored(const std::shared_ptr<packet_store::PacketStore>& store) &&;
#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
    Result<StoredPacket> into_stored_bounded(const std::shared_ptr<packet_store::PacketStore>& store,
                                                   packet_store::BoundedPacketCodec& codec) &&;
    Result<StoredPacket> into_stored_compressed(const std::shared_ptr<packet_store::PacketStore>& store,
                                                      packet_store::PacketCodec& codec,
                                                      std::span<uint8_t> scratch) &&;
#endif
#endif

private:
    static Result<Packet> from_prim_le_bytes(DataType ty, size_t width, size_t count, std::vector<uint8_t> bytes,
                                             std::span<const DataEndpoint> endpoints, uint64_t timestamp);
    MessageElement effective_element() const;
    MessageDataType effective_data_type() const { return effective_element().data_type(); }
    MessageClass effective_message_class() const { return effective_element().message_type(); }
    uint64_t packet_id_header() const;
    Result<void> ensure_kind(MessageDataType expected) const;
    template <class T>
    Result<std::vector<T>> as_le_values(MessageDataType expected_kind) const;
    template <class T>
    void data_to_string(std::string& s) const;

    DataType ty_;
    uint16_t origin_epoch_ = 0;
    uint16_t origin_seq_ = 0;
    SharedStr sender_;
    SharedSlice<DataEndpoint> endpoints_;
    uint64_t timestamp_ = 0;
    uint16_t nonce_ = 0;
    uint16_t time_epoch_ = 0;  // 0: epoch 0 not stated; e + 1: epoch e stated
    config::StandardSmallPayload payload_;
    std::optional<MessageElement> wire_shape_;
    std::optional<SharedSlice<uint64_t>> wire_target_senders_;
};

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
/// A consumed packet with separately stored payload. No original full payload or
/// decompressed cache remains. Legacy full-slice APIs are deliberately unavailable.
class StoredPacket {
public:
    DataType data_type() const { return header_.data_type(); }
    std::string_view sender() const { return header_.sender(); }
    size_t data_size() const { return payload_.len(); }
    size_t stored_payload_size() const { return payload_.stored_len(); }
    bool payload_is_compressed() const { return payload_.is_compressed(); }
    Result<packet_store::PinnedBytes> pin_payload() const { return payload_.pin(); }
    Result<void> read_payload_range(size_t offset, std::span<uint8_t> out) const {
        return payload_.read_range(offset, out);
    }
#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
    Result<void> read_payload_range_bounded(packet_store::BoundedPacketCodec& codec, size_t offset,
                                            std::span<uint8_t> out) const {
        return codec.read_range(payload_, offset, out);
    }
    Result<void> read_payload_range_with_codec(packet_store::PacketCodec& codec, size_t offset, std::span<uint8_t> out,
                                               std::span<uint8_t> scratch) const {
        return codec.read_range(payload_, offset, out, scratch);
    }
#endif

private:
    friend class Packet;
    StoredPacket(Packet header, packet_store::StoredBytes payload)
        : header_(std::move(header)), payload_(std::move(payload)) {}
    Packet header_;
    packet_store::StoredBytes payload_;
};
#endif

}  // namespace sedsnet::packet

namespace sedsnet {
using packet::Packet;
}  // namespace sedsnet
