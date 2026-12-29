// Port of src/side_transport/template.rs: header templates (extraction,
// storage views and COMPACT frame reconstruction).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>
#include <vector>

#include "config/ids.hpp"
#include "error.hpp"
#include "shared_bytes.hpp"
#include "side_transport.hpp"
#include "varint.hpp"

namespace sedsnet::side_transport {

/// `SideHeaderTemplate`.
struct SideHeaderTemplate {
    uint64_t hash = 0;
    /// Canonical flags without the per-packet bits (compressed, nonce).
    uint8_t base_flags = 0;
    /// The canonical static header after the flags byte: type, source,
    /// epoch, endpoints and contract (`Arc<[u8]>`, shared by clones).
    SharedSlice<uint8_t> header_;

    std::span<const uint8_t> header() const { return header_.span(); }

    /// `source_address`: sender identity of the retained, validated header.
    std::optional<uint32_t> source_address() const;

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
    /// `has_target_contract`: the retained header froze explicit destination
    /// holders (contract targets).
    bool has_target_contract() const;
#endif

    /// `data_type`.
    std::optional<DataType> data_type() const;

    /// `is_ack`: templates never carry a reliable header; an ACK is known by
    /// its type.
    bool is_ack() const;

    friend bool operator==(const SideHeaderTemplate& a, const SideHeaderTemplate& b) {
        return a.hash == b.hash && a.base_flags == b.base_flags && a.header_ == b.header_;
    }
};

/// `SideHeaderTemplateView<'a>`: borrows the frame it was extracted from.
struct SideHeaderTemplateView {
    uint64_t hash = 0;
    uint8_t base_flags = 0;
    std::span<const uint8_t> header;

    /// `into_owned`.
    SideHeaderTemplate into_owned() const {
        return SideHeaderTemplate{hash, base_flags, SharedSlice<uint8_t>::copy_from(header)};
    }
};

/// `SideFrameParts<'a>`: a canonical frame split into its template and
/// per-packet fields (borrowing the frame).
struct SideFrameParts {
    SideHeaderTemplateView template_;
    DataType ty;
    uint8_t flags = 0;
    uint64_t timestamp = 0;
    std::optional<size_t> size;
    uint16_t nonce = 0;
    std::span<const uint8_t> payload;
};

/// `SideFramePartsOwned<'a>`.
struct SideFramePartsOwned {
    SideHeaderTemplate template_;
    uint64_t timestamp = 0;
    SideFrameParts parts;
};

/// `crc32_bytes`.
uint32_t crc32_bytes(std::span<const uint8_t> data);

/// `read_uleb128_local`.
inline Result<uint64_t> read_uleb128_local(std::span<const uint8_t> buf, size_t& off) {
    return varint::read_u64(buf, off);
}

/// `write_uleb128_local`.
void write_uleb128_local(uint64_t value, std::vector<uint8_t>& out);

/// `SideHeaderBytes`: the variable header of a side frame, built on the
/// stack: a kind byte and at most six ULEB128 fields.
struct SideHeaderBytes {
    std::array<uint8_t, 64> bytes{};
    size_t len = 0;

    void push(uint8_t byte) { bytes[len++] = byte; }
    /// Same encoding as `write_uleb128_local`.
    void uleb128(uint64_t value) {
        for (;;) {
            uint8_t byte = static_cast<uint8_t>(value & 0x7F);
            value >>= 7;
            if (value != 0) byte |= 0x80;
            push(byte);
            if (value == 0) break;
        }
    }
    std::span<const uint8_t> as_slice() const { return std::span<const uint8_t>(bytes.data(), len); }
};

/// `extract_side_header_template`.
Result<SideFramePartsOwned> extract_side_header_template(std::span<const uint8_t> bytes);

/// `extract_side_header_template_view`: split an admitted canonical frame
/// (CRC included, not re-verified) into its template and per-packet fields.
/// Frames with a reliable header have no template.
Result<SideFrameParts> extract_side_header_template_view(std::span<const uint8_t> bytes);

/// `compact_frame_head`: the per-packet head of a COMPACT frame (kind,
/// template id and generation, timestamp delta, size, nonce).
SideHeaderBytes compact_frame_head(const SideFrameParts& parts, uint32_t template_id, uint8_t generation,
                                   uint64_t base);

/// `compact_fields` (private upstream): (canonical flags, timestamp/size/nonce
/// bytes, payload offset).
Result<std::tuple<uint8_t, SideHeaderBytes, size_t>> compact_fields(const SideHeaderTemplate& tmpl,
                                                                    std::span<const uint8_t> bytes, size_t off,
                                                                    uint64_t base);

/// `reconstruct_side_compact_frame`: rebuild the canonical frame a COMPACT
/// frame (CRC32 already checked) stands for. `off` is the offset after the
/// template id; `base` the template's base timestamp.
Result<SharedBytes> reconstruct_side_compact_frame(const SideHeaderTemplate& tmpl, std::span<const uint8_t> bytes,
                                                   size_t off, uint64_t base);

}  // namespace sedsnet::side_transport
