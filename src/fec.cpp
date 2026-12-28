// Port of src/fec.rs: packet FEC encoder and decoder (see fec.hpp).
#include "fec.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#include "crc32.hpp"
#include "macros.hpp"

namespace sedsnet::fec {

#if SEDSNET_FEC_RX
namespace {

constexpr size_t TAG_BYTES = 2;
constexpr size_t LEN_BYTES = 2;
constexpr size_t HEAD_BYTES = 4;
constexpr size_t CRC_BYTES = 4;

// ---------------------------------------------------------------- GF(2^8)

#if !SEDSNET_FEC_XOR
struct GfTables {
    std::array<uint8_t, 512> exp{};
    std::array<uint8_t, 256> log{};
};

constexpr GfTables gf_tables() {
    GfTables t;
    uint16_t x = 1;
    size_t i = 0;
    while (i < 255) {
        t.exp[i] = static_cast<uint8_t>(x);
        t.log[x] = static_cast<uint8_t>(i);
        x = static_cast<uint16_t>(x << 1);
        if (x & 0x100) x ^= 0x11D;
        i += 1;
    }
    while (i < 512) {
        t.exp[i] = t.exp[i - 255];
        i += 1;
    }
    return t;
}

constexpr GfTables GF = gf_tables();

inline uint8_t gf_mul_impl(uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) return 0;
    return GF.exp[static_cast<size_t>(GF.log[a]) + GF.log[b]];
}
inline uint8_t gf_inv_impl(uint8_t a) { return GF.exp[255 - static_cast<size_t>(GF.log[a])]; }
/// Cauchy `1/(x_j + y_i)` with `x_j = 255 - j`, `y_i = i`, columns scaled so
/// row 0 is all ones.
inline uint8_t coeff_impl(uint8_t j, uint8_t i) {
    if (j == 0) return 1;
    uint8_t c = gf_inv_impl(static_cast<uint8_t>((255 - j) ^ i));
    uint8_t c0 = gf_inv_impl(static_cast<uint8_t>(255 ^ i));
    return gf_mul_impl(c, gf_inv_impl(c0));
}
#else
// XOR-only build: only row 0 (all ones) is used.
inline uint8_t gf_mul_impl(uint8_t a, uint8_t) { return a; }
inline uint8_t gf_inv_impl(uint8_t) { return 1; }
inline uint8_t coeff_impl(uint8_t, uint8_t) { return 1; }
#endif

/// `acc[..] ^= c * src[..]` over the common length.
void mul_add(std::span<uint8_t> acc, std::span<const uint8_t> src, uint8_t c) {
    size_t n = std::min(acc.size(), src.size());
#if !SEDSNET_FEC_XOR
    if (c != 1) {
        size_t lc = GF.log[c];
        for (size_t k = 0; k < n; ++k) {
            if (src[k] != 0) acc[k] ^= GF.exp[lc + GF.log[src[k]]];
        }
        return;
    }
#else
    (void)c;
#endif
    for (size_t k = 0; k < n; ++k) acc[k] ^= src[k];
}

/// `buf[..] = c * buf[..]`.
void scale(std::span<uint8_t> buf, uint8_t c) {
    if (c != 1) {
        for (uint8_t& b : buf) b = gf_mul_impl(b, c);
    }
}

std::array<uint8_t, 2> tag_of(std::span<const uint8_t> frame) {
    size_t n = frame.size();
    if (n >= TAG_BYTES) return {frame[n - 2], frame[n - 1]};
    return {0, 0};
}

std::optional<size_t> get_uleb(std::span<const uint8_t> buf, size_t& off) {
    size_t v = 0;
    uint32_t shift = 0;
    for (;;) {
        if (off >= buf.size()) return std::nullopt;
        uint8_t b = buf[off];
        off += 1;
        // `checked_shl`: only a shift of the type's width or more fails.
        if (shift >= sizeof(size_t) * 8) return std::nullopt;
        v |= static_cast<size_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return v;
        shift += 7;
        if (shift > 21) return std::nullopt;
    }
}

}  // namespace

