// Port of src/wire_bundle/batch.rs.
#include "wire_bundle/batch.hpp"

#if SEDSNET_FEATURE_BATCH_DELTA

#include <algorithm>
#include <cstring>

#include "side_transport/template.hpp"
#include "wire_bundle/lz_lite.hpp"
#include "wire_format.hpp"
#if SEDSNET_FEATURE_BATCH_ZSTD
#include "zstd_codec.hpp"
#endif

namespace sedsnet::wire_bundle::batch {

using side_transport::crc32_bytes;

namespace {

constexpr uint8_t D_TS_STEP = 0x01;
constexpr uint8_t D_ORIGIN_NEXT = 0x02;
constexpr uint8_t D_REL_NEXT = 0x04;
constexpr uint8_t D_PAYLOAD = 0x30;
constexpr uint8_t D_ORIGIN_DELTA = 0x40;
constexpr uint8_t D_FLAGS = 0x80;
constexpr uint8_t P_RAW = 0x00;
constexpr uint8_t P_SAME = 0x10;
constexpr uint8_t P_XOR = 0x20;

/// Upstream `size_of::<Group>()` (five `Vec`s, two `usize`, a `u64`, a `u32`
/// and a `bool`): 152 bytes on aarch64-apple-darwin, 88 on
/// thumbv7em-none-eabihf and arm-linux-androideabi with `batch-delta`
/// (measured with rustc 1.99.1 on upstream 6b8f12a). Used for
/// `heap_bytes`, so memory budgets match a Rust node.
constexpr size_t RUST_GROUP_BYTES = sizeof(void*) == 8 ? 152 : 88;

bool span_eq(std::span<const uint8_t> a, std::span<const uint8_t> b) { return std::ranges::equal(a, b); }

void put_byte(std::vector<uint8_t>& out, uint8_t b) { put(out, std::span<const uint8_t>(&b, 1)); }

void put_le16(std::vector<uint8_t>& out, uint16_t v) {
    uint8_t le[2] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8)};
    put(out, le);
}

void put_le32(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t le[4] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16),
                     static_cast<uint8_t>(v >> 24)};
    put(out, le);
}

/// `same_stream`: the frame fields that make a stream.
bool same_stream(const Fields& a, const Fields& b) {
    return (a.flags & F_STATIC) == (b.flags & F_STATIC) && a.ty == b.ty && a.src == b.src &&
           span_eq(a.rest, b.rest) && a.origin_field == b.origin_field;
}

std::pair<uint16_t, uint16_t> next_origin(std::pair<uint16_t, uint16_t> o) {
    if (o.first == 0) return o;
    uint16_t s = static_cast<uint16_t>(o.second + 1);
    return {o.first, s == 0 ? uint16_t{1} : s};
}

/// `next_rel`: the reliable header after `prev` (same flags and ACK, the
/// sequence plus one).
bool next_rel(std::span<const uint8_t> prev, std::vector<uint8_t>& out) {
    out.clear();
    Reader r{prev, 0};
    auto wire = r.byte();
    if (!wire) return false;
    put_byte(out, *wire);
    if ((*wire & 0x04) != 0) {
        auto seq = r.uleb();
        if (!seq || *seq == UINT64_MAX) return false;
        put_uleb(out, *seq + 1);
    }
    if ((*wire & 0x08) != 0) {
        auto ack = r.uleb();
        if (!ack) return false;
        put_uleb(out, *ack);
    }
    return r.off == prev.size();
}

/// `fields_of`: parse a canonical frame already known to be valid.
std::optional<Fields> fields_of(std::span<const uint8_t> frame) {
    if (frame.size() < 4) return std::nullopt;
    Fields f;
    if (!read_fields(frame.first(frame.size() - 4), false, true, false, f)) return std::nullopt;
    return f;
}

size_t div_ceil8(size_t n) { return n / 8 + (n % 8 != 0 ? 1 : 0); }

