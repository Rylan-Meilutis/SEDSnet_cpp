// Port of src/side_peek.rs.
#include "side_peek.hpp"

#include <algorithm>

#include "side_transport.hpp"
#include "side_transport/frame.hpp"
#include "side_transport/template.hpp"
#include "wire_format.hpp"

namespace sedsnet::side_peek {

namespace st = side_transport;

namespace {

template <class T>
void remember(std::deque<std::pair<uint32_t, T>>& list, uint32_t id, T value) {
    list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& e) { return e.first == id; }), list.end());
    if (list.size() >= MAX_REMEMBERED) list.pop_front();
    list.emplace_back(id, value);
}

template <class T>
std::optional<T> lookup(const std::deque<std::pair<uint32_t, T>>& list, uint32_t id) {
    for (auto it = list.rbegin(); it != list.rend(); ++it)
        if (it->first == id) return it->second;
    return std::nullopt;
}

std::optional<uint8_t> reliable_flags_of(const wire_format::TelemetryFrameInfo& info) {
    if (!info.reliable) return std::nullopt;
    return info.reliable->flags;
}

}  // namespace

bool is_side_transport_frame(std::span<const uint8_t> bytes) {
    auto kind = st::side_frame_kind(bytes);
    return kind && (*kind == st::SIDE_TRANSPORT_KIND_FULL || *kind == st::SIDE_TRANSPORT_KIND_COMPACT ||
                    *kind == st::SIDE_TRANSPORT_KIND_CHUNK);
}

bool is_side_transport_chunk(std::span<const uint8_t> bytes) {
    return !bytes.empty() && bytes[0] == st::SIDE_TRANSPORT_KIND_CHUNK;
}

std::optional<SideChunk> side_chunk(std::span<const uint8_t> bytes) {
    auto body = st::checked_chunk_body(bytes);
    if (body.is_err()) return std::nullopt;
    auto header = st::parse_chunk_header(body.value());
    if (header.is_err()) return std::nullopt;
    auto [transfer, index, total, header_len] = header.value();
    return SideChunk{static_cast<uint16_t>(transfer), index, total, body.value().subspan(header_len)};
}

std::optional<SideChunk> side_chunk_unchecked(std::span<const uint8_t> bytes) {
    if (!is_side_transport_chunk(bytes) || bytes.size() < 1 + wire_format::CRC32_BYTES + 4) return std::nullopt;
    auto body = bytes.subspan(1, bytes.size() - wire_format::CRC32_BYTES - 1);
    auto header = st::parse_chunk_header(body);
    if (header.is_err()) return std::nullopt;
    auto [transfer, index, total, header_len] = header.value();
    return SideChunk{static_cast<uint16_t>(transfer), index, total, body.subspan(header_len)};
}

std::optional<std::pair<uint32_t, std::vector<uint8_t>>> side_full_frame(std::span<const uint8_t> bytes) {
    auto decoded = st::decode_full_frame(bytes);
    if (decoded.is_err()) return std::nullopt;
    auto& [tmpl, gen, delta, raw] = decoded.value();
    (void)gen;
    (void)delta;
    return std::make_pair(tmpl, raw.to_vec());
}

std::optional<uint32_t> side_template_id(std::span<const uint8_t> bytes) {
    auto kind = st::side_frame_kind(bytes);
    if (!kind || (*kind != st::SIDE_TRANSPORT_KIND_FULL && *kind != st::SIDE_TRANSPORT_KIND_COMPACT))
        return std::nullopt;
    auto idgen = st::template_id_and_gen(bytes);
    if (idgen.is_err()) return std::nullopt;
    return std::get<0>(idgen.value());
}

std::optional<std::span<const uint8_t>> side_full_frame_prefix(std::span<const uint8_t> bytes) {
    if (bytes.empty() || bytes[0] != st::SIDE_TRANSPORT_KIND_FULL) return std::nullopt;
    auto idgen = st::template_id_and_gen(bytes);
    if (idgen.is_err()) return std::nullopt;
    size_t off = std::get<2>(idgen.value());
    if (st::read_uleb128_local(bytes, off).is_err()) return std::nullopt;
    if (off > bytes.size()) return std::nullopt;
    return bytes.subspan(off);
}

