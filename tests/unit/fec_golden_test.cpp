// Golden FEC bytes and recovery generated from upstream Rust
// (tests/unit/data/discovery_fec_golden_generator.rs) in each build shape:
// Reed-Solomon (`fec`), XOR (`fec-xor`) and XOR receive-only
// (`fec-decode-xor`, whose decoder results equal `fec-xor`'s). Also the
// `fec` lines of tests/fixtures/cross_binding_vectors.txt.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <sstream>

#include "crc32.hpp"
#include "fec.hpp"
#include "test_support.hpp"

using namespace sedsnet;
using namespace sedsnet::fec;

using Frame = std::vector<uint8_t>;

namespace {

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        size_t pos = s.find(sep, start);
        if (pos == std::string::npos) {
            out.push_back(s.substr(start));
            return out;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] != '#') out.push_back(line);
    }
    return out;
}

std::string fnv(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char b : s) {
        h ^= b;
        h *= 0x100000001b3ULL;
    }
    char buf[17];
    snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::vector<Frame> unhex_list(const std::string& s) {
    std::vector<Frame> out;
    for (const auto& part : split(s, ',')) out.push_back(test::unhex(part));
    return out;
}

std::string hex_list(const std::vector<Frame>& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += ",";
        out += test::hex(v[i]);
    }
    return out;
}

struct Case {
    std::string name;
    uint8_t k = 0, r = 0;
    size_t mtu = 0;
    std::vector<Frame> wire;
};

std::vector<Case> cases_of(const std::vector<std::string>& lines) {
    std::vector<Case> out;
    for (const auto& line : lines) {
        auto f = split(line, ' ');
        if (f[0] != "FENC") continue;
        Case c;
        c.name = f[1];
        c.k = static_cast<uint8_t>(std::stoul(f[2]));
        c.r = static_cast<uint8_t>(std::stoul(f[3]));
        c.mtu = std::stoul(f[4]);
        c.wire = unhex_list(f[6]);
        out.push_back(std::move(c));
    }
    return out;
}

#if SEDSNET_FEC_RX
std::string opt(std::optional<uint16_t> v) { return v ? "Some(" + std::to_string(*v) + ")" : "None"; }

std::string decode(const std::vector<Frame>& wire, const std::vector<size_t>& lost, uint8_t window) {
    FecDecoder dec(window);
    std::string got;
    for (size_t n = 0; n < wire.size(); ++n) {
        if (std::find(lost.begin(), lost.end(), n) != lost.end()) continue;
        const Frame& f = wire[n];
        if (is_repair(f)) {
            dec.accept_repair(f, [&](std::span<const uint8_t> r) {
                got += test::hex(r);
                got += ",";
            });
        } else {
            dec.accept_source(f);
        }
    }
    FecStats s = dec.stats();
    return std::to_string(s.recovered_frames) + " " + std::to_string(s.unrecoverable_blocks) + " " +
           std::to_string(s.repair_frames_received) + " " + std::to_string(s.loss_permille) + " " +
           opt(dec.recent_loss_permille()) + " " + std::to_string(dec.window()) + " " + fnv(got);
}

std::vector<std::vector<size_t>> patterns(size_t n, uint8_t r) {
    std::vector<std::vector<size_t>> out;
    for (size_t i = 0; i < n; ++i) out.push_back({i});
    for (size_t a = 0; a < n; ++a)
        for (size_t b = a + 1; b < n; ++b) out.push_back({a, b});
    if (r >= 3 && n <= 20) {
        for (size_t a = 0; a < n; ++a)
            for (size_t b = a + 1; b < n; ++b)
                for (size_t c = b + 1; c < n; ++c) out.push_back({a, b, c});
    }
    return out;
}

std::string key_of(const std::vector<size_t>& lost) {
    std::string out;
    for (size_t i = 0; i < lost.size(); ++i) out += (i ? "." : "") + std::to_string(lost[i]);
    return out;
}