/// `write_item`: item `c` relative to the previous frame `p` of its stream.
void write_item(const Fields& c, const Fields& p, uint64_t& step, std::vector<uint8_t>& out) {
    uint8_t d = 0;
    uint64_t delta = c.ts - p.ts;
    if (delta == step) d |= D_TS_STEP;
    step = delta;
    if (c.origin_field && c.origin == next_origin(p.origin)) {
        d |= D_ORIGIN_NEXT;
    } else if (c.origin_field && c.origin.first != 0 && c.origin.first == p.origin.first) {
        // One origin counter per router across every type.
        d |= D_ORIGIN_DELTA;
    }
    std::vector<uint8_t> rel;
    if ((c.flags & F_RELIABLE) != 0 && next_rel(p.rel, rel) && span_eq(rel, c.rel)) d |= D_REL_NEXT;
    auto pc = c.payload;
    auto pp = p.payload;
    uint8_t mode;
    if (span_eq(pc, pp)) {
        mode = P_SAME;
    } else if (pc.size() == pp.size()) {
        size_t changed = 0;
        for (size_t i = 0; i < pc.size(); ++i)
            if (pc[i] != pp[i]) changed += 1;
        mode = div_ceil8(pc.size()) + changed < wire_format::uleb128_size(pc.size()) + pc.size() ? P_XOR : P_RAW;
    } else {
        mode = P_RAW;
    }
    d |= mode;
    if (c.flags != p.flags) d |= D_FLAGS;
    put_byte(out, d);
    if ((d & D_FLAGS) != 0) put_byte(out, c.flags);
    if ((d & D_TS_STEP) == 0) put_uleb(out, zigzag(delta));
    if ((c.flags & F_SIZED) != 0) put_uleb(out, uint64_t(c.size));
    if ((c.flags & F_NONCE) != 0) put_uleb(out, uint64_t(zigzag32(uint32_t(c.nonce) - uint32_t(p.nonce))));
    if ((c.flags & F_RELIABLE) != 0 && (d & D_REL_NEXT) == 0) put(out, c.rel);
    if ((d & D_ORIGIN_DELTA) != 0) {
        int16_t gap = static_cast<int16_t>(static_cast<uint16_t>(c.origin.second - p.origin.second - 1));
        put_uleb(out, uint64_t(zigzag32(static_cast<uint32_t>(static_cast<int32_t>(gap)))));
    } else if (c.origin_field && (d & D_ORIGIN_NEXT) == 0) {
        put_le16(out, c.origin.first);
        if (c.origin.first != 0) put_le16(out, c.origin.second);
    }
    if (mode == P_RAW) {
        put_uleb(out, uint64_t(pc.size()));
        put(out, pc);
    } else if (mode == P_XOR) {
        size_t at = out.size();
        out.resize(at + div_ceil8(pc.size()), 0);
        for (size_t i = 0; i < pc.size(); ++i)
            if (pc[i] != pp[i]) out[at + i / 8] |= static_cast<uint8_t>(1u << (i % 8));
        for (size_t i = 0; i < pc.size(); ++i)
            if (pc[i] != pp[i]) put_byte(out, static_cast<uint8_t>(pc[i] ^ pp[i]));
    }
}

using Visitor = DynFnMut<Result<void>(std::span<const uint8_t>)>;

