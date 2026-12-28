// Port of src/fec.rs: hop-by-hop packet-level forward error correction
// (erasure coding).
//
// A side may follow every block of up to `k` frames it sends with `r`
// repair frames; a receiver that lost up to `r` frames of a block rebuilds
// them from the frames it did receive plus the repairs. The code is
// systematic: protected frames go on the wire unchanged. Wire format
// (SEDSnet 9.0):
//
//   0x68 REPAIR  block u8 | k u8 | (r << 4) | j u8 | body | CRC32-LE
//   0x69 PIECE   block u8 | k u8 | (r << 4) | j u8 | offset ULEB128
//                | [offset == 0: body length ULEB128] | body[offset..offset + n] | CRC32-LE
//   body = tag[0..k] (2 bytes each) | parity
//
// `tag[i]` is the last two bytes of source frame `i`; source symbol `i` is
// `len_le16 || frame || zero padding`; `parity` is row `j` of a systematic
// Cauchy MDS code over GF(2^8) (polynomial 0x11D) whose row 0 is plain XOR.
// Wire limits: 1 <= k <= 32, 1 <= r <= 4, j < r.
//
// Build shape (upstream build.rs `emit_fec_cfgs`, mirrored below):
//   SEDSNET_FEC_RX  (cfg `sedsnet_fec_rx`): the build decodes repairs
//                   (feature `fec`, `fec-xor` or `fec-decode-xor`).
//   SEDSNET_FEC_XOR (cfg `sedsnet_fec_xor`): only row 0 is solved and sent
//                   (`fec-xor`, or `fec-decode-xor` without `fec`).
//   Sending (FecEncoder) stays `SEDSNET_FEATURE_FEC`.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "error.hpp"

#if (defined(SEDSNET_FEATURE_FEC) && SEDSNET_FEATURE_FEC) || \
    (defined(SEDSNET_FEATURE_FEC_DECODE_XOR) && SEDSNET_FEATURE_FEC_DECODE_XOR)
#define SEDSNET_FEC_RX 1
#else
#define SEDSNET_FEC_RX 0
#endif
#if (defined(SEDSNET_FEATURE_FEC_XOR) && SEDSNET_FEATURE_FEC_XOR) ||                \
    ((defined(SEDSNET_FEATURE_FEC_DECODE_XOR) && SEDSNET_FEATURE_FEC_DECODE_XOR) && \
     !(defined(SEDSNET_FEATURE_FEC) && SEDSNET_FEATURE_FEC))
#define SEDSNET_FEC_XOR 1
#else
#define SEDSNET_FEC_XOR 0
#endif