bool frame_crc_ok(std::span<const uint8_t> frame) {
    if (frame.size() <= CRC_BYTES) return false;
    size_t n = frame.size() - CRC_BYTES;
    uint8_t crc[4];
    write_le<uint32_t>(crc32::crc32(frame.first(n)), crc);
    return std::memcmp(crc, frame.data() + n, 4) == 0;
}

namespace detail {
uint8_t gf_mul(uint8_t a, uint8_t b) { return gf_mul_impl(a, b); }
uint8_t gf_inv(uint8_t a) { return gf_inv_impl(a); }
uint8_t coeff(uint8_t j, uint8_t i) { return coeff_impl(j, i); }
}  // namespace detail
#endif  // SEDSNET_FEC_RX

// ---------------------------------------------------------------- encoder

#if SEDSNET_FEATURE_FEC
namespace {

void put_uleb(std::vector<uint8_t>& out, size_t v) {
    for (;;) {
        uint8_t b = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        if (v == 0) {
            out.push_back(b);
            return;
        }
        out.push_back(static_cast<uint8_t>(b | 0x80));
    }
}

void seal(std::vector<uint8_t>& frame) { push_le<uint32_t>(frame, crc32::crc32(frame)); }

}  // namespace

FecEncoder::FecEncoder(FecParams params) {
    params.k = std::min(params.k, FEC_MAX_K);
    params.r = std::min(params.r, FEC_MAX_R);
    params_ = params;
    active_r_ = params.r;
}

bool FecEncoder::probe_due(uint64_t now_ms) const {
    return params_.adaptive && since_probe_ >= FEC_PROBE_BLOCKS &&
           (!probe_ms_ || (now_ms > *probe_ms_ ? now_ms - *probe_ms_ : 0) >= FEC_PROBE_INTERVAL_MS);
}

bool FecEncoder::protect(std::span<const uint8_t> frame, uint64_t now_ms) {
    if (!params_.sends_repairs() || frame.size() > UINT16_MAX || is_repair(frame)) return false;
    if (count_ == 0) {
        opened_ms_ = now_ms;
        if (!probe_ms_) probe_ms_ = now_ms;
        // An adaptive sender with repairs off still probes.
        if (muted_) {
            block_r_ = 0;
        } else if (active_r_ == 0) {
            block_r_ = probe_due(now_ms) ? 1 : 0;
        } else {
            block_r_ = active_r_;
        }
        if (block_r_ > 0) {
            since_probe_ = 0;
            probe_ms_ = now_ms;
        }
        if (acc_.size() != block_r_) acc_.resize(block_r_);
    }
    stats_.protected_frames += 1;  // wrapping (u32)
    if (block_r_ > 0) {
        size_t sym = LEN_BYTES + frame.size();
        uint8_t len[2];
        write_le<uint16_t>(static_cast<uint16_t>(frame.size()), len);
        uint8_t i = count_;
        for (size_t j = 0; j < acc_.size(); ++j) {
            std::vector<uint8_t>& acc = acc_[j];
            if (acc.size() < sym) acc.resize(sym, 0);
            uint8_t c = coeff_impl(static_cast<uint8_t>(j), i);
            mul_add(std::span<uint8_t>(acc).first(LEN_BYTES), std::span<const uint8_t>(len, 2), c);
            mul_add(std::span<uint8_t>(acc).subspan(LEN_BYTES), frame, c);
        }
        auto tag = tag_of(frame);
        tags_.insert(tags_.end(), tag.begin(), tag.end());
    }
    count_ += 1;
    return count_ >= params_.k;
}

bool FecEncoder::due(uint64_t now_ms) const {
    uint32_t flush = params_.flush_ms;
    if (active_r_ == 0 && block_r_ > 0) flush = std::max(flush, FEC_PROBE_FLUSH_MS);
    return count_ > 0 && params_.flush_ms > 0 && (now_ms > opened_ms_ ? now_ms - opened_ms_ : 0) >= flush;
}