/// `walk_items`: decode one group's items after its head, handing each
/// rebuilt canonical frame to `emit`.
template <class Emit>
bool walk_items(Reader& r, const Fields& head, size_t n, bool rebuild, std::vector<uint8_t>& canonical,
                size_t& payload_total, Emit&& emit) {
    uint8_t flags = head.flags;
    uint64_t ts = head.ts;
    uint64_t step = 0;
    uint16_t nonce = head.nonce;
    std::vector<uint8_t> rel(head.rel.begin(), head.rel.end());
    auto origin = head.origin;
    std::vector<uint8_t> payload(head.payload.begin(), head.payload.end());
    std::vector<uint8_t> scratch;
    for (size_t item = 0; item < n; ++item) {
        auto d_opt = r.byte();
        if (!d_opt) return false;
        uint8_t d = *d_opt;
        if ((d & (D_ORIGIN_NEXT | D_ORIGIN_DELTA)) == (D_ORIGIN_NEXT | D_ORIGIN_DELTA)) return false;
        if ((d & D_FLAGS) != 0) {
            auto f = r.byte();
            if (!f) return false;
            flags = *f;
            // Same static header; never sealed; a contract that declares a
            // reliable header keeps it.
            if ((flags & F_STATIC) != (head.flags & F_STATIC) || (flags & F_E2E) != 0 ||
                ((flags & F_RELIABLE) == 0 && contract_declares_reliable(head.rest, flags)))
                return false;
        }
        uint64_t delta;
        if ((d & D_TS_STEP) != 0) {
            delta = step;
        } else {
            auto v = r.uleb();
            if (!v) return false;
            delta = unzigzag(*v);
        }
        step = delta;
        ts += delta;
        std::optional<uint32_t> size;
        if ((flags & F_SIZED) != 0) {
            size = r.u32();
            if (!size) return false;
        }
        if ((flags & F_NONCE) != 0) {
            auto v = r.u32();
            if (!v) return false;
            uint32_t sum = uint32_t(nonce) + unzigzag32(*v);
            if (sum > UINT16_MAX) return false;
            nonce = static_cast<uint16_t>(sum);
        } else {
            nonce = 0;
        }
        if ((flags & F_RELIABLE) != 0) {
            if ((d & D_REL_NEXT) != 0) {
                if (!next_rel(rel, scratch)) return false;
                std::swap(rel, scratch);
            } else {
                auto raw = r.reliable(flags);
                if (!raw) return false;
                rel.assign(raw->begin(), raw->end());
            }
        } else if ((d & D_REL_NEXT) != 0) {
            return false;
        } else {
            rel.clear();
        }
        if (head.origin_field) {
            if ((d & D_ORIGIN_NEXT) != 0) {
                origin = next_origin(origin);
            } else if ((d & D_ORIGIN_DELTA) != 0) {
                if (origin.first == 0) return false;
                auto gap = r.u32();
                if (!gap) return false;
                uint16_t seq = static_cast<uint16_t>(uint32_t(origin.second) + 1 + unzigzag32(*gap));
                if (seq == 0) return false;
                origin.second = seq;
            } else {
                auto e = r.take(2);
                if (!e) return false;
                uint16_t epoch = static_cast<uint16_t>((*e)[0] | ((*e)[1] << 8));
                uint16_t seq = 0;
                if (epoch != 0) {
                    auto q = r.take(2);
                    if (!q) return false;
                    seq = static_cast<uint16_t>((*q)[0] | ((*q)[1] << 8));
                }
                if (epoch != 0 && seq == 0) return false;
                origin = {epoch, seq};
            }
        } else if ((d & (D_ORIGIN_NEXT | D_ORIGIN_DELTA)) != 0) {
            return false;
        }
        switch (d & D_PAYLOAD) {
            case P_RAW: {
                auto len = r.len();
                if (!len) return false;
                auto bytes = r.take(*len);
                if (!bytes) return false;
                payload.assign(bytes->begin(), bytes->end());
                break;
            }
            case P_SAME:
                break;
            case P_XOR: {
                auto mask = r.take(div_ceil8(payload.size()));
                if (!mask) return false;
                for (size_t i = 0; i < payload.size(); ++i) {
                    if (((*mask)[i / 8] & (1u << (i % 8))) != 0) {
                        auto b = r.byte();
                        if (!b) return false;
                        payload[i] ^= *b;
                    }
                }
                break;
            }
            default:
                return false;
        }
        if (payload_total > SIZE_MAX - payload.size() || payload_total + payload.size() > MAX_BATCH_PAYLOAD)
            return false;
        payload_total += payload.size();
        // ACK-only frames carry no payload; the rebuilt frame must parse
        // like any other.
        if (payload.size() > UINT32_MAX) return false;
        Fields f = head;
        f.flags = flags;
        f.ts = ts;
        f.nonce = nonce;
        f.rel = rel;
        f.origin = origin;
        f.payload = payload;
        f.size = size ? *size : static_cast<uint32_t>(payload.size());
        if (rebuild) {
            write_fields(f, false, false, nullptr, canonical);
            emit(std::span<const uint8_t>(canonical));
        }
    }
    return true;
}

