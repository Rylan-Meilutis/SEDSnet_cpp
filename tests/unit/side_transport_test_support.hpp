// Helpers for the side_transport / side_peek / wire_bundle tests: the
// `#[cfg(test)]` helpers of src/side_transport.rs and small fixtures.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "config.hpp"
#include "crc32.hpp"
#include "packet.hpp"
#include "shared_bytes.hpp"
#include "side_transport.hpp"
#include "side_transport/frame.hpp"
#include "side_transport/template.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

namespace sedsnet::test {

using Bytes = std::vector<uint8_t>;

/// `Arc::<[u8]>::from(b)`.
inline SharedSlice<uint8_t> shared(std::span<const uint8_t> b) { return SharedSlice<uint8_t>::copy_from(b); }
inline SharedSlice<uint8_t> shared(const Bytes& b) {
    return SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(b));
}

/// `test_chunk_frame`: a chunk frame built by hand.
inline Bytes test_chunk_frame(uint32_t transfer, uint16_t index, uint16_t total, std::span<const uint8_t> payload) {
    Bytes frame{side_transport::SIDE_TRANSPORT_KIND_CHUNK};
    uint16_t t = static_cast<uint16_t>(transfer);
    frame.push_back(static_cast<uint8_t>(t));
    frame.push_back(static_cast<uint8_t>(t >> 8));
    side_transport::write_uleb128_local(side_transport::chunk_position(index, total), frame);
    frame.insert(frame.end(), payload.begin(), payload.end());
    uint32_t crc = side_transport::crc32_bytes(frame);
    for (int i = 0; i < 4; ++i) frame.push_back(static_cast<uint8_t>(crc >> (8 * i)));
    return frame;
}

/// `wrap_side_transport_frame`: a whole canonical frame stays bare;
/// otherwise the body is a one-byte template id followed by a frame.
inline SharedBytes wrap_side_transport_frame(uint8_t kind, std::span<const uint8_t> body) {
    if (kind != side_transport::SIDE_TRANSPORT_KIND_FULL) std::abort();
    if (wire_format::verify_frame_crc(body).is_ok() && !wire_format::is_marker_byte(body[0])) return shared_bytes::convert<SharedBytes>(shared(body));
    return side_transport::encode_full_frame(body.subspan(1), uint32_t(body[0]), 0, 0);
}

/// `test_compact_frame`: a COMPACT frame for canonical `raw` under template
/// `id` with base `base`.
inline SharedBytes test_compact_frame(std::span<const uint8_t> raw, uint32_t id, uint64_t base) {
    auto parts = side_transport::extract_side_header_template_view(raw);
    if (parts.is_err()) std::abort();
    auto head = side_transport::compact_frame_head(parts.value(), id, 0, base);
    return shared_bytes::convert<SharedBytes>(
        side_transport::frame_with_crc_from_parts({head.as_slice(), parts.value().payload}));
}

/// `test_parse_chunk_frame`: `(transfer, index, total, payload)`.
inline std::optional<std::tuple<uint32_t, uint16_t, uint16_t, std::span<const uint8_t>>> test_parse_chunk_frame(
    std::span<const uint8_t> frame) {
    if (frame.empty() || frame[0] != side_transport::SIDE_TRANSPORT_KIND_CHUNK) return std::nullopt;
    auto body = frame.subspan(1, frame.size() - wire_format::CRC32_BYTES - 1);
    auto parsed = side_transport::parse_chunk_header(body);
    if (parsed.is_err()) return std::nullopt;
    auto [transfer, index, total, header] = parsed.value();
    return std::make_tuple(transfer, index, total, body.subspan(header));
}

/// A schema type on RADIO, registered once (upstream `ty` / `bd_type`).
inline DataType radio_type(std::string_view name, MessageElement element, ReliableMode reliable) {
    ensure_common_test_schema();
    if (auto known = DataType::try_named(name)) return *known;
    DataEndpoint ep = DataEndpoint::named("RADIO");
    auto made = config::register_data_type(name, element, std::span<const DataEndpoint>(&ep, 1), reliable, 10);
    if (made.is_err()) std::abort();
    return made.value();
}

inline MessageElement f32s(size_t n) {
    return MessageElement::Static(n, MessageDataType::Float32, MessageClass::Data);
}
inline MessageElement binary_element() { return MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data); }

/// A packet to RADIO with a fixed nonce.
inline Packet radio_packet(DataType ty, std::string_view sender, uint64_t ts, const Bytes& payload,
                           std::optional<uint16_t> nonce = std::nullopt) {
    DataEndpoint ep = DataEndpoint::named("RADIO");
    auto p = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, ts, shared(payload));
    if (p.is_err()) std::abort();
    if (nonce) return std::move(p).value().with_nonce(*nonce);
    return std::move(p).value();
}

inline Bytes to_vec(const SharedSlice<uint8_t>& b) { return b.to_vec(); }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
inline Bytes to_vec(const SharedBytes& b) { return b.to_vec(); }
#endif

inline Bytes f32_payload(std::initializer_list<float> vals) {
    Bytes out;
    for (float v : vals) {
        uint32_t bits;
        std::memcpy(&bits, &v, 4);
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(bits >> (8 * i)));
    }
    return out;
}

inline Bytes fix_crc(Bytes b) {
    if (b.size() >= 4) {
        size_t n = b.size() - 4;
        uint32_t crc = crc32::crc32(std::span<const uint8_t>(b.data(), n));
        for (int i = 0; i < 4; ++i) b[n + i] = static_cast<uint8_t>(crc >> (8 * i));
    }
    return b;
}

inline std::vector<std::span<const uint8_t>> spans(const std::vector<Bytes>& frames, size_t n = SIZE_MAX) {
    std::vector<std::span<const uint8_t>> out;
    for (size_t i = 0; i < frames.size() && i < n; ++i) out.emplace_back(frames[i]);
    return out;
}

}  // namespace sedsnet::test
