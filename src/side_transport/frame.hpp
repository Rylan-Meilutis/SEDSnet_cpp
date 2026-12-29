// Port of src/side_transport/frame.rs: FULL frame encode/decode, CRC framing
// and the outgoing frame iterator.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <tuple>

#include "error.hpp"
#include "shared_bytes.hpp"
#include "side_transport.hpp"
#include "side_transport/template.hpp"

namespace sedsnet::side_transport {

/// `frame_with_crc_from_parts`: one allocation holding `parts` back to back,
/// followed by the little-endian CRC-32 of all of them.
SharedSlice<uint8_t> frame_with_crc_from_parts(std::span<const std::span<const uint8_t>> parts);
inline SharedSlice<uint8_t> frame_with_crc_from_parts(std::initializer_list<std::span<const uint8_t>> parts) {
    return frame_with_crc_from_parts(std::span<const std::span<const uint8_t>>(parts.begin(), parts.size()));
}

/// `SideTransportFrames`: an outgoing frame or lazily encoded chunks.
/// Retains the source plus at most the current chunk instead of allocating
/// every fragment before the first TX. Iterate with `next()` (Rust
/// `Iterator::next`; `ExactSizeIterator::len` is `len()`).
class SideTransportFrames {
public:
    /// `single`.
    static SideTransportFrames single(SharedBytes frame);
    /// `split`.
    static Result<SideTransportFrames> split(SharedBytes frame, size_t max_frame_bytes,
                                             std::span<const uint8_t> sender);

    /// `bootstraps_template`.
    bool bootstraps_template() const;
    /// `history_dependent`: canonical chunks do not mutate the side
    /// dictionary; full or compact frames retain their encoding-history
    /// serialization barrier.
    bool history_dependent() const;
    /// `progress_key`.
    uint64_t progress_key() const;
    /// `send_resuming`: `send(bytes) -> Result<void>`.
    template <class Send>
    Result<void> send_resuming(size_t& next_index, Send&& send) {
        if (next_index > total_) return Err(TelemetryError::BadArg());
        index_ = next_index;
        for (;;) {
            if (!admits_next()) return Err(TelemetryError::Io("memory pressure"));
            auto frame = next();
            if (!frame) break;
            SEDS_TRY(send(frame->span()));
            next_index = index_;
        }
        return Ok();
    }
    /// `wire_len`.
    size_t wire_len() const;

    /// `Iterator::next`.
    std::optional<SharedBytes> next();
    /// `Iterator::size_hint` / `ExactSizeIterator::len`.
    size_t len() const { return total_ - index_; }

    // Field access for the router porter and tests (private upstream).
    const SharedBytes& frame() const { return frame_; }
    size_t payload_budget() const { return payload_budget_; }
    size_t index() const { return index_; }
    size_t total() const { return total_; }

private:
    /// `admits_next`: one shared allocation-admission preflight.
    bool admits_next() const;

    SharedBytes frame_;
    size_t payload_budget_ = 0;
    std::array<uint8_t, 2> transfer_id_{};
    size_t index_ = 0;
    size_t total_ = 1;
};

/// `parse_side_transport_wrapper`: a side-transport frame's kind and the
/// bytes after its kind byte, or `nullopt` for a canonical frame. Nothing is
/// verified here.
Result<std::optional<std::pair<uint8_t, std::span<const uint8_t>>>> parse_side_transport_wrapper(
    std::span<const uint8_t> bytes);

/// `full_frame_prefix`: kind, template id and generation, and the zigzag
/// delta from the frame's timestamp to the template's base timestamp.
SideHeaderBytes full_frame_prefix(uint32_t template_id, uint8_t generation, int64_t base_delta);

/// `encode_full_frame`: a FULL frame for canonical `raw`.
SharedBytes encode_full_frame(std::span<const uint8_t> raw, uint32_t template_id, uint8_t generation,
                              int64_t base_delta);

/// `check_frame_crc`: the CRC32 trailer of a side frame matches all its
/// prior bytes.
Result<void> check_frame_crc(std::span<const uint8_t> bytes);

/// `template_id_and_gen`: template id and generation of a FULL or COMPACT
/// frame, and the offset after them.
Result<std::tuple<uint32_t, uint8_t, size_t>> template_id_and_gen(std::span<const uint8_t> bytes);

/// `decode_full_frame`: template id, generation, base delta and the
/// canonical frame with its own CRC32 (the FULL CRC32 is checked here).
Result<std::tuple<uint32_t, uint8_t, int64_t, SharedSlice<uint8_t>>> decode_full_frame(std::span<const uint8_t> bytes);

/// `decode_full_frame_view`: like `decode_full_frame`, with a borrowed view
/// of the canonical bytes followed by the FULL frame's own CRC32 in place of
/// the canonical CRC.
Result<std::tuple<uint32_t, uint8_t, int64_t, std::span<const uint8_t>>> decode_full_frame_view(
    std::span<const uint8_t> bytes);

/// `canonical_from_full_view`.
SharedSlice<uint8_t> canonical_from_full_view(std::span<const uint8_t> view);

/// `canonical_packet_progress_key`.
uint64_t canonical_packet_progress_key(uint64_t packet_id, size_t max_frame_bytes);

}  // namespace sedsnet::side_transport