/// `walk`: every group; with `each`, hand over rebuilt frames. `damaged`:
/// the batch CRC failed and only groups passing their own check are
/// delivered.
Result<size_t> walk(std::span<const uint8_t> body, bool table, bool group_crc, bool damaged, const Visitor* each) {
    Reader r{body, 0};
    Fields head;
    auto base = r.uleb();
    if (!base) return Err(BAD());
    head.ts = *base;
    size_t total = 0;
    size_t payload_total = 0;
    size_t delivered = 0;
    std::vector<uint8_t> canonical;
    std::vector<std::vector<uint8_t>> held;
    bool first = true;
    while (r.off < r.buf.size()) {
        auto n = r.len();
        if (!n) return Err(BAD());
        auto hlen = r.len();
        if (!hlen) return Err(BAD());
        auto rec = r.take(*hlen);
        if (!rec) return Err(BAD());
        if (*n == SIZE_MAX) return Err(BAD());
        size_t g = *n + 1;
        if (total > SIZE_MAX - g || total + g > MAX_BATCH_ITEMS) return Err(BAD());
        total += g;
        bool parsed = read_fields(*rec, true, first, table, head);
        first = false;
        if (!parsed) return Err(BAD());
        if (payload_total > SIZE_MAX - head.payload.size() || payload_total + head.payload.size() > MAX_BATCH_PAYLOAD)
            return Err(BAD());
        payload_total += head.payload.size();
        std::vector<uint8_t> crcs;
        held.clear();
        // The validation pass rebuilds frames only for the group checks.
        bool rebuild = each != nullptr || group_crc;
        bool buffer = damaged;
        auto emit_one = [&](std::span<const uint8_t> frame) {
            crcs.insert(crcs.end(), frame.end() - 4, frame.end());
            if (buffer) {
                held.emplace_back(frame.begin(), frame.end());
            } else if (each && (*each)(frame).is_ok()) {
                delivered += 1;
            }
        };
        if (rebuild) {
            write_fields(head, false, false, nullptr, canonical);
            emit_one(canonical);
        }
        bool items_ok = walk_items(r, head, *n, rebuild, canonical, payload_total, emit_one);
        if (group_crc) {
            auto c = r.take(4);
            bool ok = false;
            if (c) {
                uint32_t want = crc32_bytes(crcs);
                ok = (*c)[0] == static_cast<uint8_t>(want) && (*c)[1] == static_cast<uint8_t>(want >> 8) &&
                     (*c)[2] == static_cast<uint8_t>(want >> 16) && (*c)[3] == static_cast<uint8_t>(want >> 24);
            }
            if (!ok) {
                if (!damaged) return Err(BAD());
                items_ok = false;
            }
        }
        if (!items_ok) {
            // An intact batch holds what its writer wrote: malformed. A
            // damaged one cannot be resynchronised past a bad group.
            if (damaged) break;
            return Err(BAD());
        }
        if (buffer && each) {
            for (const auto& f : held)
                if ((*each)(f).is_ok()) delivered += 1;
        }
    }
    if (total == 0) return Err(BAD());
    return each ? delivered : total;
}

}  // namespace

size_t Group::wire_len(bool gc) const {
    return wire_format::uleb128_size(count - 1) + wire_format::uleb128_size(head.size()) + head.size() +
           items.size() + (gc ? 4 : 0);
}

BatchWriter BatchWriter::make(BatchOptions opts) {
    BatchWriter w;
    w.opts_ = opts;
    return w;
}

bool BatchWriter::table() const { return opts_.node_table && !nodes().empty(); }

size_t BatchWriter::heap_bytes() const {
    size_t sum = groups_.capacity() * RUST_GROUP_BYTES;
    for (const auto& g : groups_)
        sum += g.head.capacity() + g.head_frame.capacity() + g.last.capacity() + g.items.capacity() +
               g.crcs.capacity();
    return sum;
}

size_t BatchWriter::body_len() const {
    if (count_ == 0) return 0;
    bool gc = group_crc();
    size_t sum = wire_format::uleb128_size(base_ts_);
    for (const auto& g : groups_) sum += g.wire_len(gc);
    return sum;
}

