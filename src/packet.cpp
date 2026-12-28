// Port of src/packet.rs: packet core, identity and validation.
#include "packet.hpp"

#include <atomic>
#include <charconv>

#include "endpoint_list.hpp"

namespace sedsnet::packet {

namespace {

std::atomic<uint32_t> PACKET_NONCE_COUNTER{0xA5C31F27u};
std::atomic<uint32_t> NEWEST_TS_HI{0};
std::atomic<uint32_t> NEWEST_TS_LO{0};
constexpr uint32_t NEWEST_TS_LOCK = 1u << 31;
constexpr uint32_t MAX_SEQUENCED_NONCE = 16383;

inline uint64_t step(uint64_t h, uint8_t b) {
    constexpr uint64_t PRIME = 0x9E3779B1ull;
    h = (h ^ static_cast<uint64_t>(b)) * PRIME;
    return h ^ (h >> 27);
}

}  // namespace

uint16_t next_packet_nonce() {
    uint32_t x = PACKET_NONCE_COUNTER.fetch_add(1, std::memory_order_relaxed);
    return static_cast<uint16_t>(x % MAX_SEQUENCED_NONCE + 1);
}

uint16_t next_packet_nonce_for(uint64_t timestamp) {
    uint32_t hi = NEWEST_TS_HI.fetch_or(NEWEST_TS_LOCK, std::memory_order_acquire);
    if ((hi & NEWEST_TS_LOCK) != 0) return next_packet_nonce();
    uint64_t newest = (static_cast<uint64_t>(hi) << 32) | NEWEST_TS_LO.load(std::memory_order_relaxed);
    bool fresh = timestamp > newest && (timestamp >> 63) == 0;
    if (fresh) {
        NEWEST_TS_LO.store(static_cast<uint32_t>(timestamp), std::memory_order_relaxed);
        hi = static_cast<uint32_t>(timestamp >> 32);
    }
    NEWEST_TS_HI.store(hi, std::memory_order_release);
    return fresh ? 0 : next_packet_nonce();
}

void seed_packet_nonce(uint32_t seed) { PACKET_NONCE_COUNTER.store(seed, std::memory_order_relaxed); }

uint64_t hash_bytes_u64(uint64_t h, std::span<const uint8_t> bytes) {
    // Byte-serial; upstream processes four bytes per iteration with the same
    // result.
    for (uint8_t b : bytes) h = step(h, b);
    return h;
}

uint32_t sender_address_u32(std::string_view sender) {
    constexpr std::string_view prefix = "@addr:";
    if (sender.substr(0, prefix.size()) == prefix) {
        std::string_view digits = sender.substr(prefix.size());
        // Rust `str::parse::<u32>`: optional '+', decimal digits, no overflow.
        if (!digits.empty() && digits[0] == '+') digits.remove_prefix(1);
        if (!digits.empty()) {
            uint32_t address = 0;
            auto res = std::from_chars(digits.data(), digits.data() + digits.size(), address, 10);
            if (res.ec == std::errc() && res.ptr == digits.data() + digits.size()) return address;
        }
    }
    uint32_t raw = static_cast<uint32_t>(hash_bytes_u64(
        0xA6D38C214B7F19E5ull, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(sender.data()), sender.size())));
    return raw == 0 ? 1 : raw;
}

MessageElement Packet::effective_element() const {
    if (wire_shape_) return *wire_shape_;
    return message_meta(ty_).element;
}

uint64_t Packet::packet_id() const { return hash_bytes_u64(packet_id_header(), payload()); }

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
Result<uint64_t> Packet::scoped_packet_id() const {
    const uint64_t header = packet_id_header();
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    return payload_.with_slice([&](std::span<const uint8_t> bytes) { return hash_bytes_u64(header, bytes); });
#else
    return hash_bytes_u64(header, payload());
#endif
}
#endif