/// Checks the FDEC / FDECH / FMUTH lines of `golden` for `cases`.
void check_decoding(const std::vector<std::string>& golden, const std::vector<Case>& cases) {
    std::map<std::string, std::string> direct;              // "case window key" -> result
    std::map<std::string, std::vector<std::string>> group;  // "FDECH case w0" / "FMUTH case rN"
    for (const auto& c : cases) {
        for (uint8_t window : {0, 12}) {
            direct[c.name + " w" + std::to_string(window) + " -"] = decode(c.wire, {}, window);
        }
        for (const auto& lost : patterns(c.wire.size(), c.r)) {
            std::string res = decode(c.wire, lost, 0);
            if (lost.size() == 1) {
                direct[c.name + " w0 " + key_of(lost)] = res;
            } else {
                group["FDECH " + c.name + " w0"].push_back(res);
            }
        }
        size_t taken = 0;
        for (size_t ri = 0; ri < c.wire.size() && taken < 2; ++ri) {
            if (!is_repair(c.wire[ri])) continue;
            ++taken;
            for (size_t i = 0; i < c.wire[ri].size(); ++i) {
                for (int bit : {0, 4, 7}) {
                    auto w = c.wire;
                    w[ri][i] ^= static_cast<uint8_t>(1u << bit);
                    size_t n = w[ri].size() - 4;
                    uint32_t crc = crc32::crc32(std::span<const uint8_t>(w[ri]).first(n));
                    for (int x = 0; x < 4; ++x) w[ri][n + x] = static_cast<uint8_t>(crc >> (8 * x));
                    group["FMUTH " + c.name + " r" + std::to_string(ri)].push_back(decode(w, {0}, 0));
                }
            }
        }
    }
    size_t checked = 0;
    for (const auto& line : golden) {
        auto f = split(line, ' ');
        if (f[0] == "FDEC") {
            std::string key = f[1] + " " + f[2] + " " + f[3];
            std::string expected = line.substr(f[0].size() + key.size() + 2);
            ASSERT_TRUE(direct.count(key)) << key;
            EXPECT_EQ(direct[key], expected) << key;
            ++checked;
        } else if (f[0] == "FDECH" || f[0] == "FMUTH") {
            std::string key = f[0] + " " + f[1] + " " + f[2];
            const auto& got = group[key];
            EXPECT_EQ(std::to_string(got.size()), f[3]) << key;
            std::string joined;
            for (size_t i = 0; i < got.size(); ++i) joined += (i ? "\n" : "") + got[i];
            EXPECT_EQ(fnv(joined), f[4]) << key;
            ++checked;
        }
    }
    EXPECT_GT(checked, cases.size() * 3);
}
#endif

#if SEDSNET_FEATURE_FEC
/// Re-encodes a case's source frames (the multi-block wire, flushed at the end).
std::vector<Frame> encode(const Case& c) {
    FecEncoder enc(FecParams::make(c.k, c.r, 0));
    std::vector<Frame> wire;
    auto sink = [&](std::span<const uint8_t> b) -> Result<void> {
        wire.emplace_back(b.begin(), b.end());
        return Ok();
    };
    std::vector<Frame> sources;
    for (const auto& f : c.wire) {
        if (!is_repair(f)) sources.push_back(f);
    }
    for (const auto& f : sources) {
        wire.push_back(f);
        if (enc.protect(f, 0)) EXPECT_TRUE(enc.emit_repairs_split(c.mtu, sink).is_ok());
    }
    EXPECT_TRUE(enc.emit_repairs_split(c.mtu, sink).is_ok());
    return wire;
}

void check_encoding(const std::vector<Case>& cases) {
    for (const auto& c : cases) {
        auto wire = encode(c);
        EXPECT_EQ(hex_list(wire), hex_list(c.wire)) << c.name;
    }
}
#endif

std::vector<std::string> golden(const char* name) { return lines_of(test::read_file(test::data_path(name))); }

}  // namespace

TEST(FecGolden, ReedSolomonRepairsMatchUpstream) {
#if SEDSNET_FEATURE_FEC && !SEDSNET_FEC_XOR
    auto lines = golden("fec_golden_rs.txt");
    auto cases = cases_of(lines);
    ASSERT_EQ(cases.size(), 11u);
    for (const auto& line : lines) {
        auto f = split(line, ' ');
        if (f[0] == "FENC") {
            EXPECT_EQ(f[5], std::to_string(FEC_MAX_R));
        }
    }
    check_encoding(cases);
#else
    GTEST_SKIP() << "Reed-Solomon sender not built";
#endif
}