namespace sedsnet::fec {

/// First byte of a repair frame (a marker byte no other SEDSnet frame uses).
inline constexpr uint8_t FEC_REPAIR_MARKER = 0x68;
/// First byte of a split repair piece.
inline constexpr uint8_t FEC_REPAIR_PIECE_MARKER = 0x69;
/// Largest block (source frames per repair group).
inline constexpr uint8_t FEC_MAX_K = 32;
/// Largest number of repair frames per block on the wire (the standard).
inline constexpr uint8_t FEC_WIRE_MAX_R = 4;
/// Largest number of repair frames per block this build sends and solves
/// (1 with `fec-xor` and `fec-decode-xor`).
#if SEDSNET_FEC_XOR
inline constexpr uint8_t FEC_MAX_R = 1;
#else
inline constexpr uint8_t FEC_MAX_R = 4;
#endif
/// Frames a receiver keeps before it has seen a repair.
inline constexpr uint8_t FEC_DEFAULT_WINDOW = 8;
/// Largest receive window (frames).
inline constexpr uint8_t FEC_MAX_WINDOW = 48;
/// Smallest `max_frame_bytes` that repairs are split for.
inline constexpr size_t FEC_MIN_SPLIT_FRAME = 16;
/// Adaptive FEC: below this measured loss (per mille) no repairs (but probes).
inline constexpr uint16_t FEC_ADAPT_OFF_PERMILLE = 20;
/// Adaptive FEC: a side that stopped sending repairs resumes at this loss.
inline constexpr uint16_t FEC_ADAPT_ON_PERMILLE = 30;
/// Adaptive FEC: above this loss one more repair per block (up to FEC_MAX_R).
inline constexpr uint16_t FEC_ADAPT_HIGH_PERMILLE = 150;
/// Adaptive FEC: a side with the extra repair drops it below this loss.
inline constexpr uint16_t FEC_ADAPT_HIGH_EXIT_PERMILLE = 120;
/// Adaptive FEC: at or above this loss repairs stop (except probes).
inline constexpr uint16_t FEC_ADAPT_SATURATED_PERMILLE = 350;
/// Adaptive FEC: a side stopped by saturation resumes below this loss.
inline constexpr uint16_t FEC_ADAPT_SATURATED_EXIT_PERMILLE = 300;
/// Adaptive FEC: probe repair at most once every this many blocks (and
/// FEC_PROBE_INTERVAL_MS) while repairs are off.
inline constexpr uint8_t FEC_PROBE_BLOCKS = 8;
/// Adaptive FEC: smallest time between probe repairs.
inline constexpr uint64_t FEC_PROBE_INTERVAL_MS = 1'000;
/// Adaptive FEC: a probe block of a side with a flush deadline stays open at
/// least this long (or until full).
inline constexpr uint32_t FEC_PROBE_FLUSH_MS = 500;
/// `FecParams::AUTO` on a link without a frame limit or with frames of 53 B
/// and up: source frames per block.
inline constexpr uint8_t FEC_LINK_MAX_K = 16;
/// `FecParams::AUTO`: below this block size the link gets no repairs.
inline constexpr uint8_t FEC_LINK_MIN_K = 4;
/// `FecParams::AUTO`: a partial block closes after this long.
inline constexpr uint32_t FEC_LINK_FLUSH_MS = 100;
/// Source frames (of repaired blocks) seen before the loss estimate counts.
inline constexpr uint32_t FEC_LOSS_MIN_FRAMES = 64;
/// The loss estimate covers about the last this many such frames.
inline constexpr uint32_t FEC_LOSS_MEMORY_FRAMES = 512;
/// The short-term loss estimate covers about the last this many frames and
/// counts from half of it.
inline constexpr uint16_t FEC_LOSS_RECENT_FRAMES = 64;
/// `FecStats::loss_permille` when no loss has been measured yet.
inline constexpr uint16_t FEC_LOSS_UNKNOWN = UINT16_MAX;

/// `FecParams`: per-side FEC parameters. `r == 0` sends no repairs;
/// `k == 0` with `r > 0` is `AUTO`, the link default. The default is `AUTO`.
struct FecParams {
    /// Source frames per block (1..=32); 0 with `r > 0` chooses it for the link.
    uint8_t k = 0;
    /// Repair frames per block (0..=FEC_MAX_R).
    uint8_t r = 1;
    /// Close a partly filled block after this long (ms); 0 = only when full.
    uint32_t flush_ms = 0;
    /// Smallest receive window (frames); 0 = automatic.
    uint8_t window = 0;
    /// Adapt the repairs sent to the measured loss (see `adapt_repairs`).
    bool adaptive = true;

    /// No repairs: the explicit per-side off switch (still decodes).
    static const FecParams OFF;
    /// The RFD900x radio default: k = 2, r = 1, flush after 400 ms, adaptive.
    static const FecParams RADIO;
    /// The default on every side: adaptive repairs chosen per link.
    static const FecParams AUTO;

    /// `FecParams::new` (Rust `new`): `r` repairs after every `k` frames; not adaptive.
    static constexpr FecParams make(uint8_t k, uint8_t r, uint32_t flush_ms) {
        return FecParams{k, r, flush_ms, 0, false};
    }
    /// `with_adaptive`.
    constexpr FecParams with_adaptive(bool on) const {
        FecParams p = *this;
        p.adaptive = on;
        return p;
    }
    /// `with_window`.
    constexpr FecParams with_window(uint8_t w) const {
        FecParams p = *this;
        p.window = w;
        return p;
    }
    /// `is_auto`: `k == 0`, `r > 0`.
    constexpr bool is_auto() const { return k == 0 && r > 0; }
    /// `sends_repairs`: `r > 0` (`AUTO` included).
    constexpr bool sends_repairs() const { return r > 0; }
    /// `validate`: whether this build can send with these parameters.
    constexpr bool validate() const { return k <= FEC_MAX_K && r <= FEC_MAX_R && window <= FEC_MAX_WINDOW; }
    /// `for_link`: the `AUTO` parameters of a link from its `max_frame_bytes`
    /// (0 = no limit) and whether it carries compact bundles (a radio).
    static constexpr FecParams for_link(size_t max_frame_bytes, bool compact_bundle);
    /// `resolve`: `for_link` for `AUTO` (with its `r`, and its `flush_ms` and
    /// `window` when non-zero), else `*this` unchanged.
    constexpr FecParams resolve(size_t max_frame_bytes, bool compact_bundle) const;