Result<void> FecEncoder::emit_repairs_split_impl(size_t max_frame, SendFn send, void* ctx) {
    if (count_ == 0) return Ok();
    uint8_t r = block_r_;
    Result<void> result = Ok();
    std::vector<uint8_t> frame;
    for (size_t j = 0; j < acc_.size(); ++j) {
        std::vector<uint8_t>& acc = acc_[j];
        const uint8_t head[3] = {block_, count_, static_cast<uint8_t>((r << 4) | j)};
        size_t body_len = tags_.size() + acc.size();
        size_t whole = HEAD_BYTES + body_len + CRC_BYTES;
        size_t off = 0;
        while (result.is_ok() && (off < body_len || off == 0)) {
            frame.clear();
            bool split = max_frame >= FEC_MIN_SPLIT_FRAME && whole > max_frame;
            frame.push_back(split ? FEC_REPAIR_PIECE_MARKER : FEC_REPAIR_MARKER);
            frame.insert(frame.end(), head, head + 3);
            size_t end = body_len;
            if (split) {
                put_uleb(frame, off);
                if (off == 0) put_uleb(frame, body_len);
                end = std::min(off + max_frame - frame.size() - CRC_BYTES, body_len);
            }
            size_t tags_len = tags_.size();
            if (off < tags_len) {
                frame.insert(frame.end(), tags_.begin() + static_cast<std::ptrdiff_t>(off),
                             tags_.begin() + static_cast<std::ptrdiff_t>(std::min(end, tags_len)));
            }
            if (end > tags_len) {
                size_t from = std::max(off, tags_len) - tags_len;
                frame.insert(frame.end(), acc.begin() + static_cast<std::ptrdiff_t>(from),
                             acc.begin() + static_cast<std::ptrdiff_t>(end - tags_len));
            }
            seal(frame);
            stats_.repair_frames_sent += 1;
            stats_.repair_bytes_sent += static_cast<uint32_t>(frame.size());
            result = send(ctx, frame);
            off = std::max<size_t>(end, 1);
        }
        acc.clear();
    }
    tags_.clear();
    count_ = 0;
    block_ = static_cast<uint8_t>(block_ + 1);
    if (since_probe_ < UINT8_MAX) since_probe_ += 1;
    return result;
}
#endif  // SEDSNET_FEATURE_FEC

// ---------------------------------------------------------------- decoder

#if SEDSNET_FEC_RX
FecDecoder::FecDecoder(uint8_t window) {
    min_window_ = std::min(window, FEC_MAX_WINDOW);
    window_ = min_window_ == 0 ? FEC_DEFAULT_WINDOW : min_window_;
}

std::optional<uint16_t> FecDecoder::loss_permille() const {
    if (expected_ < FEC_LOSS_MIN_FRAMES) return std::nullopt;
    uint32_t scaled = lost_ > UINT32_MAX / 1000 ? UINT32_MAX : lost_ * 1000;
    return static_cast<uint16_t>(std::min<uint32_t>(scaled / expected_, 1000));
}

std::optional<uint16_t> FecDecoder::recent_loss_permille() const {
    if (recent_expected_ < FEC_LOSS_RECENT_FRAMES / 2) return std::nullopt;
    return static_cast<uint16_t>(
        std::min<uint32_t>(static_cast<uint32_t>(recent_lost_) * 1000 / recent_expected_, 1000));
}

void FecDecoder::accept_source(std::span<const uint8_t> frame) {
    // A rebuilt frame re-enters RX after it was recorded: keep one copy.
    if (frame.size() <= TAG_BYTES || is_repair(frame)) return;
    if (!recent_.empty() && std::equal(recent_.back().begin(), recent_.back().end(), frame.begin(), frame.end())) {
        return;
    }
    if (recorded_ < UINT8_MAX) recorded_ += 1;
    if (recent_.size() < window_) {
        recent_.emplace_back(frame.begin(), frame.end());
    } else {
        std::vector<uint8_t> slot = std::move(recent_.front());
        recent_.erase(recent_.begin());
        slot.assign(frame.begin(), frame.end());
        recent_.push_back(std::move(slot));
    }
}

const std::vector<uint8_t>* FecDecoder::find(uint8_t tag0, uint8_t tag1) const {
    // Newest first: the most recent frame with the tag.
    for (auto it = recent_.rbegin(); it != recent_.rend(); ++it) {
        auto t = tag_of(*it);
        if (t[0] == tag0 && t[1] == tag1) return &*it;
    }
    return nullptr;
}

