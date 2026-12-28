// Port of src/wire_bundle/batch.rs (feature `batch-delta`): delta batches,
// several canonical frames in one side frame, grouped by stream, with the
// per-packet fields and payload of each frame sent as a difference from the
// previous frame of the same stream, and an optional outer codec.
//
//   batch = 0x6A | bflags | [table check u16 LE, BATCH_TABLE]
//           | [ULEB128(body length), codec != 0] | body or codec(body) | CRC32-LE
//   bflags = 0x01 node table | 0x02 per-group check | 0x0C codec
//            (0x00 none, 0x04 lz-lite, 0x08 zstd)
//   body  = ULEB128(base ts) | group+
//   group = ULEB128(items - 1) | ULEB128(head length) | head | item*
//           | [CRC32-LE over the group's canonical frame CRCs, BATCH_GROUP_CRC]
//   head  = a compact-bundle record, relative to the previous group's head
//   item  = dflags | [canonical flags, D_FLAGS] | [zigzag ts delta, unless D_TS_STEP]
//           | [logical size] | [zigzag nonce delta, F_NONCE]
//           | [reliable header, unless D_REL_NEXT]
//           | [origin as canonical, unless D_ORIGIN_NEXT] | payload part
//
// The zstd outer codec is built with `batch-zstd`; without it a Zstd request
// sends the body uncompressed and a zstd-coded batch is refused.
#pragma once

#if SEDSNET_FEATURE_BATCH_DELTA

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "dyn_fn.hpp"
#include "error.hpp"
#include "wire_bundle.hpp"

namespace sedsnet::wire_bundle::batch {

/// `RELIABLE_REFUSED`: `BatchWriter::try_push`'s refusal of a reliable frame
/// under `BatchOptions::refuse_reliable`.
inline TelemetryError RELIABLE_REFUSED() { return TelemetryError::Io("reliable frame not batched"); }

/// First byte of a delta batch.
inline constexpr uint8_t BATCH_MARKER = 0x6A;
/// `bflags`: records may use the node table (a 16-bit check follows).
inline constexpr uint8_t BATCH_TABLE = 0x01;
/// `bflags`: every group ends in a check of its rebuilt frames.
inline constexpr uint8_t BATCH_GROUP_CRC = 0x02;
inline constexpr uint8_t CODEC_MASK = 0x0C;
inline constexpr uint8_t BFLAGS_KNOWN = BATCH_TABLE | BATCH_GROUP_CRC | CODEC_MASK;
/// Largest batch body (before the outer codec) a receiver accepts.
inline constexpr size_t MAX_BATCH_RAW = 4096;
/// Most frames in one batch.
inline constexpr size_t MAX_BATCH_ITEMS = MAX_BUNDLE_RECORDS;
/// Most payload bytes, summed over its rebuilt frames, one batch carries.
inline constexpr size_t MAX_BATCH_PAYLOAD = 2 * MAX_BATCH_RAW;

/// Outer codec over a batch body.
enum class OuterCodec {
    /// No outer codec.
    None,
    /// `lz_lite`: no decoder memory beyond the body, 512 B encoder table.
    LzLite,
    /// zstd level 1.
    Zstd,
};

/// `OuterCodec::bits`.
constexpr uint8_t outer_codec_bits(OuterCodec c) {
    switch (c) {
        case OuterCodec::None:
            return 0x00;
        case OuterCodec::LzLite:
            return 0x04;
        case OuterCodec::Zstd:
            return 0x08;
    }
    return 0x00;
}

/// How a `BatchWriter` builds a batch.
struct BatchOptions {
    /// Outer codec to try at `finish`; used only when the result is smaller.
    OuterCodec codec = OuterCodec::None;
    /// Per-group checks (ignored with an outer codec).
    bool group_crc = false;
    /// Largest batch, before the outer codec, `try_push` builds.
    size_t max_raw_bytes = MAX_BATCH_RAW;
    /// Use the node table (`set_node_table`) when one is set.
    bool node_table = true;
    /// Refuse frames carrying a reliable header.
    bool refuse_reliable = false;
};

/// `is_batch`: is `bytes` a delta batch (by its first byte)?
inline bool is_batch(std::span<const uint8_t> bytes) { return !bytes.empty() && bytes[0] == BATCH_MARKER; }

/// `Group` (private upstream).
struct Group {
    /// The group's first frame, as a record relative to the previous head.
    std::vector<uint8_t> head;
    /// Its canonical frame (the stream key and the next head's reference).
    std::vector<uint8_t> head_frame;
    /// The stream's latest frame (the next item's reference).
    std::vector<uint8_t> last;
    std::vector<uint8_t> items;
    size_t count = 0;
    uint64_t step = 0;
    /// The canonical CRC32s of the group's frames, in order.
    std::vector<uint8_t> crcs;
    /// The writer's frame count when this group last grew.
    size_t last_push = 0;
    /// The type of the group's frames, and whether they carry a reliable header.
    uint32_t ty = 0;
    bool reliable = false;

    size_t wire_len(bool group_crc) const;
};

/// Builds one delta batch from canonical frames.
class BatchWriter {
public:
    /// `new`.
    static BatchWriter make(BatchOptions opts);

    /// `unbounded`: a writer without the payload bound (test-only upstream,
    /// used by the reader's bound tests).
    BatchWriter unbounded() && {
        unbounded_ = true;
        return std::move(*this);
    }

    /// `count`.
    size_t count() const { return count_; }
    /// `is_empty`.
    bool is_empty() const { return count_ == 0; }
    /// `heap_bytes`: heap bytes the writer holds now (buffer capacities).
    size_t heap_bytes() const;
    /// `raw_len`: bytes the batch would have if finished now without an
    /// outer codec.
    size_t raw_len() const { return head_len() + body_len() + 4; }
    /// `try_push`: `true` when added, `false` when it would not fit.
    Result<bool> try_push(std::span<const uint8_t> frame);
    /// `finish`: the finished batch, or `nullopt` when nothing was pushed.
    std::optional<std::vector<uint8_t>> finish() const { return encode(opts_.codec); }
    /// `encode`: the batch as it stands with `codec` as the outer codec
    /// (used only when smaller), leaving the writer unchanged.
    std::optional<std::vector<uint8_t>> encode(OuterCodec codec) const;

private:
    bool table() const;
    bool group_crc() const { return opts_.group_crc && opts_.codec == OuterCodec::None; }
    size_t head_len() const { return 2 + (table() ? 2 : 0); }
    size_t body_len() const;

    BatchOptions opts_;
    std::vector<Group> groups_;
    size_t count_ = 0;
    uint64_t base_ts_ = 0;
    /// Payload bytes of the frames pushed so far.
    size_t payload_ = 0;
    bool unbounded_ = false;
};

/// `pack_batch`: pack canonical frames, in the given order, into one batch.
Result<std::vector<uint8_t>> pack_batch(std::span<const std::span<const uint8_t>> frames, BatchOptions opts);

/// `unpack_batch`: verify a batch and hand each rebuilt canonical frame to
/// `each`. Returns the frames accepted.
Result<size_t> unpack_batch(std::span<const uint8_t> bytes, DynFnMut<Result<void>(std::span<const uint8_t>)> each);

/// `unpack_batch_frames`: verify a batch and return its rebuilt frames.
Result<std::vector<std::vector<uint8_t>>> unpack_batch_frames(std::span<const uint8_t> bytes);

}  // namespace sedsnet::wire_bundle::batch

#endif