TEST(FecGolden, ReedSolomonRecoveryMatchesUpstream) {
#if SEDSNET_FEC_RX && !SEDSNET_FEC_XOR
    auto lines = golden("fec_golden_rs.txt");
    check_decoding(lines, cases_of(lines));
#else
    GTEST_SKIP() << "Reed-Solomon decoder not built";
#endif
}

TEST(FecGolden, XorRepairsMatchUpstream) {
#if SEDSNET_FEATURE_FEC && SEDSNET_FEC_XOR
    auto lines = golden("fec_golden_xor.txt");
    auto cases = cases_of(lines);
    ASSERT_EQ(cases.size(), 11u);
    check_encoding(cases);
#else
    GTEST_SKIP() << "XOR sender not built";
#endif
}

TEST(FecGolden, XorRecoveryMatchesUpstream) {
#if SEDSNET_FEC_RX && SEDSNET_FEC_XOR
    // XOR-encoded wire decoded by an XOR receiver.
    auto own = golden("fec_golden_xor.txt");
    check_decoding(own, cases_of(own));
    // Reed-Solomon wire (rows above 0 ignored) decoded by an XOR receiver.
    check_decoding(golden("fec_golden_xor_decode.txt"), cases_of(golden("fec_golden_rs.txt")));
#else
    GTEST_SKIP() << "XOR decoder not built";
#endif
}

TEST(FecGolden, CrossBindingFecLines) {
    auto rows = lines_of(test::read_file(test::fixture_path("cross_binding_vectors.txt")));
    size_t checked = 0;
    for (const auto& line : rows) {
        auto f = split(line, ' ');
        if (f[0] != "fec") continue;
        uint8_t k = static_cast<uint8_t>(std::stoul(f[1]));
        uint8_t r = static_cast<uint8_t>(std::stoul(f[2]));
        size_t mtu = std::stoul(f[3]);
        auto sources = unhex_list(f[4]);
        auto repairs = unhex_list(f[5]);
#if SEDSNET_FEATURE_FEC && !SEDSNET_FEC_XOR
        {
            FecEncoder enc(FecParams::make(k, r, 0));
            for (const auto& s : sources) enc.protect(s, 0);
            std::vector<Frame> out;
            ASSERT_TRUE(enc.emit_repairs_split(mtu, [&](std::span<const uint8_t> b) -> Result<void> {
                               out.emplace_back(b.begin(), b.end());
                               return Ok();
                           })
                            .is_ok());
            EXPECT_EQ(hex_list(out), f[5]) << line;
        }
#else
        (void)k;
        (void)mtu;
#endif
#if SEDSNET_FEC_RX
        // Lose every single source (and, with r >= 2, every pair): the
        // decoder rebuilds exactly the lost frames (an XOR receiver: every
        // single loss, from row 0).
        size_t n = sources.size();
        std::vector<std::vector<size_t>> pats;
        for (size_t i = 0; i < n; ++i) pats.push_back({i});
        if (r >= 2 && FEC_MAX_R >= 2) {
            for (size_t a = 0; a < n; ++a)
                for (size_t b = a + 1; b < n; ++b) pats.push_back({a, b});
        }
        for (const auto& lost : pats) {
            FecDecoder dec(0);
            for (size_t i = 0; i < n; ++i) {
                if (std::find(lost.begin(), lost.end(), i) == lost.end()) dec.accept_source(sources[i]);
            }
            std::vector<Frame> rebuilt;
            for (const auto& rep : repairs) {
                dec.accept_repair(rep, [&](std::span<const uint8_t> fr) { rebuilt.emplace_back(fr.begin(), fr.end()); });
            }
            std::sort(rebuilt.begin(), rebuilt.end());
            std::vector<Frame> expected;
            for (size_t i : lost) expected.push_back(sources[i]);
            std::sort(expected.begin(), expected.end());
            EXPECT_EQ(rebuilt, expected) << line << " lost " << lost.size();
        }
#endif
        ++checked;
    }
    EXPECT_EQ(checked, 4u);
}
