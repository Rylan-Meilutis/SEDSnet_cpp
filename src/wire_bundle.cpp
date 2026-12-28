// Port of src/wire_bundle.rs.
#include "wire_bundle.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "config.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "side_transport/template.hpp"
#include "wire_format.hpp"

namespace sedsnet::wire_bundle {

using side_transport::crc32_bytes;
using side_transport::read_uleb128_local;
using side_transport::write_uleb128_local;

namespace {

constexpr uint8_t E_FLAGS = 0x01;
constexpr uint8_t E_TYPE = 0x02;
constexpr uint8_t E_SOURCE = 0x04;
constexpr uint8_t E_SOURCE_INDEX = 0x08;
constexpr uint8_t E_STATIC = 0x10;
constexpr uint8_t E_TARGET_INDEX = 0x20;
constexpr uint8_t E_NONCE_DELTA = 0x40;
/// The origin has the previous record's epoch; only its sequence delta is
/// written (one byte for a source's consecutive frames).
constexpr uint8_t E_ORIGIN_DELTA = 0x80;
constexpr uint8_t CONTRACT_TARGETS = 0x01;
constexpr uint8_t CONTRACT_SHAPE = 0x02;

// ---------------------------------------------------------------- node table

std::atomic<const std::string_view*> NODE_PTR{nullptr};
std::atomic<size_t> NODE_LEN{0};
constexpr std::string_view ACK_PREFIX = "E2EACK:";

std::span<const uint8_t> as_bytes(std::string_view s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

std::optional<uint32_t> source_of(size_t i) {
    auto names = nodes();
    if (i % 64 >= names.size()) return std::nullopt;
    auto name = as_bytes(names[i % 64]);
    if (i >= 64) {
        uint32_t h = static_cast<uint32_t>(
            packet::hash_bytes_u64(packet::hash_bytes_u64(0xA6D38C214B7F19E5ull, as_bytes(ACK_PREFIX)), name));
        return h < 1 ? 1 : h;
    }
    return packet::sender_address_u32(names[i]);
}

std::optional<uint64_t> target_of(size_t i) {
    auto names = nodes();
    if (i >= names.size()) return std::nullopt;
    return packet::hash_bytes_u64(0x517CC1B727220A95ull, as_bytes(names[i]));
}

std::optional<uint8_t> source_index(uint32_t src) {
    size_t n = nodes().size();
    for (size_t i = 0; i < n; ++i)
        if (source_of(i) == std::optional<uint32_t>(src)) return static_cast<uint8_t>(i);
    for (size_t i = 64; i < 64 + n; ++i)
        if (source_of(i) == std::optional<uint32_t>(src)) return static_cast<uint8_t>(i);
    return std::nullopt;
}

std::optional<uint8_t> target_index(uint64_t hash) {
    size_t n = nodes().size();
    for (size_t i = 0; i < n; ++i)
        if (target_of(i) == std::optional<uint64_t>(hash)) return static_cast<uint8_t>(i);
    return std::nullopt;
}

/// `contract_span`: the contract inside `rest` (after the epoch and
/// endpoints), as a slice.
std::optional<std::pair<size_t, size_t>> contract_span(std::span<const uint8_t> rest, uint8_t flags) {
    if ((flags & F_CONTRACT) == 0) return std::nullopt;
    Reader r{rest, 0};
    if ((flags & F_EPOCH) != 0 && !r.uleb()) return std::nullopt;
    size_t count = 0;
    switch (flags & F_EPS) {
        case F_EP_ONE:
            count = 1;
            break;
        case F_EP_LIST: {
            auto n = r.len();
            if (!n) return std::nullopt;
            count = *n;
            break;
        }
        default:
            count = 0;
    }
    for (size_t i = 0; i < count; ++i)
        if (!r.uleb()) return std::nullopt;
    return std::make_pair(r.off, rest.size());
}

std::optional<size_t> checked_mul(size_t a, size_t b) {
    if (b != 0 && a > SIZE_MAX / b) return std::nullopt;
    return a * b;
}

/// `put_rest`: `rest` with each 8-byte contract target swapped for its node
/// index (or the reverse); `false` when a target is not in the table.
bool put_rest(std::vector<uint8_t>& out, std::span<const uint8_t> rest, uint8_t flags, bool from_index,
              bool to_index) {
    auto span = contract_span(rest, flags);
    if (!span) {
        put(out, rest);
        return true;
    }
    size_t start = span->first;
    put(out, rest.first(start));
    Reader r{rest, start};
    auto len = r.len();
    if (!len) return false;
    auto contract = r.take(*len);
    if (!contract) return false;
    Reader c{*contract, 0};
    auto contract_flags = c.byte();
    if (!contract_flags) return false;
    if ((*contract_flags & CONTRACT_SHAPE) != 0) {
        auto shape = c.byte();
        if (!shape) return false;
        if ((*shape & 0x40) != 0 && !c.uleb()) return false;
    }
    size_t targets = 0;
    if ((*contract_flags & CONTRACT_TARGETS) != 0) {
        auto n = c.len();
        if (!n) return false;
        targets = *n;
    }
    auto head = contract->first(c.off);
    size_t width = from_index ? 1 : 8;
    auto list_len = checked_mul(targets, width);
    if (!list_len) return false;
    auto list = c.take(*list_len);
    if (!list) return false;
    put_uleb(out, static_cast<uint64_t>(head.size() + targets * (to_index ? 1 : 8)));
    put(out, head);
    for (size_t k = 0; k + width <= list->size(); k += width) {
        auto target = list->subspan(k, width);
        uint64_t hash = 0;
        if (from_index) {
            auto h = target_of(size_t(target[0]));
            if (!h) return false;
            hash = *h;
        } else {
            for (size_t b = 0; b < 8; ++b) hash |= uint64_t(target[b]) << (8 * b);
        }
        if (to_index) {
            auto idx = target_index(hash);
            if (!idx) return false;
            uint8_t v = *idx;
            put(out, std::span<const uint8_t>(&v, 1));
        } else {
            uint8_t le[8];
            for (size_t b = 0; b < 8; ++b) le[b] = static_cast<uint8_t>(hash >> (8 * b));
            put(out, le);
        }
    }
    return true;
}

/// Visitor type of `walk` (`Option<&mut dyn FnMut(&[u8]) -> TelemetryResult<()>>`).
using FrameVisitor = DynFnMut<Result<void>(std::span<const uint8_t>)>;

/// `walk`: every record, handing each rebuilt canonical frame to `each`.
/// Returns (records read, records delivered).
Result<std::pair<size_t, size_t>> walk(std::span<const uint8_t> bytes, bool check_crc, const FrameVisitor* each) {
    if (bytes.empty() || !is_bundle(bytes)) return Err(BAD());
    uint8_t marker = bytes[0];
    // Per-record checks are used only when the bundle's own check failed.
    bool record_crc = (marker & BUNDLE_MARKER_RECORD_CRC) != 0;
    bool intact = !check_crc || checked(bytes).has_value();
    if (!intact && !record_crc) return Err(BAD());
    bool check_records = record_crc && !intact;
    if (bytes.size() < 4) return Err(BAD());
    Reader r{bytes.first(bytes.size() - 4), 1};
    // A table bundle decodes only against the same node table, never a guess.
    bool table = (marker & (BUNDLE_MARKER_TABLE ^ BUNDLE_MARKER)) != 0;
    if (table) {
        if (nodes().empty()) return Err(BAD());
        auto check = r.take(2);
        auto expected = table_check();
        if (!check || (*check)[0] != expected[0] || (*check)[1] != expected[1]) return Err(BAD());
    }
    Fields cur;
    auto base = r.uleb();
    if (!base) return Err(BAD());
    cur.ts = *base;
    size_t count = 0;
    size_t delivered = 0;
    std::vector<uint8_t> canonical;
    while (r.off < r.buf.size()) {
        auto n = r.len();
        if (!n) return Err(BAD());
        auto rec_opt = r.take(*n);
        if (!rec_opt) return Err(BAD());
        std::span<const uint8_t> rec = *rec_opt;
        if (count == MAX_BUNDLE_RECORDS) return Err(BAD());
        std::optional<std::span<const uint8_t>> carried;
        if (record_crc) {
            if (rec.size() < 4) return Err(BAD());
            size_t m = rec.size() - 4;
            if (check_records) carried = rec.subspan(m);
            rec = rec.first(m);
        }
        bool parsed = read_fields(rec, true, count == 0, table, cur);
        count += 1;
        if (!parsed) {
            // An intact bundle holds what its sender wrote, so it is
            // malformed. A damaged one with per-record checks drops this
            // record alone.
            if (check_records) continue;
            return Err(BAD());
        }
        if (each) {
            write_fields(cur, false, false, nullptr, canonical);
            if (carried && std::memcmp(canonical.data() + canonical.size() - 4, carried->data(), 4) != 0) continue;
            // A frame the visitor refuses does not stop the others.
            if ((*each)(canonical).is_ok()) delivered += 1;
        }
    }
    if (count == 0) return Err(BAD());
    return std::make_pair(count, delivered);
}

}  // namespace

// Out-of-line writers (upstream `#[inline(never)]`).
void put_uleb(std::vector<uint8_t>& out, uint64_t v) { write_uleb128_local(v, out); }
void put(std::vector<uint8_t>& out, std::span<const uint8_t> bytes) { out.insert(out.end(), bytes.begin(), bytes.end()); }

void set_node_table(std::span<const std::string_view> names) {
    size_t len = names.size() < 64 ? names.size() : 64;
    NODE_LEN.store(0, std::memory_order_release);
    NODE_PTR.store(names.data(), std::memory_order_release);
    NODE_LEN.store(len, std::memory_order_release);
}

std::span<const std::string_view> nodes() {
    size_t len = NODE_LEN.load(std::memory_order_acquire);
    if (len == 0) return {};
    return std::span<const std::string_view>(NODE_PTR.load(std::memory_order_acquire), len);
}

std::array<uint8_t, 2> table_check() {
    uint64_t h = 0x6B1D3C4Full;
    for (auto name : nodes()) h = packet::hash_bytes_u64(h ^ 0xFF, as_bytes(name));
    uint16_t v = static_cast<uint16_t>(h ^ (h >> 16) ^ (h >> 32) ^ (h >> 48));
    return {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8)};
}

// ---------------------------------------------------------------- Reader

std::optional<std::span<const uint8_t>> Reader::take(size_t n) {
    if (n > SIZE_MAX - off) return std::nullopt;
    size_t end = off + n;
    if (end > buf.size()) return std::nullopt;
    auto out = buf.subspan(off, n);
    off = end;
    return out;
}

std::optional<uint8_t> Reader::byte() {
    auto b = take(1);
    if (!b) return std::nullopt;
    return (*b)[0];
}

std::optional<uint64_t> Reader::uleb() {
    auto v = read_uleb128_local(buf, off);
    if (v.is_err()) return std::nullopt;
    return v.value();
}

std::optional<uint32_t> Reader::u32() {
    auto v = uleb();
    if (!v || *v > UINT32_MAX) return std::nullopt;
    return static_cast<uint32_t>(*v);
}

std::optional<size_t> Reader::len() {
    auto v = u32();
    if (!v) return std::nullopt;
    return static_cast<size_t>(*v);
}

std::span<const uint8_t> Reader::rest() {
    if (off > buf.size()) off = buf.size();
    auto out = buf.subspan(off);
    off = buf.size();
    return out;
}

std::optional<std::span<const uint8_t>> Reader::static_rest(uint8_t flags, bool indexed) {
    size_t start = off;
    if ((flags & F_EPOCH) != 0 && !uleb()) return std::nullopt;
    size_t count = 0;
    switch (flags & F_EPS) {
        case F_EP_ONE:
            count = 1;
            break;
        case F_EP_LIST: {
            auto n = len();
            if (!n) return std::nullopt;
            count = *n;
            break;
        }
        default:
            count = 0;
    }
    for (size_t i = 0; i < count; ++i)
        if (!uleb()) return std::nullopt;
    if ((flags & F_CONTRACT) != 0) {
        auto n = len();
        if (!n) return std::nullopt;
        auto body = take(*n);
        if (!body) return std::nullopt;
        Reader c{*body, 0};
        auto contract_flags = c.byte();
        if (!contract_flags) return std::nullopt;
        if ((*contract_flags & CONTRACT_SHAPE) != 0) {
            auto shape = c.byte();
            if (!shape) return std::nullopt;
            if ((*shape & 0x40) != 0 && !c.uleb()) return std::nullopt;
        }
        size_t targets = 0;
        if ((*contract_flags & CONTRACT_TARGETS) != 0) {
            auto t = c.len();
            if (!t) return std::nullopt;
            targets = *t;
        }
        auto list_len = checked_mul(targets, indexed ? 1 : 8);
        if (!list_len) return std::nullopt;
        auto list = c.take(*list_len);
        if (!list) return std::nullopt;
        if (c.off != c.buf.size()) return std::nullopt;
        if (indexed) {
            for (uint8_t i : *list)
                if (!target_of(size_t(i))) return std::nullopt;
        }
    }
    return buf.subspan(start, off - start);
}

std::optional<std::span<const uint8_t>> Reader::reliable(uint8_t flags) {
    size_t start = off;
    if ((flags & F_RELIABLE) != 0) {
        auto wire = byte();
        if (!wire) return std::nullopt;
        if ((*wire & 0x04) != 0 && !uleb()) return std::nullopt;
        if ((*wire & 0x08) != 0 && !uleb()) return std::nullopt;
    }
    return buf.subspan(start, off - start);
}

// ---------------------------------------------------------------- fields

std::optional<std::span<const uint8_t>> checked(std::span<const uint8_t> bytes) {
    if (bytes.size() < 4) return std::nullopt;
    size_t n = bytes.size() - 4;
    auto data = bytes.first(n);
    uint32_t crc = crc32_bytes(data);
    for (size_t i = 0; i < 4; ++i)
        if (static_cast<uint8_t>(crc >> (8 * i)) != bytes[n + i]) return std::nullopt;
    return data;
}

bool read_fields(std::span<const uint8_t> buf, bool rec, bool first, bool table, Fields& p) {
    Reader r{buf, 0};
    uint8_t elide = 0;
    if (rec) {
        auto e = r.byte();
        if (!e) return false;
        elide = *e;
    }
    uint8_t flags;
    if ((elide & E_FLAGS) != 0) {
        flags = p.flags;
    } else {
        auto f = r.byte();
        if (!f) return false;
        flags = *f;
    }
    // Not canonical, sealed, or a reliable header the flags do not announce.
    if ((flags & F_EPS) == F_EPS || (flags & F_E2E) != 0) return false;
    // Elision needs a previous record and the field it refers to; node
    // indices need a bundle that carried a matching table check.
    if ((first && (elide & static_cast<uint8_t>(~(E_SOURCE_INDEX | E_TARGET_INDEX))) != 0) ||
        (!table && (elide & (E_SOURCE_INDEX | E_TARGET_INDEX)) != 0) ||
        ((elide & E_SOURCE) != 0 && (elide & E_SOURCE_INDEX) != 0) ||
        ((elide & E_TARGET_INDEX) != 0 && ((flags & F_CONTRACT) == 0 || (elide & E_STATIC) != 0)) ||
        ((elide & E_NONCE_DELTA) != 0 && ((elide & E_SOURCE) == 0 || (flags & p.flags & F_NONCE) == 0)) ||
        ((elide & E_STATIC) != 0 && (flags & F_STATIC) != (p.flags & F_STATIC))) {
        return false;
    }
    if ((elide & E_TYPE) == 0) {
        auto ty = r.u32();
        if (!ty) return false;
        p.ty = *ty;
    }
    if ((elide & E_SOURCE_INDEX) != 0) {
        auto index = r.byte();
        if (!index) return false;
        auto src = source_of(size_t(*index));
        if (!src) return false;
        p.src = *src;
    } else if ((elide & E_SOURCE) == 0) {
        auto src = r.u32();
        if (!src) return false;
        p.src = *src;
    }
    if ((elide & E_STATIC) == 0) {
        p.targets_indexed = (elide & E_TARGET_INDEX) != 0;
        auto rest = r.static_rest(flags, p.targets_indexed);
        if (!rest) return false;
        p.rest = *rest;
    }
    auto ts = r.uleb();
    if (!ts) return false;
    p.ts = rec ? p.ts + unzigzag(*ts) : *ts;
    std::optional<uint32_t> size;
    if ((flags & F_SIZED) != 0) {
        size = r.u32();
        if (!size) return false;
    }
    if ((flags & F_NONCE) != 0) {
        auto v = r.u32();
        if (!v) return false;
        uint32_t n = (elide & E_NONCE_DELTA) != 0 ? uint32_t(p.nonce) + unzigzag32(*v) : *v;
        if (n > UINT16_MAX) return false;
        p.nonce = static_cast<uint16_t>(n);
    } else {
        p.nonce = 0;
    }
    if ((flags & F_RELIABLE) == 0 && contract_declares_reliable(p.rest, flags)) return false;
    auto rel = r.reliable(flags);
    if (!rel) return false;
    p.rel = *rel;
    bool ack_only = !p.rel.empty() && (p.rel[0] & 0x01) != 0;
    bool prev_field = p.origin_field;
    auto prev_origin = p.origin;
    p.origin_field = wire_format::type_carries_origin(p.ty) && !ack_only;
    if ((elide & E_ORIGIN_DELTA) != 0) {
        // The previous record's epoch: an unstamped origin again (no bytes),
        // or a sequence delta.
        if (!p.origin_field || !prev_field) return false;
        if (prev_origin.first == 0) {
            p.origin = {0, 0};
        } else {
            auto d = r.u32();
            if (!d) return false;
            uint16_t seq = static_cast<uint16_t>(uint32_t(prev_origin.second) + unzigzag32(*d));
            if (seq == 0) return false;
            p.origin = {prev_origin.first, seq};
        }
    } else if (p.origin_field) {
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
        p.origin = {epoch, seq};
    } else {
        p.origin = {0, 0};
    }
    p.payload = r.rest();
    if (p.payload.size() > UINT32_MAX) return false;
    uint32_t plen = static_cast<uint32_t>(p.payload.size());
    p.size = size ? *size : plen;
    p.flags = flags;
    return true;
}

bool contract_declares_reliable(std::span<const uint8_t> rest, uint8_t flags) {
    auto span = contract_span(rest, flags);
    if (!span) return false;
    Reader r{rest, span->first};
    if (!r.len()) return false;
    auto contract_flags = r.byte();
    return contract_flags && (*contract_flags & 0x04) != 0;
}

std::optional<Fields> parse_canonical(std::span<const uint8_t> frame) {
    if (frame.empty() || wire_format::is_marker_byte(frame[0])) return std::nullopt;
    auto data = checked(frame);
    if (!data) return std::nullopt;
    Fields f;
    if (!read_fields(*data, false, true, false, f)) return std::nullopt;
    return f;
}

bool frame_bundleable(std::span<const uint8_t> frame) { return parse_canonical(frame).has_value(); }

std::optional<uint8_t> frame_priority(std::span<const uint8_t> frame) {
    auto ty = wire_format::scheduling_type(frame);
    if (!ty) return std::nullopt;
    if (!config::try_get_message_meta(*ty)) return std::nullopt;
    return transport_priority(*ty);
}

void write_fields(const Fields& c, bool rec, bool table, const Fields* p, std::vector<uint8_t>& out) {
    uint8_t elide = 0;
    uint64_t prev_ts = p ? p->ts : c.ts;
    if (rec && p) {
        if (p->flags == c.flags) elide |= E_FLAGS;
        if (p->ty == c.ty) elide |= E_TYPE;
        if (p->src == c.src) {
            elide |= E_SOURCE;
            if ((c.flags & p->flags & F_NONCE) != 0) elide |= E_NONCE_DELTA;
        }
        if ((c.flags & F_STATIC) == (p->flags & F_STATIC) && std::ranges::equal(p->rest, c.rest) &&
            p->targets_indexed == c.targets_indexed)
            elide |= E_STATIC;
        if (c.origin_field && p->origin_field && c.origin.first == p->origin.first) elide |= E_ORIGIN_DELTA;
    }
    // Node indices, when this node has a table (records only).
    std::optional<uint8_t> source;
    if (rec && table && (elide & E_SOURCE) == 0) source = source_index(c.src);
    if (source) elide |= E_SOURCE_INDEX;
    std::vector<uint8_t> rest;
    if ((elide & E_STATIC) == 0) {
        bool indexed = rec && table && (c.flags & F_CONTRACT) != 0 && !nodes().empty() &&
                       put_rest(rest, c.rest, c.flags, c.targets_indexed, true) &&
                       !std::ranges::equal(rest, c.rest);
        if (indexed) {
            elide |= E_TARGET_INDEX;
        } else {
            rest.clear();
            (void)put_rest(rest, c.rest, c.flags, c.targets_indexed, false);
        }
    }
    out.clear();
    if (rec) put(out, std::span<const uint8_t>(&elide, 1));
    if ((elide & E_FLAGS) == 0) put(out, std::span<const uint8_t>(&c.flags, 1));
    if ((elide & E_TYPE) == 0) put_uleb(out, uint64_t(c.ty));
    if (source) {
        uint8_t index = *source;
        put(out, std::span<const uint8_t>(&index, 1));
    } else if ((elide & E_SOURCE) == 0) {
        put_uleb(out, uint64_t(c.src));
    }
    put(out, rest);
    put_uleb(out, rec ? zigzag(c.ts - prev_ts) : c.ts);
    if ((c.flags & F_SIZED) != 0) put_uleb(out, uint64_t(c.size));
    if ((c.flags & F_NONCE) != 0) {
        uint32_t v = (elide & E_NONCE_DELTA) != 0 ? zigzag32(uint32_t(c.nonce) - uint32_t(p ? p->nonce : 0))
                                                  : uint32_t(c.nonce);
        put_uleb(out, uint64_t(v));
    }
    put(out, c.rel);
    if ((elide & E_ORIGIN_DELTA) != 0) {
        if (c.origin.first != 0) {
            uint16_t prev = p ? p->origin.second : 0;
            int16_t delta = static_cast<int16_t>(static_cast<uint16_t>(c.origin.second - prev));
            put_uleb(out, uint64_t(zigzag32(static_cast<uint32_t>(static_cast<int32_t>(delta)))));
        }
    } else if (c.origin_field) {
        uint8_t epoch[2] = {static_cast<uint8_t>(c.origin.first), static_cast<uint8_t>(c.origin.first >> 8)};
        put(out, epoch);
        if (c.origin.first != 0) {
            uint8_t seq[2] = {static_cast<uint8_t>(c.origin.second), static_cast<uint8_t>(c.origin.second >> 8)};
            put(out, seq);
        }
    }
    put(out, c.payload);
    if (!rec) {
        uint32_t crc = crc32_bytes(out);
        uint8_t le[4] = {static_cast<uint8_t>(crc), static_cast<uint8_t>(crc >> 8), static_cast<uint8_t>(crc >> 16),
                         static_cast<uint8_t>(crc >> 24)};
        put(out, le);
    }
}

// ---------------------------------------------------------------- writer

BundleWriter BundleWriter::make(size_t budget, bool record_crc) {
    BundleWriter w;
    uint8_t marker =
        static_cast<uint8_t>((nodes().empty() ? BUNDLE_MARKER : BUNDLE_MARKER_TABLE) |
                             (record_crc ? BUNDLE_MARKER_RECORD_CRC : 0));
    put(w.out_, std::span<const uint8_t>(&marker, 1));
    if (!nodes().empty()) put(w.out_, table_check());
    w.budget_ = budget;
    w.record_crc_ = record_crc;
    return w;
}

Result<size_t> BundleWriter::cost(std::span<const uint8_t> frame) {
    SEDS_TRY_ASSIGN(auto encoded, encode(frame));
    return encoded.first;
}

Result<std::pair<size_t, uint64_t>> BundleWriter::encode(std::span<const uint8_t> frame) {
    auto c = parse_canonical(frame);
    if (!c) return Err(BAD());
    std::optional<Fields> prev;
    if (count_ != 0) {
        prev = parse_canonical(previous_);
        if (!prev) return Err(BAD());
    }
    // The first record's timestamp is the bundle's base: its delta is 0.
    std::vector<uint8_t> record = std::move(record_);
    write_fields(*c, true, true, prev ? &*prev : nullptr, record);
    if (record_crc_) put(record, frame.subspan(frame.size() - 4));
    size_t head = count_ == 0 ? wire_format::uleb128_size(c->ts) : 0;
    size_t cost = head + wire_format::uleb128_size(record.size()) + record.size();
    record_ = std::move(record);
    return std::make_pair(cost, c->ts);
}

Result<bool> BundleWriter::try_push(std::span<const uint8_t> frame) {
    SEDS_TRY_ASSIGN(auto encoded, encode(frame));
    auto [cost, base] = encoded;
    if (count_ == MAX_BUNDLE_RECORDS || len() + cost > budget_) return false;
    if (count_ == 0) put_uleb(out_, base);
    put_uleb(out_, record_.size());
    put(out_, record_);
    previous_.assign(frame.begin(), frame.end());
    count_ += 1;
    return true;
}

std::optional<std::vector<uint8_t>> BundleWriter::finish() && {
    if (count_ == 0) return std::nullopt;
    uint32_t crc = crc32_bytes(out_);
    uint8_t le[4] = {static_cast<uint8_t>(crc), static_cast<uint8_t>(crc >> 8), static_cast<uint8_t>(crc >> 16),
                     static_cast<uint8_t>(crc >> 24)};
    put(out_, le);
    return std::move(out_);
}

Result<std::vector<uint8_t>> pack_bundle(std::span<const std::span<const uint8_t>> frames) {
    auto at = [&](size_t i) { return frames[i]; };
    return pack_bundle_with(frames.size(), at);
}

Result<std::vector<uint8_t>> pack_bundle_with(size_t count, DynFnMut<std::span<const uint8_t>(size_t)> frame) {
    if (count == 0 || count > MAX_BUNDLE_RECORDS) return Err(BAD());
    auto writer = BundleWriter::make(SIZE_MAX, false);
    for (size_t i = 0; i < count; ++i) {
        SEDS_TRY_ASSIGN(bool pushed, writer.try_push(frame(i)));
        if (!pushed) return Err(BAD());
    }
    auto out = std::move(writer).finish();
    if (!out) return Err(BAD());
    return std::move(*out);
}

Result<size_t> unpack_bundle(std::span<const uint8_t> bytes, DynFnMut<Result<void>(std::span<const uint8_t>)> each) {
    if (!checked(bytes)) {
        // A damaged bundle: only per-record checks can still deliver.
        SEDS_TRY_ASSIGN(auto walked, walk(bytes, true, &each));
        return walked.second;
    }
    // The first pass parses every record; the second rebuilds the frames
    // from the bytes the CRC check already verified.
    SEDS_TRY(walk(bytes, false, nullptr));
    SEDS_TRY_ASSIGN(auto walked, walk(bytes, false, &each));
    return walked.second;
}

Result<std::vector<std::vector<uint8_t>>> unpack_bundle_frames(std::span<const uint8_t> bytes) {
    std::vector<std::vector<uint8_t>> frames;
    auto collect = [&](std::span<const uint8_t> frame) -> Result<void> {
        frames.emplace_back(frame.begin(), frame.end());
        return Ok();
    };
    SEDS_TRY(unpack_bundle(bytes, collect));
    return frames;
}

}  // namespace sedsnet::wire_bundle
