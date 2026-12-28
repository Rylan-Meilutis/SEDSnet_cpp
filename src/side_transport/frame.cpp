// Port of src/side_transport/frame.rs.
#include "side_transport/frame.hpp"

#include <algorithm>
#include <cstring>

#include "crc32.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "wire_format.hpp"

namespace sedsnet::side_transport {

namespace {

/// `usize::to_le_bytes` (pointer-width bytes, as upstream on this target).
std::array<uint8_t, sizeof(size_t)> usize_le(size_t v) {
    std::array<uint8_t, sizeof(size_t)> out{};
    for (size_t i = 0; i < sizeof(size_t); ++i) out[i] = static_cast<uint8_t>(v >> (8 * i));
    return out;
}

}  // namespace

SideTransportFrames SideTransportFrames::single(SharedBytes frame) {
    SideTransportFrames out;
    out.frame_ = std::move(frame);
    out.payload_budget_ = 0;
    out.transfer_id_ = {0, 0};
    out.index_ = 0;
    out.total_ = 1;
    return out;
}

Result<SideTransportFrames> SideTransportFrames::split(SharedBytes frame, size_t max_frame_bytes,
                                                      std::span<const uint8_t> sender) {
    SEDS_TRY_ASSIGN(auto layout, chunk_layout(frame.size(), max_frame_bytes));
    // Stable content ID, including sender; CRC(frame || CRC) is constant.
    uint64_t seed = packet::hash_bytes_u64(0x517CC1B727220A95ull, sender);
    SideTransportFrames out;
    out.transfer_id_ = chunk_transfer_id(packet::hash_bytes_u64(seed, frame.span()));
    out.frame_ = std::move(frame);
    out.payload_budget_ = layout.first;
    out.index_ = 0;
    out.total_ = layout.second;
    return out;
}

bool SideTransportFrames::bootstraps_template() const {
    return !frame_.empty() && frame_[0] == SIDE_TRANSPORT_KIND_FULL;
}

bool SideTransportFrames::history_dependent() const {
    auto kind = side_frame_kind(frame_.span());
    return kind && (*kind == SIDE_TRANSPORT_KIND_FULL || *kind == SIDE_TRANSPORT_KIND_COMPACT);
}

uint64_t SideTransportFrames::progress_key() const {
    auto budget = usize_le(payload_budget_);
    return packet::hash_bytes_u64(packet::hash_bytes_u64(0xB6186A8573294811ull, budget), frame_.span());
}

bool SideTransportFrames::admits_next() const {
    if (index_ < total_ && payload_budget_ != 0) {
        // A TX callback may retain its chunk and exhaust contiguous space.
        // Retry must leave the next index unchanged when admission fails.
        size_t remaining = frame_.size() - index_ * payload_budget_;
        size_t bytes = std::min(remaining, payload_budget_);
        auto sat_add = [](size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; };
        bytes = sat_add(bytes, SIDE_TRANSPORT_CHUNK_FIXED_BYTES);
        bytes = sat_add(bytes, uleb128_len(chunk_position(static_cast<uint16_t>(index_), static_cast<uint16_t>(total_))));
        return memory_admission::check(sat_add(bytes, 256), sat_add(bytes, 32)).is_ok();
    }
    return true;
}

size_t SideTransportFrames::wire_len() const {
    return frame_.size() + (payload_budget_ == 0 ? 0 : chunk_wire_overhead(static_cast<uint16_t>(total_)));
}

std::optional<SharedBytes> SideTransportFrames::next() {
    if (index_ == total_) return std::nullopt;
    size_t index = index_;
    index_ += 1;
    if (payload_budget_ == 0) return frame_;
    size_t start = index * payload_budget_;
    size_t end = std::min(start + payload_budget_, frame_.size());
    SideHeaderBytes header;
    header.push(SIDE_TRANSPORT_KIND_CHUNK);
    header.push(transfer_id_[0]);
    header.push(transfer_id_[1]);
    header.uleb128(chunk_position(static_cast<uint16_t>(index), static_cast<uint16_t>(total_)));
    return shared_bytes::convert<SharedBytes>(
        frame_with_crc_from_parts({header.as_slice(), frame_.span().subspan(start, end - start)}));
}

SharedSlice<uint8_t> frame_with_crc_from_parts(std::span<const std::span<const uint8_t>> parts) {
    size_t body_len = 0;
    for (const auto& part : parts) body_len += part.size();
    return SharedSlice<uint8_t>::build(body_len + wire_format::CRC32_BYTES, [&](uint8_t* dst) {
        size_t off = 0;
        for (const auto& part : parts) {
            if (!part.empty()) std::memcpy(dst + off, part.data(), part.size());
            off += part.size();
        }
        // One CRC pass over the assembled body rather than one per part.
        crc32::Crc32 hasher;
        hasher.update(std::span<const uint8_t>(dst, body_len));
        uint32_t crc = hasher.finalize();
        for (int i = 0; i < 4; ++i) dst[body_len + i] = static_cast<uint8_t>(crc >> (8 * i));
    });
}

Result<std::optional<std::pair<uint8_t, std::span<const uint8_t>>>> parse_side_transport_wrapper(
    std::span<const uint8_t> bytes) {
    auto kind = side_frame_kind(bytes);
    if (!kind) return std::optional<std::pair<uint8_t, std::span<const uint8_t>>>{};
    return std::optional<std::pair<uint8_t, std::span<const uint8_t>>>(std::make_pair(*kind, bytes.subspan(1)));
}

SideHeaderBytes full_frame_prefix(uint32_t template_id, uint8_t generation, int64_t base_delta) {
    SideHeaderBytes prefix;
    prefix.push(SIDE_TRANSPORT_KIND_FULL);
    prefix.uleb128((uint64_t(template_id) << TEMPLATE_GEN_BITS) | uint64_t(generation & TEMPLATE_GEN_MASK));
    prefix.uleb128(zigzag(base_delta));
    return prefix;
}

SharedBytes encode_full_frame(std::span<const uint8_t> raw, uint32_t template_id, uint8_t generation,
                              int64_t base_delta) {
    auto prefix = full_frame_prefix(template_id, generation, base_delta);
    size_t data_len = raw.size() - wire_format::CRC32_BYTES;
    return shared_bytes::convert<SharedBytes>(frame_with_crc_from_parts({prefix.as_slice(), raw.first(data_len)}));
}

Result<void> check_frame_crc(std::span<const uint8_t> bytes) {
    if (bytes.size() < wire_format::CRC32_BYTES) return Err(TelemetryError::Unpack("short side frame"));
    size_t data_len = bytes.size() - wire_format::CRC32_BYTES;
    uint32_t crc = crc32_bytes(bytes.first(data_len));
    for (size_t i = 0; i < 4; ++i) {
        if (static_cast<uint8_t>(crc >> (8 * i)) != bytes[data_len + i])
            return Err(TelemetryError::Unpack("side frame crc32 mismatch"));
    }
    return Ok();
}

Result<std::tuple<uint32_t, uint8_t, size_t>> template_id_and_gen(std::span<const uint8_t> bytes) {
    size_t off = 1;
    SEDS_TRY_ASSIGN(uint64_t field, read_uleb128_local(bytes, off));
    uint64_t id = field >> TEMPLATE_GEN_BITS;
    if (id > UINT32_MAX) return Err(TelemetryError::Unpack("side template id too large"));
    return std::make_tuple(static_cast<uint32_t>(id),
                           static_cast<uint8_t>(static_cast<uint8_t>(field) & TEMPLATE_GEN_MASK), off);
}

Result<std::tuple<uint32_t, uint8_t, int64_t, SharedSlice<uint8_t>>> decode_full_frame(std::span<const uint8_t> bytes) {
    SEDS_TRY_ASSIGN(auto view, decode_full_frame_view(bytes));
    auto [template_id, generation, base_delta, canonical] = view;
    return std::make_tuple(template_id, generation, base_delta, canonical_from_full_view(canonical));
}

Result<std::tuple<uint32_t, uint8_t, int64_t, std::span<const uint8_t>>> decode_full_frame_view(
    std::span<const uint8_t> bytes) {
    const auto SHORT = TelemetryError::Unpack("short side full frame");
    if (bytes.empty() || bytes[0] != SIDE_TRANSPORT_KIND_FULL) return Err(SHORT);
    SEDS_TRY(check_frame_crc(bytes));
    SEDS_TRY_ASSIGN(auto idgen, template_id_and_gen(bytes));
    auto [template_id, generation, off] = idgen;
    SEDS_TRY_ASSIGN(uint64_t raw_delta, read_uleb128_local(bytes, off));
    int64_t base_delta = unzigzag(raw_delta);
    if (template_id == 0 || bytes.size() < off + 1 + wire_format::CRC32_BYTES) return Err(SHORT);
    return std::make_tuple(template_id, generation, base_delta, bytes.subspan(off));
}

SharedSlice<uint8_t> canonical_from_full_view(std::span<const uint8_t> view) {
    return frame_with_crc_from_parts({view.first(view.size() - wire_format::CRC32_BYTES)});
}

uint64_t canonical_packet_progress_key(uint64_t packet_id, size_t max_frame_bytes) {
    auto bytes = usize_le(max_frame_bytes);
    return packet::hash_bytes_u64(packet_id, bytes);
}

}  // namespace sedsnet::side_transport
