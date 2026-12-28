// Port of src/wire_bundle/lz_lite.rs.
#include "wire_bundle/lz_lite.hpp"

#if SEDSNET_FEATURE_BATCH_DELTA

#include <algorithm>
#include <array>
#include <optional>

#include "side_transport/template.hpp"
#include "wire_bundle.hpp"

namespace sedsnet::wire_bundle::lz_lite {

namespace {

constexpr size_t MIN_MATCH = 3;
constexpr uint32_t HASH_BITS = 8;

size_t hash3(const uint8_t* b) {
    uint32_t v = uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16);
    return static_cast<size_t>((v * 2654435761u) >> (32 - HASH_BITS));
}

void put_len(std::vector<uint8_t>& out, size_t n) {
    if (n >= 15) put_uleb(out, static_cast<uint64_t>(n - 15));
}

void put_byte(std::vector<uint8_t>& out, uint8_t b) { put(out, std::span<const uint8_t>(&b, 1)); }

bool add_overflows(size_t a, size_t b) { return a > SIZE_MAX - b; }

}  // namespace

void compress(std::span<const uint8_t> input, std::vector<uint8_t>& out) {
    std::array<uint16_t, size_t{1} << HASH_BITS> table;
    table.fill(UINT16_MAX);
    size_t lit_start = 0;
    size_t i = 0;
    while (i + MIN_MATCH <= input.size()) {
        size_t h = hash3(input.data() + i);
        size_t cand = table[h];
        table[h] = static_cast<uint16_t>(i);
        if (cand != size_t(UINT16_MAX) && cand < i &&
            std::equal(input.begin() + cand, input.begin() + cand + MIN_MATCH, input.begin() + i)) {
            size_t len = MIN_MATCH;
            while (i + len < input.size() && input[cand + len] == input[i + len]) len += 1;
            size_t lit = i - lit_start;
            size_t m = len - MIN_MATCH;
            put_byte(out, static_cast<uint8_t>((std::min<size_t>(lit, 15) << 4) | std::min<size_t>(m, 15)));
            put_len(out, lit);
            put(out, input.subspan(lit_start, i - lit_start));
            put_uleb(out, static_cast<uint64_t>(i - cand - 1));
            put_len(out, m);
            // Index the matched bytes too (cheap, helps the next match).
            size_t end = i + len;
            i += 1;
            while (i < end && i + MIN_MATCH <= input.size()) {
                table[hash3(input.data() + i)] = static_cast<uint16_t>(i);
                i += 1;
            }
            i = end;
            lit_start = i;
        } else {
            i += 1;
        }
    }
    size_t lit = input.size() - lit_start;
    if (lit > 0) {
        put_byte(out, static_cast<uint8_t>(std::min<size_t>(lit, 15) << 4));
        put_len(out, lit);
        put(out, input.subspan(lit_start));
    }
}

bool decompress(std::span<const uint8_t> input, size_t raw_len, std::vector<uint8_t>& out) {
    out.clear();
    if (raw_len > out.max_size()) return false;
    out.reserve(raw_len);
    size_t off = 0;
    auto ext = [&](size_t& o, size_t nibble) -> std::optional<size_t> {
        if (nibble < 15) return nibble;
        auto v = side_transport::read_uleb128_local(input, o);
        if (v.is_err() || v.value() > SIZE_MAX) return std::nullopt;
        size_t n = static_cast<size_t>(v.value());
        if (add_overflows(n, 15)) return std::nullopt;
        return n + 15;
    };
    while (out.size() < raw_len) {
        if (off >= input.size()) return false;
        uint8_t token = input[off];
        off += 1;
        auto lit = ext(off, size_t(token >> 4));
        if (!lit) return false;
        if (add_overflows(off, *lit)) return false;
        size_t end = off + *lit;
        if (add_overflows(out.size(), *lit) || out.size() + *lit > raw_len) return false;
        if (end > input.size()) return false;
        out.insert(out.end(), input.begin() + static_cast<std::ptrdiff_t>(off),
                   input.begin() + static_cast<std::ptrdiff_t>(end));
        off = end;
        if (out.size() == raw_len) break;
        auto raw_dist = side_transport::read_uleb128_local(input, off);
        if (raw_dist.is_err() || raw_dist.value() > SIZE_MAX) return false;
        size_t dist0 = static_cast<size_t>(raw_dist.value());
        if (add_overflows(dist0, 1)) return false;
        size_t dist = dist0 + 1;
        auto len0 = ext(off, size_t(token & 0x0F));
        if (!len0 || add_overflows(*len0, MIN_MATCH)) return false;
        size_t len = *len0 + MIN_MATCH;
        if (dist > out.size() || add_overflows(out.size(), len) || out.size() + len > raw_len) return false;
        size_t from = out.size() - dist;
        for (size_t k = 0; k < len; ++k) {
            uint8_t b = out[from + k];
            out.push_back(b);
        }
    }
    return off == input.size();
}

}  // namespace sedsnet::wire_bundle::lz_lite

#endif