Result<bool> BatchWriter::try_push(std::span<const uint8_t> frame) {
    auto c_opt = parse_canonical(frame);
    if (!c_opt) return Err(BAD());
    const Fields& c = *c_opt;
    bool reliable = (c.flags & F_RELIABLE) != 0;
    if (reliable && opts_.refuse_reliable) return Err(RELIABLE_REFUSED());
    size_t payload = payload_ + c.payload.size();
    bool over = payload > MAX_BATCH_PAYLOAD && !unbounded_;
    if (count_ == MAX_BATCH_ITEMS || over) return false;
    size_t before = raw_len();
    bool gc = group_crc();
    // Hop sequences are per side and type: a frame with a reliable header
    // joins its stream's latest group only when no frame of its type with a
    // reliable header went to another group since.
    std::optional<size_t> found;
    for (size_t k = groups_.size(); k-- > 0;) {
        auto p = fields_of(groups_[k].last);
        if (p && same_stream(*p, c)) {
            found = k;
            break;
        }
    }
    if (found && reliable) {
        size_t i = *found;
        for (size_t k = 0; k < groups_.size(); ++k) {
            const auto& o = groups_[k];
            if (k != i && o.reliable && o.ty == c.ty && o.last_push > groups_[i].last_push) {
                found.reset();
                break;
            }
        }
    }
    std::span<const uint8_t> crc = frame.subspan(frame.size() - 4);
    size_t limit = std::min(opts_.max_raw_bytes, MAX_BATCH_RAW);
    if (found) {
        Group& g = groups_[*found];
        auto p = fields_of(g.last);
        if (!p) return Err(BAD());
        std::vector<uint8_t> item;
        uint64_t step = g.step;
        write_item(c, *p, step, item);
        size_t grown = before + item.size() + wire_format::uleb128_size(g.count) -
                       wire_format::uleb128_size(g.count - 1);
        if (grown > limit) return false;
        g.step = step;
        put(g.items, item);
        g.count += 1;
        g.last_push = count_;
        g.reliable |= reliable;
        g.last.assign(frame.begin(), frame.end());
        put(g.crcs, crc);
    } else {
        std::optional<Fields> prev;
        if (!groups_.empty()) {
            prev = fields_of(groups_.back().head_frame);
            if (!prev) return Err(BAD());
        }
        Group g;
        write_fields(c, true, table(), prev ? &*prev : nullptr, g.head);
        g.head_frame.assign(frame.begin(), frame.end());
        g.last.assign(frame.begin(), frame.end());
        g.count = 1;
        g.step = 0;
        g.crcs.assign(crc.begin(), crc.end());
        g.last_push = count_;
        g.ty = c.ty;
        g.reliable = reliable;
        uint64_t base = count_ == 0 ? c.ts : base_ts_;
        size_t grown = before + g.wire_len(gc) + (count_ == 0 ? wire_format::uleb128_size(base) : 0);
        if (grown > limit) return false;
        base_ts_ = base;
        groups_.push_back(std::move(g));
    }
    count_ += 1;
    payload_ = payload;
    return true;
}

std::optional<std::vector<uint8_t>> BatchWriter::encode(OuterCodec codec) const {
    if (count_ == 0) return std::nullopt;
    if (opts_.group_crc) codec = opts_.codec;
    bool gc = group_crc();
    std::vector<uint8_t> body;
    body.reserve(body_len());
    put_uleb(body, base_ts_);
    for (const auto& g : groups_) {
        put_uleb(body, uint64_t(g.count - 1));
        put_uleb(body, uint64_t(g.head.size()));
        put(body, g.head);
        put(body, g.items);
        if (gc) put_le32(body, crc32_bytes(g.crcs));
    }
    bool tbl = table();
    uint8_t bflags = static_cast<uint8_t>((tbl ? BATCH_TABLE : 0) | (gc ? BATCH_GROUP_CRC : 0));
    std::vector<uint8_t> packed;
    switch (codec) {
        case OuterCodec::None:
            break;
        case OuterCodec::LzLite:
            lz_lite::compress(body, packed);
            break;
        case OuterCodec::Zstd: {
#if SEDSNET_FEATURE_BATCH_ZSTD
            packed.resize(body.size(), 0);
            auto n = zstd_codec::compress(body, packed, 1);
            if (n) {
                packed.resize(*n);
            } else {
                packed.clear();
            }
#endif
            break;
        }
    }
    bool use_codec = !packed.empty() && packed.size() + wire_format::uleb128_size(body.size()) < body.size();
    std::vector<uint8_t> out;
    out.reserve(body.size() + 8);
    if (use_codec) bflags |= outer_codec_bits(codec);
    uint8_t head[2] = {BATCH_MARKER, bflags};
    put(out, head);
    if (tbl) put(out, table_check());
    if (use_codec) {
        put_uleb(out, uint64_t(body.size()));
        put(out, packed);
    } else {
        put(out, body);
    }
    put_le32(out, crc32_bytes(out));
    return out;
}