    friend constexpr bool operator==(const FecParams&, const FecParams&) = default;
};

inline constexpr FecParams FecParams::OFF{0, 0, 0, 0, false};
inline constexpr FecParams FecParams::RADIO{2, 1, 400, 0, true};
inline constexpr FecParams FecParams::AUTO{0, 1, 0, 0, true};

constexpr FecParams FecParams::for_link(size_t max_frame_bytes, bool compact_bundle) {
    if (compact_bundle) return RADIO;
    size_t k = 0;
    if (max_frame_bytes == 0) {
        k = FEC_LINK_MAX_K;
    } else {
        // Two pieces carry 2 * max_frame - 19 bytes of a body that is 2k tags
        // plus the longest frame and its 2-byte length.
        size_t fit = (max_frame_bytes > 21 ? max_frame_bytes - 21 : 0) / 2;
        k = fit < FEC_LINK_MAX_K ? fit : FEC_LINK_MAX_K;
    }
    if (k < FEC_LINK_MIN_K) return OFF;
    return FecParams{static_cast<uint8_t>(k), 1, FEC_LINK_FLUSH_MS, 0, true};
}

constexpr FecParams FecParams::resolve(size_t max_frame_bytes, bool compact_bundle) const {
    if (!is_auto()) return *this;
    FecParams p = for_link(max_frame_bytes, compact_bundle);
    if (p.sends_repairs()) {
        p.r = r < FEC_MAX_R ? r : FEC_MAX_R;
        if (flush_ms > 0) p.flush_ms = flush_ms;
        if (window > p.window) p.window = window;
    }
    return p;
}

/// `FecStats`: counters of one side's FEC sender and receiver.
struct FecStats {
    /// Frames added to a block (first transmissions only).
    uint32_t protected_frames = 0;
    /// Repair frames (and pieces) sent.
    uint32_t repair_frames_sent = 0;
    /// Bytes of repair frames sent.
    uint32_t repair_bytes_sent = 0;
    /// Repairs per block the sender uses now.
    uint8_t active_repairs = 0;
    /// Repair frames (and pieces) received.
    uint32_t repair_frames_received = 0;
    /// Lost frames rebuilt from repairs.
    uint32_t recovered_frames = 0;
    /// Blocks with more losses than repairs received.
    uint32_t unrecoverable_blocks = 0;
    /// Measured loss of the peer's frames (per mille), or FEC_LOSS_UNKNOWN.
    uint16_t loss_permille = FEC_LOSS_UNKNOWN;