void FecDecoder::accept_repair_impl(std::span<const uint8_t> bytes, OutFn out, void* ctx) {
    if (!is_repair(bytes) || bytes.size() < HEAD_BYTES + CRC_BYTES || !frame_crc_ok(bytes)) return;
    stats_.repair_frames_received += 1;
    const uint8_t head[3] = {bytes[1], bytes[2], bytes[3]};
    size_t end = bytes.size() - CRC_BYTES;
    if (bytes[0] == FEC_REPAIR_MARKER) {
        pieces_.reset();
        repair(head, bytes.subspan(HEAD_BYTES, end - HEAD_BYTES), out, ctx);
        return;
    }
    size_t off = HEAD_BYTES;
    std::optional<size_t> at = get_uleb(bytes, off);
    if (!at) return;
    if (*at == 0) {
        std::optional<size_t> total = get_uleb(bytes, off);
        if (!total) return;
        Pieces p;
        std::memcpy(p.head, head, 3);
        p.total = *total;
        p.body.reserve(*total);
        pieces_ = std::move(p);
    }
    if (!pieces_) return;
    Pieces& p = *pieces_;
    bool same_head = std::memcmp(p.head, head, 3) == 0;
    if (!same_head || *at != p.body.size() || off > end || *at + (end - off) > p.total) {
        // A piece went missing (or belongs to another repair).
        if (*at > p.body.size() || !same_head) pieces_.reset();
        return;
    }
    p.body.insert(p.body.end(), bytes.begin() + static_cast<std::ptrdiff_t>(off),
                  bytes.begin() + static_cast<std::ptrdiff_t>(end));
    if (p.body.size() == p.total) {
        Pieces done = std::move(*pieces_);
        pieces_.reset();
        repair(done.head, done.body, out, ctx);
    }
}