Result<std::vector<uint8_t>> pack_batch(std::span<const std::span<const uint8_t>> frames, BatchOptions opts) {
    auto w = BatchWriter::make(opts);
    for (auto f : frames) {
        SEDS_TRY_ASSIGN(bool pushed, w.try_push(f));
        if (!pushed) return Err(BAD());
    }
    auto out = w.finish();
    if (!out) return Err(BAD());
    return std::move(*out);
}

Result<size_t> unpack_batch(std::span<const uint8_t> bytes, DynFnMut<Result<void>(std::span<const uint8_t>)> each) {
    if (!is_batch(bytes) || bytes.size() < 6) return Err(BAD());
    uint8_t bflags = bytes[1];
    if ((bflags & static_cast<uint8_t>(~BFLAGS_KNOWN)) != 0) return Err(BAD());
    bool table = (bflags & BATCH_TABLE) != 0;
    uint8_t codec = bflags & CODEC_MASK;
    bool group_crc = (bflags & BATCH_GROUP_CRC) != 0;
    bool intact = checked(bytes).has_value();
    if (!intact && !(group_crc && codec == 0)) return Err(BAD());
    auto data = bytes.first(bytes.size() - 4);
    Reader r{data, 2};
    if (table) {
        if (nodes().empty()) return Err(BAD());
        auto check = r.take(2);
        auto expected = table_check();
        if (!check || (*check)[0] != expected[0] || (*check)[1] != expected[1]) return Err(BAD());
    }
    std::vector<uint8_t> owned;
    std::span<const uint8_t> body;
    switch (codec) {
        case 0:
            body = r.rest();
            break;
        case 0x04:
        case 0x08: {
            if (group_crc) return Err(BAD());
            auto raw = r.len();
            if (!raw || *raw > MAX_BATCH_RAW) return Err(BAD());
            auto src = r.rest();
            if (codec == 0x04) {
                if (!lz_lite::decompress(src, *raw, owned)) return Err(BAD());
            } else {
#if SEDSNET_FEATURE_BATCH_ZSTD
                owned.resize(*raw, 0);
                auto n = zstd_codec::decompress(src, owned);
                if (!n) return Err(BAD());
                if (*n != *raw) return Err(BAD());
#else
                return Err(BAD());
#endif
            }
            body = owned;
            break;
        }
        default:
            return Err(BAD());
    }
    if (body.size() > MAX_BATCH_RAW) return Err(BAD());
    if (intact) {
        // Parse everything first: a malformed batch delivers nothing.
        SEDS_TRY(walk(body, table, group_crc, false, nullptr));
        return walk(body, table, group_crc, false, &each);
    }
    return walk(body, table, group_crc, true, &each);
}

Result<std::vector<std::vector<uint8_t>>> unpack_batch_frames(std::span<const uint8_t> bytes) {
    std::vector<std::vector<uint8_t>> frames;
    auto collect = [&](std::span<const uint8_t> f) -> Result<void> {
        frames.emplace_back(f.begin(), f.end());
        return Ok();
    };
    SEDS_TRY(unpack_batch(bytes, collect));
    return frames;
}

}  // namespace sedsnet::wire_bundle::batch

#endif