    friend bool operator==(const FecStats&, const FecStats&) = default;
};

/// `adapt_repairs`: the repairs an adaptive sender uses for its next block
/// (`base` configured, `current` used now, `loss` per mille or unknown).
constexpr uint8_t adapt_repairs(uint8_t base, uint8_t current, std::optional<uint16_t> loss) {
    if (!loss) return base;
    if (base == 0) return 0;
    uint16_t off_below = current == 0 ? FEC_ADAPT_ON_PERMILLE : FEC_ADAPT_OFF_PERMILLE;
    uint16_t off_from = current == 0 ? FEC_ADAPT_SATURATED_EXIT_PERMILLE : FEC_ADAPT_SATURATED_PERMILLE;
    if (*loss < off_below || *loss >= off_from) return 0;
    uint16_t high_above = current > base ? FEC_ADAPT_HIGH_EXIT_PERMILLE : FEC_ADAPT_HIGH_PERMILLE;
    if (*loss >= high_above && base < FEC_MAX_R) return static_cast<uint8_t>(base + 1);
    return base;
}

/// `is_repair`: is `bytes` a repair frame or piece?
inline bool is_repair(std::span<const uint8_t> bytes) {
    return !bytes.empty() && (bytes[0] == FEC_REPAIR_MARKER || bytes[0] == FEC_REPAIR_PIECE_MARKER);
}

#if SEDSNET_FEC_RX
/// `frame_crc_ok`: does `frame` end in a CRC32 of its prior bytes?
bool frame_crc_ok(std::span<const uint8_t> frame);

namespace detail {
/// GF(2^8) helpers (crate-private upstream; exposed for the tests). In XOR
/// builds they reduce to row 0: `gf_mul(a, b) = a`, `gf_inv = 1`, `coeff = 1`.
uint8_t gf_mul(uint8_t a, uint8_t b);
uint8_t gf_inv(uint8_t a);
/// Coefficient of source `i` in repair row `j`.
uint8_t coeff(uint8_t j, uint8_t i);
}  // namespace detail
#endif

#if SEDSNET_FEATURE_FEC
/// `FecEncoder`: sender half, accumulates parity as frames leave.
class FecEncoder {
public:
    /// `FecEncoder::new` (Rust `new`): `params` clamped to this build's limits.
    explicit FecEncoder(FecParams params);
    static FecEncoder make(FecParams params) { return FecEncoder(params); }

    /// The parameters in use.
    FecParams params() const { return params_; }
    /// Frames in the open block.
    uint8_t pending() const { return count_; }
    /// Repairs per block from the next block on (clamped to FEC_MAX_R).
    void set_active_repairs(uint8_t r) { active_r_ = r < FEC_MAX_R ? r : FEC_MAX_R; }
    /// Repairs per block the next block uses.
    uint8_t active_repairs() const { return active_r_; }
    /// Whether an adaptive encoder with repairs off would send a probe
    /// repair with a block opened at `now_ms`.
    bool probe_due(uint64_t now_ms) const;
    /// Send no repairs (and no probes) from the next block on, while `muted`.
    void set_muted(bool muted) { muted_ = muted; }
    /// Sender counters (the receive fields are zero).
    FecStats stats() const {
        FecStats s = stats_;
        s.active_repairs = active_r_;
        return s;
    }
    /// Add a frame just sent; `true` when the block is full and its repairs
    /// should be sent now.
    bool protect(std::span<const uint8_t> frame, uint64_t now_ms);
    /// Whether the open block has repairs that wait for its flush deadline.
    bool awaits_flush() const { return count_ > 0 && block_r_ > 0 && params_.flush_ms > 0; }
    /// Is a partly filled block past its flush deadline?
    bool due(uint64_t now_ms) const;

    /// Close the open block and hand each repair frame to `send`, which
    /// returns `Result<void>`; the first error stops the block's remaining
    /// frames and is returned (the block still closes).
    template <class F>
    Result<void> emit_repairs(F&& send) {
        return emit_repairs_split(0, std::forward<F>(send));
    }
    /// Like `emit_repairs`, splitting each repair longer than `max_frame`
    /// bytes into 0x69 pieces (0 = never split; below FEC_MIN_SPLIT_FRAME
    /// repairs stay whole).
    template <class F>
    Result<void> emit_repairs_split(size_t max_frame, F&& send) {
        auto trampoline = [](void* ctx, std::span<const uint8_t> frame) -> Result<void> {
            return (*static_cast<std::remove_reference_t<F>*>(ctx))(frame);
        };
        return emit_repairs_split_impl(max_frame, trampoline, static_cast<void*>(&send));
    }

private:
    using SendFn = Result<void> (*)(void*, std::span<const uint8_t>);
    Result<void> emit_repairs_split_impl(size_t max_frame, SendFn send, void* ctx);