void FecDecoder::repair(const uint8_t head[3], std::span<const uint8_t> body, OutFn out, void* ctx) {
    const uint8_t block = head[0];
    const uint8_t k = head[1];
    const uint8_t rj = head[2];
    const uint8_t r = rj >> 4;
    const uint8_t row = rj & 0x0F;
    const size_t tags_end = static_cast<size_t>(k) * TAG_BYTES;
    if (k == 0 || k > FEC_MAX_K || row >= r || r > FEC_WIRE_MAX_R || tags_end + LEN_BYTES > body.size()) return;
    // The window the block's frames arrived in.
    const size_t held = window_;
    max_k_ = std::max(max_k_, k);
    size_t window = std::min(std::max(static_cast<size_t>(max_k_) + 4, min_window_), static_cast<size_t>(FEC_MAX_WINDOW));
    if (window != window_) {
        window_ = window;
        size_t excess = recent_.size() > window ? recent_.size() - window : 0;
        recent_.erase(recent_.begin(), recent_.begin() + static_cast<std::ptrdiff_t>(excess));
    }
    std::span<const uint8_t> tags = body.first(tags_end);
    std::span<const uint8_t> parity = body.subspan(tags_end);
    auto tag_find = [&](uint8_t i) { return find(tags[2 * i], tags[2 * i + 1]); };
    // Missing sources of this block (more than FEC_MAX_R cannot be rebuilt).
    std::array<uint8_t, FEC_MAX_R> missing{};
    size_t m = 0;
    uint32_t lost = 0;
    for (uint8_t i = 0; i < k; ++i) {
        if (!tag_find(i)) {
            if (m < missing.size()) missing[m] = i;
            m += 1;
            lost += 1;
        }
    }
    uint32_t key = static_cast<uint32_t>(block) | (static_cast<uint32_t>(k) << 8) |
                   (static_cast<uint32_t>(tags[0]) << 16) | (static_cast<uint32_t>(tags[1]) << 24);
    bool last_row = row + 1 == r;
    if (key != block_key_ || !std::equal(block_tags_.begin(), block_tags_.end(), tags.begin(), tags.end())) {
        // The first repair of a block: one loss sample, unless the block may
        // have started before this decoder recorded frames or is longer than
        // the window its frames arrived in.
        block_key_ = key;
        block_tags_.assign(tags.begin(), tags.end());
        repairs_.clear();
        block_sampled_ = recorded_ >= k && static_cast<size_t>(k) <= held;
        if (block_sampled_) {
            lost_ += lost;
            expected_ += k;
            if (expected_ >= FEC_LOSS_MEMORY_FRAMES) {
                lost_ /= 2;
                expected_ /= 2;
            }
            recent_lost_ = static_cast<uint16_t>(recent_lost_ + static_cast<uint16_t>(lost));
            recent_expected_ = static_cast<uint16_t>(recent_expected_ + k);
            if (recent_expected_ >= FEC_LOSS_RECENT_FRAMES) {
                recent_lost_ /= 2;
                recent_expected_ /= 2;
            }
        }
    }
    if (m == 0) {
        repairs_.clear();
        return;
    }
    bool have_row = std::any_of(repairs_.begin(), repairs_.end(), [&](const Repair& p) { return p.row == row; });
    if (m > missing.size() || row >= FEC_MAX_R || have_row) {
        if (last_row && m > 0) note_unrecoverable();
        return;
    }
    repairs_.push_back(Repair{row, std::vector<uint8_t>(parity.begin(), parity.end())});
    if (repairs_.size() < m) {
        if (last_row) note_unrecoverable();
        return;
    }
    std::span<const uint8_t> missing_set(missing.data(), m);
    std::vector<Repair> repairs = std::move(repairs_);
    repairs_.clear();
    std::span<Repair> rows(repairs.data(), m);
    // Residuals: parity minus the received sources' contributions.
    std::array<std::array<uint8_t, FEC_MAX_R>, FEC_MAX_R> a{};
    for (size_t t = 0; t < rows.size(); ++t) {
        Repair& p = rows[t];
        for (uint8_t i = 0; i < k; ++i) {
            if (std::find(missing_set.begin(), missing_set.end(), i) != missing_set.end()) continue;
            const std::vector<uint8_t>* src = tag_find(i);
            if (!src) return;
            if (LEN_BYTES + src->size() > p.parity.size()) {
                note_unrecoverable();
                return;
            }
            uint8_t c = coeff_impl(p.row, i);
            uint8_t len[2];
            write_le<uint16_t>(static_cast<uint16_t>(src->size()), len);
            mul_add(std::span<uint8_t>(p.parity).first(LEN_BYTES), std::span<const uint8_t>(len, 2), c);
            mul_add(std::span<uint8_t>(p.parity).subspan(LEN_BYTES), *src, c);
        }
        for (size_t u = 0; u < missing_set.size(); ++u) a[t][u] = coeff_impl(p.row, missing_set[u]);
    }
    // Solve A x = residual in place (Gauss-Jordan over GF(2^8)).
    for (size_t col = 0; col < m; ++col) {
        size_t piv = col;
        while (piv < m && a[piv][col] == 0) ++piv;
        if (piv == m) return;
        std::swap(a[col], a[piv]);
        std::swap(rows[col], rows[piv]);
        uint8_t inv = gf_inv_impl(a[col][col]);
        for (uint8_t& v : a[col]) v = gf_mul_impl(v, inv);
        scale(rows[col].parity, inv);
        for (size_t t = 0; t < m; ++t) {
            uint8_t f = a[t][col];
            if (t == col || f == 0) continue;
            const auto pivot = a[col];
            for (size_t x = 0; x < FEC_MAX_R; ++x) a[t][x] ^= gf_mul_impl(f, pivot[x]);
            mul_add(rows[t].parity, rows[col].parity, f);
        }
    }
    bool bad = false;
    for (const Repair& p : rows) {
        const std::vector<uint8_t>& sym = p.parity;
        size_t len = static_cast<size_t>(sym[0]) | (static_cast<size_t>(sym[1]) << 8);
        std::span<const uint8_t> frame;
        if (LEN_BYTES + len <= sym.size()) frame = std::span<const uint8_t>(sym).subspan(LEN_BYTES, len);
        if (frame_crc_ok(frame)) {
            stats_.recovered_frames += 1;
            accept_source(frame);
            out(ctx, frame);
        } else {
            bad = true;
        }
    }
    if (bad) note_unrecoverable();
}

void FecDecoder::note_unrecoverable() {
    if (!block_sampled_) return;
    stats_.unrecoverable_blocks += 1;
}
#endif  // SEDSNET_FEC_RX

}  // namespace sedsnet::fec
