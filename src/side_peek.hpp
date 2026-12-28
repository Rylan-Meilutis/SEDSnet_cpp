// Port of src/side_peek.rs: classify the frames a router puts on a packed
// side without its state.
//
// An application that filters a side's egress below the router sees
// canonical frames, side-transport FULL and compact frames, and chunks.
// Compact frames name a header template instead of carrying the type, and
// only a chunk's first fragment carries the inner frame's header.
// `SideFramePeeker` learns template and chunk identities from the frames it
// is shown, in transmit order, and classifies each one. Show it every frame
// the side emits, including those the filter drops.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "config/ids.hpp"

namespace sedsnet::side_peek {

/// How the frame was framed on the side.
enum class SideFrameKind {
    /// A canonical packed frame.
    Canonical,
    /// A side-transport frame carrying a full canonical frame.
    Full,
    /// A side-transport compact frame (its type comes from a learned template).
    Compact,
    /// A fragment of a larger frame.
    Chunk,
};

/// A classified side frame.
struct SideFrameInfo {
    DataType ty;
    SideFrameKind kind = SideFrameKind::Canonical;
    /// The reliable header flags, when the frame's header was visible (not
    /// for compact frames or later chunks).
    std::optional<uint8_t> reliable_flags;
    friend bool operator==(const SideFrameInfo&, const SideFrameInfo&) = default;
};

/// `MAX_REMEMBERED` (private upstream).
inline constexpr size_t MAX_REMEMBERED = 64;

/// Learns a side's header templates and chunk transfers from its frames.
class SideFramePeeker {
public:
    SideFramePeeker() = default;
    /// `new`: `header_templates`, the side was configured with header
    /// templates (`SideOptions::header_template_enabled`).
    static SideFramePeeker make(bool header_templates) {
        SideFramePeeker out;
        out.header_templates_ = header_templates;
        return out;
    }

    /// `peek`: classify one frame the side emitted; `nullopt` when it cannot
    /// be read.
    std::optional<SideFrameInfo> peek(std::span<const uint8_t> bytes) { return peek_frame(bytes, true); }

private:
    std::optional<SideFrameInfo> peek_frame(std::span<const uint8_t> bytes, bool complete);

    bool header_templates_ = false;
    std::deque<std::pair<uint32_t, DataType>> templates_;
    std::deque<std::pair<uint32_t, SideFrameInfo>> chunks_;
};

/// `is_side_transport_frame`: FULL, COMPACT or CHUNK (by the first byte).
bool is_side_transport_frame(std::span<const uint8_t> bytes);

/// `is_side_transport_chunk`.
bool is_side_transport_chunk(std::span<const uint8_t> bytes);

/// `SideChunk<'a>`: one fragment of a chunked side frame.
struct SideChunk {
    /// Transfer id shared by every chunk of the frame (16-bit content id).
    uint16_t transfer = 0;
    uint16_t index = 0;
    uint16_t total = 0;
    /// The fragment's bytes of the chunked frame (borrowed).
    std::span<const uint8_t> payload;
    friend bool operator==(const SideChunk& a, const SideChunk& b) {
        return a.transfer == b.transfer && a.index == b.index && a.total == b.total &&
               a.payload.data() == b.payload.data() && a.payload.size() == b.payload.size();
    }
};

/// `side_chunk`: a chunk frame's header and fragment, when `bytes` is a
/// chunk whose CRC32 is intact.
std::optional<SideChunk> side_chunk(std::span<const uint8_t> bytes);

/// `side_chunk_unchecked`: without checking its CRC32.
std::optional<SideChunk> side_chunk_unchecked(std::span<const uint8_t> bytes);

/// `side_full_frame`: a FULL frame's template id and the canonical frame it
/// carries (with its own CRC32), when the FULL CRC32 is intact.
std::optional<std::pair<uint32_t, std::vector<uint8_t>>> side_full_frame(std::span<const uint8_t> bytes);

/// `side_template_id`: the template id a FULL or COMPACT frame names
/// (without checking its CRC).
std::optional<uint32_t> side_template_id(std::span<const uint8_t> bytes);

/// `side_full_frame_prefix`: the start of the canonical frame inside the
/// first bytes of a FULL frame.
std::optional<std::span<const uint8_t>> side_full_frame_prefix(std::span<const uint8_t> bytes);

/// `is_side_full_frame`.
bool is_side_full_frame(std::span<const uint8_t> bytes);

/// `is_side_compact_frame`.
bool is_side_compact_frame(std::span<const uint8_t> bytes);

/// `peek_side_frame_type`: a frame's type without side state.
std::optional<DataType> peek_side_frame_type(std::span<const uint8_t> bytes);

}  // namespace sedsnet::side_peek