bool is_side_full_frame(std::span<const uint8_t> bytes) {
    return !bytes.empty() && bytes[0] == st::SIDE_TRANSPORT_KIND_FULL;
}

bool is_side_compact_frame(std::span<const uint8_t> bytes) {
    return st::side_frame_kind(bytes) == std::optional<uint8_t>(st::SIDE_TRANSPORT_KIND_COMPACT);
}

std::optional<DataType> peek_side_frame_type(std::span<const uint8_t> bytes) {
    auto peeker = SideFramePeeker::make(false);
    auto info = peeker.peek(bytes);
    if (!info) return std::nullopt;
    return info->ty;
}

std::optional<SideFrameInfo> SideFramePeeker::peek_frame(std::span<const uint8_t> bytes, bool complete) {
    auto read = [complete](std::span<const uint8_t> raw) -> std::optional<wire_format::TelemetryFrameInfo> {
        auto info = complete ? wire_format::peek_frame_info(raw) : wire_format::peek_frame_info_inner(raw);
        if (info.is_err()) return std::nullopt;
        return std::move(info).value();
    };
    auto kind = st::side_frame_kind(bytes);
    if (!kind) {
        auto info = read(bytes);
        if (!info) return std::nullopt;
        return SideFrameInfo{info->envelope.ty, SideFrameKind::Canonical, reliable_flags_of(*info)};
    }
    switch (*kind) {
        case st::SIDE_TRANSPORT_KIND_FULL: {
            // Kind, template id/generation and base delta precede the
            // canonical data.
            uint32_t tmpl = 0;
            std::optional<wire_format::TelemetryFrameInfo> info;
            if (complete) {
                auto decoded = st::decode_full_frame(bytes);
                if (decoded.is_err()) return std::nullopt;
                tmpl = std::get<0>(decoded.value());
                auto peeked = wire_format::peek_frame_info(std::get<3>(decoded.value()).span());
                if (peeked.is_err()) return std::nullopt;
                info = std::move(peeked).value();
            } else {
                auto idgen = st::template_id_and_gen(bytes);
                if (idgen.is_err()) return std::nullopt;
                tmpl = std::get<0>(idgen.value());
                size_t off = std::get<2>(idgen.value());
                if (st::read_uleb128_local(bytes, off).is_err()) return std::nullopt;
                if (off > bytes.size()) return std::nullopt;
                // A fragment ends mid-frame: no CRC to strip or check.
                std::vector<uint8_t> data(bytes.begin() + static_cast<std::ptrdiff_t>(off), bytes.end());
                data.insert(data.end(), {0, 0, 0, 0});
                auto peeked = wire_format::peek_frame_info_unchecked(data);
                if (peeked.is_err()) return std::nullopt;
                info = std::move(peeked).value();
            }
            if (header_templates_) remember(templates_, tmpl, info->envelope.ty);
            return SideFrameInfo{info->envelope.ty, SideFrameKind::Full, reliable_flags_of(*info)};
        }
        case st::SIDE_TRANSPORT_KIND_COMPACT: {
            auto idgen = st::template_id_and_gen(bytes);
            if (idgen.is_err()) return std::nullopt;
            auto ty = lookup(templates_, std::get<0>(idgen.value()));
            if (!ty) return std::nullopt;
            return SideFrameInfo{*ty, SideFrameKind::Compact, std::nullopt};
        }
        case st::SIDE_TRANSPORT_KIND_CHUNK: {
            if (!complete) return std::nullopt;
            auto body = st::checked_chunk_body(bytes);
            if (body.is_err()) return std::nullopt;
            auto header = st::parse_chunk_header(body.value());
            if (header.is_err()) return std::nullopt;
            auto [transfer, index, total, header_len] = header.value();
            (void)total;
            if (index == 0) {
                auto inner = peek_frame(body.value().subspan(header_len), false);
                if (!inner) return std::nullopt;
                SideFrameInfo info = *inner;
                info.kind = SideFrameKind::Chunk;
                remember(chunks_, transfer, info);
                return info;
            }
            auto known = lookup(chunks_, transfer);
            if (!known) return std::nullopt;
            known->reliable_flags = std::nullopt;
            return known;
        }
        default:
            return std::nullopt;
    }
}

}  // namespace sedsnet::side_peek