uint64_t Packet::packet_id_header() const {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    auto hash_le = [&h](auto value) {
        uint8_t buf[sizeof(value)];
        write_le(value, buf);
        h = hash_bytes_u64(h, std::span<const uint8_t>(buf, sizeof(value)));
    };
    hash_le(sender_address_u32(sender_.view()));
    hash_le(ty_.value);
    auto eps = endpoints_.span();
    bool sorted = true;
    for (size_t i = 1; i < eps.size(); ++i) {
        if (!(eps[i - 1].value < eps[i].value)) {
            sorted = false;
            break;
        }
    }
    if (sorted) {
        for (DataEndpoint ep : eps) hash_le(ep.value);
    } else {
        for (DataEndpoint ep : EndpointList::sorted_unique(eps)) hash_le(ep.value);
    }
    hash_le(timestamp_);
    hash_le(nonce_);
    hash_le(static_cast<uint64_t>(payload_.size()));
    if (time_epoch() != 0) hash_le(time_epoch());
    return h;
}

Result<void> Packet::validate() const {
    if (endpoints_.empty()) return Err(TelemetryError::EmptyEndpoints());
    return validate_payload_against_element(effective_element(), payload());
}

Result<void> Packet::read_payload_range(size_t offset, std::span<uint8_t> out) const {
    return payload_.read_range(offset, out);
}

Result<void> Packet::validate_target_contract_shape(const MessageElement& shape) const {
    if (endpoints_.empty()) return Err(TelemetryError::BadArg());
    if (shape.is_static()) {
        size_t width = data_type_size(shape.data_type());
        if (width != 0 && shape.count > SIZE_MAX / width) return Err(TelemetryError::BadArg());
    }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    // Inspection pins an arena payload only for this call.
    SEDS_TRY_ASSIGN(auto checked, payload_.with_slice([&](std::span<const uint8_t> bytes) {
        return validate_payload_against_element(shape, bytes);
    }));
    return checked;
#else
    return validate_payload_against_element(shape, payload());
#endif
}

size_t Packet::queue_byte_cost_saturated() const {
    using config::tuning_detail::saturating_add;
    using config::tuning_detail::saturating_mul;
    size_t payload = payload_.byte_cost();
    return saturating_add(
        saturating_add(saturating_add(PACKET_STRUCT_BYTES, sender_.len()),
                       saturating_mul(endpoints_.len(), sizeof(DataEndpoint))),
        payload);
}

bool operator==(const Packet& a, const Packet& b) {
    if (a.wire_target_senders_.has_value() != b.wire_target_senders_.has_value()) return false;
    if (a.wire_target_senders_ && !(*a.wire_target_senders_ == *b.wire_target_senders_)) return false;
    return a.ty_ == b.ty_ && a.sender_ == b.sender_ && a.endpoints_ == b.endpoints_ &&
           a.timestamp_ == b.timestamp_ && a.nonce_ == b.nonce_ && a.time_epoch() == b.time_epoch() &&
           a.payload_ == b.payload_ && a.wire_shape_ == b.wire_shape_;
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
Result<StoredPacket> Packet::into_stored(const std::shared_ptr<packet_store::PacketStore>& store) && {
    SEDS_TRY_ASSIGN(auto payload, store->store(this->payload()));
    payload_ = config::StandardSmallPayload::make({});
    return StoredPacket(std::move(*this), std::move(payload));
}
#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
Result<StoredPacket> Packet::into_stored_bounded(const std::shared_ptr<packet_store::PacketStore>& store,
                                                 packet_store::BoundedPacketCodec& codec) && {
    SEDS_TRY_ASSIGN(auto payload, codec.store(store, this->payload()));
    payload_ = config::StandardSmallPayload::make({});
    return StoredPacket(std::move(*this), std::move(payload));
}
Result<StoredPacket> Packet::into_stored_compressed(const std::shared_ptr<packet_store::PacketStore>& store,
                                                    packet_store::PacketCodec& codec, std::span<uint8_t> scratch) && {
    SEDS_TRY_ASSIGN(auto payload, codec.store(store, this->payload(), scratch));
    payload_ = config::StandardSmallPayload::make({});
    return StoredPacket(std::move(*this), std::move(payload));
}
#endif
#endif

}  // namespace sedsnet::packet
