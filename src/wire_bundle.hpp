// Port of src/wire_bundle.rs: compact bundles, several canonical frames in
// one side frame.
//
//   bundle = MARKER | [table check u16 LE, MARKER_TABLE bit] | base_ts ULEB128
//            | record+ | CRC32-LE(MARKER .. last record)
//   record = len ULEB128 | elide | [flags] | [type ULEB128]
//          | [source: ULEB128, or 1-byte node index]
//          | [epoch | endpoints | contract, unless elided; contract targets as
//             1-byte node indices when elide bit E_TARGET_INDEX is set]
//          | ts zigzag ULEB128 (delta from the previous record, the first from base_ts)
//          | [logical size ULEB128, compressed or sealed payloads]
//          | [nonce: ULEB128, or zigzag delta from the previous record's nonce]
//          | [reliable header]
//          | [origin: as canonical, or with E_ORIGIN_DELTA the zigzag ULEB128
//             delta of the sequence from the previous record's]
//          | payload
//          | [CRC32-LE of the rebuilt canonical frame, MARKER_RECORD_CRC only]
//
// The receiver rebuilds each canonical frame byte for byte (CRC included).
// Node table: every node is built with the same ordered list of node names
// (`set_node_table`); a record then names a source address, or a frozen
// target hash, by its 1-byte position in that list.
//
// The module itself is built in every configuration (as upstream); the
// router uses it under `compact-bundle`, and `batch` / `lz_lite` exist with
// `batch-delta`.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "dyn_fn.hpp"
#include "error.hpp"

namespace sedsnet::wire_bundle {

/// First byte of a compact bundle without node-table references.
inline constexpr uint8_t BUNDLE_MARKER = 0x62;
/// Marker bit: the bundle's records may use the node table; a 16-bit table
/// check follows the marker.
inline constexpr uint8_t BUNDLE_MARKER_TABLE = 0x63;
/// Marker bit: every record also carries its own CRC32.
inline constexpr uint8_t BUNDLE_MARKER_RECORD_CRC = 0x04;
/// Upper bound on records accepted from one bundle.
inline constexpr size_t MAX_BUNDLE_RECORDS = 64;

/// `is_bundle`: is `bytes` a compact bundle (by its first byte)?
inline bool is_bundle(std::span<const uint8_t> bytes) {
    constexpr uint8_t VARYING = (BUNDLE_MARKER_TABLE ^ BUNDLE_MARKER) | BUNDLE_MARKER_RECORD_CRC;
    return !bytes.empty() && (bytes[0] & static_cast<uint8_t>(~VARYING)) == BUNDLE_MARKER;
}

/// `set_node_table`: set the ordered node-name table every node on bundle
/// links shares (at most 64 names; the rest are ignored). `names` and every
/// string must have static storage duration (upstream `&'static [&'static
/// str]`). Set it once at start-up, before any bundle is packed or received.
void set_node_table(std::span<const std::string_view> names);

/// `frame_bundleable`: whether `frame` can travel inside a bundle: a
/// canonical (not side-wrapped), CRC-valid, unsealed frame.
bool frame_bundleable(std::span<const uint8_t> frame);

/// `frame_priority`: the transport priority of a canonical frame (higher is
/// more urgent), or `nullopt` when the frame is not canonical.
std::optional<uint8_t> frame_priority(std::span<const uint8_t> frame);

/// `BundleWriter`: builds one bundle from canonical frames, in the order
/// they are pushed, within a byte budget.
class BundleWriter {
public:
    /// `new`: a writer whose finished bundle is at most `budget` bytes.
    static BundleWriter make(size_t budget, bool record_crc);

    /// `count`: records in the bundle so far.
    size_t count() const { return count_; }
    /// `len`: bytes the bundle would have if finished now.
    size_t len() const { return out_.size() + 4; }
    /// `is_empty`.
    bool is_empty() const { return count_ == 0; }
    /// `cost`: bytes `frame` would add to the bundle; `Err` when it cannot
    /// join one.
    Result<size_t> cost(std::span<const uint8_t> frame);
    /// `try_push`: append `frame` when it fits the budget: `true` when added,
    /// `false` when it would not fit (or the bundle holds MAX_BUNDLE_RECORDS).
    Result<bool> try_push(std::span<const uint8_t> frame);
    /// `finish`: the finished bundle, or `nullopt` when nothing was pushed.
    std::optional<std::vector<uint8_t>> finish() &&;

private:
    Result<std::pair<size_t, uint64_t>> encode(std::span<const uint8_t> frame);