    FecParams params_;
    uint8_t active_r_ = 0;
    uint8_t block_r_ = 0;
    uint8_t block_ = 0;
    uint8_t count_ = 0;
    uint64_t opened_ms_ = 0;
    /// Blocks closed since the last block with repairs (saturating).
    uint8_t since_probe_ = 0;
    /// When the last block with repairs opened (or the first frame came).
    std::optional<uint64_t> probe_ms_;
    /// Send no repairs and no probes from the next block on.
    bool muted_ = false;
    std::vector<uint8_t> tags_;
    std::vector<std::vector<uint8_t>> acc_;
    FecStats stats_;
};
#endif

#if SEDSNET_FEC_RX
/// `FecDecoder`: receiver half, keeps recent frames and the open block's repairs.
class FecDecoder {
public:
    /// `FecDecoder::new` (Rust `new`): keeps at least `window` recent frames
    /// (0 = FEC_DEFAULT_WINDOW until the first repair sizes it to `k + 4`).
    explicit FecDecoder(uint8_t window);
    static FecDecoder make(uint8_t window) { return FecDecoder(window); }

    /// Frames kept for recovery now.
    size_t window() const { return window_; }
    /// Lost frames rebuilt so far.
    uint32_t recovered() const { return stats_.recovered_frames; }
    /// Blocks with more losses than repairs.
    uint32_t unrecoverable() const { return stats_.unrecoverable_blocks; }
    /// Measured loss (per mille) over about the last FEC_LOSS_MEMORY_FRAMES
    /// frames of repaired blocks, once FEC_LOSS_MIN_FRAMES were seen.
    std::optional<uint16_t> loss_permille() const;
    /// Measured loss (per mille) over about the last FEC_LOSS_RECENT_FRAMES
    /// frames of repaired blocks, once half as many were seen.
    std::optional<uint16_t> recent_loss_permille() const;
    /// Receiver counters (the send fields are zero).
    FecStats stats() const {
        FecStats s = stats_;
        s.loss_permille = loss_permille().value_or(FEC_LOSS_UNKNOWN);
        return s;
    }
    /// Record a received source frame (not one whose CRC failed).
    void accept_source(std::span<const uint8_t> frame);
    /// Process a repair frame or piece; each rebuilt frame (CRC-checked)
    /// goes to `out(std::span<const uint8_t>)`. Other bytes are ignored.
    template <class F>
    void accept_repair(std::span<const uint8_t> bytes, F&& out) {
        auto trampoline = [](void* ctx, std::span<const uint8_t> frame) {
            (*static_cast<std::remove_reference_t<F>*>(ctx))(frame);
        };
        accept_repair_impl(bytes, trampoline, static_cast<void*>(&out));
    }

private:
    using OutFn = void (*)(void*, std::span<const uint8_t>);
    struct Repair {
        uint8_t row = 0;
        std::vector<uint8_t> parity;
    };
    /// Reassembly of one split repair (pieces arrive in order).
    struct Pieces {
        uint8_t head[3] = {0, 0, 0};
        size_t total = 0;
        std::vector<uint8_t> body;
    };

    void accept_repair_impl(std::span<const uint8_t> bytes, OutFn out, void* ctx);
    const std::vector<uint8_t>* find(uint8_t tag0, uint8_t tag1) const;
    void repair(const uint8_t head[3], std::span<const uint8_t> body, OutFn out, void* ctx);
    void note_unrecoverable();

    size_t min_window_ = 0;
    size_t window_ = 0;
    /// Largest block seen (a flushed partial block is smaller).
    uint8_t max_k_ = 0;
    /// Oldest first.
    std::vector<std::vector<uint8_t>> recent_;
    /// Block key (block, k, first tag) of `repairs_` and of the loss sample.
    uint32_t block_key_ = UINT32_MAX;
    std::vector<uint8_t> block_tags_;
    /// The open block could be seen whole: it counts as a loss sample.
    bool block_sampled_ = false;
    std::vector<Repair> repairs_;
    std::optional<Pieces> pieces_;
    /// Loss estimate (both halve at FEC_LOSS_MEMORY_FRAMES).
    uint32_t lost_ = 0;
    uint32_t expected_ = 0;
    /// Frames recorded since this decoder started (saturating).
    uint8_t recorded_ = 0;
    /// Short-term loss estimate (halves at FEC_LOSS_RECENT_FRAMES).
    uint16_t recent_lost_ = 0;
    uint16_t recent_expected_ = 0;
    FecStats stats_;
};
#endif

}  // namespace sedsnet::fec