    std::vector<uint8_t> out_;
    std::vector<uint8_t> record_;
    std::vector<uint8_t> previous_;
    size_t count_ = 0;
    size_t budget_ = 0;
    bool record_crc_ = false;
};

/// `pack_bundle`: pack canonical frames, in the given order, into one bundle.
Result<std::vector<uint8_t>> pack_bundle(std::span<const std::span<const uint8_t>> frames);

/// `pack_bundle_with`: `pack_bundle` over `count` frames that `frame(i)`
/// returns.
Result<std::vector<uint8_t>> pack_bundle_with(size_t count, DynFnMut<std::span<const uint8_t>(size_t)> frame);

/// `unpack_bundle`: verify a bundle and hand each rebuilt canonical frame to
/// `each`, in order. Returns the number of frames `each` accepted.
Result<size_t> unpack_bundle(std::span<const uint8_t> bytes, DynFnMut<Result<void>(std::span<const uint8_t>)> each);

/// `unpack_bundle_frames`: verify a bundle and return its rebuilt frames.
Result<std::vector<std::vector<uint8_t>>> unpack_bundle_frames(std::span<const uint8_t> bytes);

// ---------------------------------------------------------------------------
// Module-private items of wire_bundle.rs, shared with wire_bundle/batch.cpp
// (Rust `super::` imports).
// ---------------------------------------------------------------------------

inline constexpr uint8_t F_COMPRESSED = 0x01;
inline constexpr uint8_t F_RELIABLE = 0x02;
inline constexpr uint8_t F_CONTRACT = 0x04;
inline constexpr uint8_t F_NONCE = 0x08;
inline constexpr uint8_t F_E2E = 0x10;
inline constexpr uint8_t F_EPS = 0x60;
inline constexpr uint8_t F_EP_ONE = 0x20;
inline constexpr uint8_t F_EP_LIST = 0x40;
inline constexpr uint8_t F_EPOCH = 0x80;
inline constexpr uint8_t F_SIZED = F_COMPRESSED | F_E2E;
/// Flags that shape the static header after the source.
inline constexpr uint8_t F_STATIC = F_CONTRACT | F_EPS | F_EPOCH;

/// `BAD`: one error for every malformed bundle or unbundleable frame.
inline TelemetryError BAD() { return TelemetryError::Unpack("bad compact bundle"); }

/// `put_uleb`.
void put_uleb(std::vector<uint8_t>& out, uint64_t v);
/// `put`.
void put(std::vector<uint8_t>& out, std::span<const uint8_t> bytes);

/// `nodes`: the node table (empty when unset).
std::span<const std::string_view> nodes();
/// `table_check`: 16-bit check of the node table carried by MARKER_TABLE
/// bundles.
std::array<uint8_t, 2> table_check();

/// `Fields<'a>`: header fields of one frame, shared by the canonical and
/// record forms (borrowing the frame or record bytes).
struct Fields {
    uint8_t flags = 0;
    uint32_t ty = 0;
    uint32_t src = 0;
    /// Epoch, endpoint and contract bytes of the static header.
    std::span<const uint8_t> rest;
    /// The contract holds 1-byte node indices for its targets (record form).
    bool targets_indexed = false;
    uint64_t ts = 0;
    uint32_t size = 0;
    uint16_t nonce = 0;
    std::span<const uint8_t> rel;
    /// The frame has an origin field (an application type, not ACK-only).
    bool origin_field = false;
    /// Its epoch (0: unstamped) and sequence.
    std::pair<uint16_t, uint16_t> origin{0, 0};
    std::span<const uint8_t> payload;
};

/// `Reader<'a>`.
struct Reader {
    std::span<const uint8_t> buf;
    size_t off = 0;

    std::optional<std::span<const uint8_t>> take(size_t n);
    std::optional<uint8_t> byte();
    std::optional<uint64_t> uleb();
    /// A ULEB128 field that must fit 32 bits.
    std::optional<uint32_t> u32();
    std::optional<size_t> len();
    std::span<const uint8_t> rest();
    std::optional<std::span<const uint8_t>> static_rest(uint8_t flags, bool indexed);
    std::optional<std::span<const uint8_t>> reliable(uint8_t flags);
};

/// `checked`: split `bytes` into data and its trailing CRC32-LE, checking it.
std::optional<std::span<const uint8_t>> checked(std::span<const uint8_t> bytes);

/// `read_fields`: one frame's fields into `p` (canonical form when `rec` is
/// false, else a bundle record relative to the previous record in `p`).
bool read_fields(std::span<const uint8_t> buf, bool rec, bool first, bool table, Fields& p);

/// `contract_declares_reliable`.
bool contract_declares_reliable(std::span<const uint8_t> rest, uint8_t flags);

/// `parse_canonical`.
std::optional<Fields> parse_canonical(std::span<const uint8_t> frame);

/// `zigzag` / `unzigzag` / `zigzag32` / `unzigzag32` (bundle-local forms).
constexpr uint64_t zigzag(uint64_t delta) {
    int64_t d = static_cast<int64_t>(delta);
    return (static_cast<uint64_t>(d) << 1) ^ static_cast<uint64_t>(d >> 63);
}
constexpr uint64_t unzigzag(uint64_t v) {
    return static_cast<uint64_t>(static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1));
}
constexpr uint32_t zigzag32(uint32_t delta) {
    int32_t d = static_cast<int32_t>(delta);
    return (static_cast<uint32_t>(d) << 1) ^ static_cast<uint32_t>(d >> 31);
}
constexpr uint32_t unzigzag32(uint32_t v) {
    return static_cast<uint32_t>(static_cast<int32_t>(v >> 1) ^ -static_cast<int32_t>(v & 1));
}

/// `write_fields`: one frame's fields, as a bundle record relative to `p`
/// (`rec`), or the canonical frame with its CRC32.
void write_fields(const Fields& c, bool rec, bool table, const Fields* p, std::vector<uint8_t>& out);

}  // namespace sedsnet::wire_bundle
