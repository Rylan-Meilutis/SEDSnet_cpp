// Golden bytes and decode outcomes from upstream sedsnet 11.0.0 for the
// side transport (chunks, FULL / COMPACT frames, header templates), the
// side peeker, compact bundles, delta batches and lz-lite.
//
// tests/unit/data/side_bundle_golden.txt was produced by the scratch-only
// Rust test tests/unit/data/side_bundle_golden_generator.rs (see its header
// for how to regenerate) on a copy of upstream at commit 6b8f12a, with
// `--features batch-zstd`. Inputs are taken from the file where upstream
// builds them with process-global state (packet nonces, discovery
// builders); decode-side tests mutate the golden bytes, so encoder
// differences (zstd) cannot mask decoder differences.
//
// zstd: the golden zstd-coded batches come from an upstream build whose
// zstd release may differ from the one linked here, so they may differ byte
// for byte. Those are checked for decode equality both ways; the number of
// byte-identical zstd batches is printed.
#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <unordered_map>

#include "side_peek.hpp"
#include "side_transport.hpp"
#include "side_transport/frame.hpp"
#include "side_transport/template.hpp"
#include "side_transport/tx_progress.hpp"
#include "side_transport_test_support.hpp"
#include "wire_bundle.hpp"
#if SEDSNET_FEATURE_BATCH_DELTA
#include "wire_bundle/batch.hpp"
#include "wire_bundle/lz_lite.hpp"
#endif

namespace {

using namespace sedsnet;
using namespace sedsnet::side_transport;
using sedsnet::test::Bytes;
using sedsnet::test::fix_crc;
using sedsnet::test::hex;
using sedsnet::test::unhex;

const std::unordered_map<std::string, std::string>& golden() {
    static const auto map = [] {
        std::unordered_map<std::string, std::string> m;
        std::string text = test::read_file(test::data_path("side_bundle_golden.txt"));
        size_t pos = 0;
        while (pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            std::string line = text.substr(pos, end - pos);
            pos = end + 1;
            size_t sp = line.find(' ');
            if (sp == std::string::npos) continue;
            m.emplace(line.substr(0, sp), line.substr(sp + 1));
        }
        return m;
    }();
    return map;
}

const std::string& G(const std::string& key) {
    static const std::string missing = "<missing>";
    auto it = golden().find(key);
    if (it == golden().end()) {
        ADD_FAILURE() << "golden key missing: " << key;
        return missing;
    }
    return it->second;
}

Bytes GB(const std::string& key) { return unhex(G(key)); }

uint64_t fnv(const std::vector<Bytes>& frames) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](uint8_t b) {
        h ^= b;
        h *= 0x100000001b3ull;
    };
    for (const auto& f : frames) {
        uint32_t n = static_cast<uint32_t>(f.size());
        for (int i = 0; i < 4; ++i) mix(static_cast<uint8_t>(n >> (8 * i)));
        for (uint8_t b : f) mix(b);
    }
    return h;
}

std::string hex64(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string outcome(const Result<size_t>& r, const std::vector<Bytes>& frames) {
    if (r.is_ok()) return "ok:" + std::to_string(r.value()) + ":" + hex64(fnv(frames));
    return "err:" + r.error().to_string();
}

template <class Unpack>
std::string decode_outcome(std::span<const uint8_t> bytes, Unpack&& unpack) {
    std::vector<Bytes> frames;
    auto each = [&](std::span<const uint8_t> f) -> Result<void> {
        frames.emplace_back(f.begin(), f.end());
        return Ok();
    };
    auto r = unpack(bytes, each);
    return outcome(r, frames);
}

std::string bundle_outcome(std::span<const uint8_t> bytes) {
    return decode_outcome(bytes, [](auto b, auto& each) { return wire_bundle::unpack_bundle(b, each); });
}

template <class T>
std::string debug_opt(const std::optional<T>& v) {
    if (!v) return "None";
    return "Some(" + std::to_string(+*v) + ")";
}

std::string err_or(const TelemetryError& e) { return "err:" + e.to_string(); }

void ensure_types() {
    using test::radio_type;
    struct T {
        const char* key;
        const char* name;
        MessageElement el;
        ReliableMode mode;
    };
    const T types[] = {
        {"type.imu", "GOLD_SB_IMU", test::f32s(6), ReliableMode::None},
        {"type.baro", "GOLD_SB_BARO", test::f32s(3), ReliableMode::None},
        {"type.gps", "GOLD_SB_GPS", test::f32s(3), ReliableMode::Ordered},
        {"type.battery", "GOLD_SB_BATTERY", test::f32s(1), ReliableMode::Ordered},
        {"type.blob", "GOLD_SB_BLOB", test::binary_element(), ReliableMode::None},
    };
    for (const auto& t : types) {
        DataType ty = radio_type(t.name, t.el, t.mode);
        EXPECT_EQ(std::to_string(ty.as_u32()), G(t.key)) << t.name;
    }
    EXPECT_EQ(std::to_string(DataEndpoint::named("RADIO").as_u32()), G("ep.radio"));
}

Bytes noise(uint32_t seed, size_t n) {
    Bytes out;
    uint32_t x = seed;
    for (size_t i = 0; i < n; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        out.push_back(static_cast<uint8_t>(x));
    }
    return out;
}

// ------------------------------------------------------------ side transport

TEST(SideBundleGolden, ChunkLayouts) {
    const std::pair<size_t, size_t> cases[] = {{1, 12},    {3000, 1024}, {2000, 64},  {100000, 64},
                                               {1053, 192}, {4096, 110}, {4096, 128}, {0, 9}};
    for (auto [len, max] : cases) {
        auto r = chunk_layout(len, max);
        std::string got = r.is_ok() ? std::to_string(r.value().first) + "," + std::to_string(r.value().second) + "," +
                                          std::to_string(chunk_wire_overhead(r.value().second))
                                    : err_or(r.error());
        EXPECT_EQ(got, G("layout." + std::to_string(len) + "." + std::to_string(max)));
    }
}

TEST(SideBundleGolden, ChunkSequencesMatchUpstream) {
    auto p1 = Packet::make(DataType::DISCOVERY_SCHEMA, std::span<const DataEndpoint>(&DataEndpoint::DISCOVERY, 1), "GB",
                           1767225607518ull, test::shared(noise(0x5EED1234u, 900)));
    ASSERT_TRUE(p1.is_ok());
    Packet packet = std::move(p1).value().with_nonce(42);
    auto raw = wire_format::pack_packet(packet);
    ASSERT_EQ(hex(raw.span()), G("p1.raw"));
    const uint8_t gb[] = {'G', 'B'};
    for (size_t max : {24, 32, 64, 110, 128, 192, 1024, 4096}) {
        std::string k = "split." + std::to_string(max);
        auto frames = SideTransportFrames::split(shared_bytes::convert<SharedBytes>(raw), max, gb);
        ASSERT_TRUE(frames.is_ok());
        EXPECT_EQ(std::to_string(frames.value().progress_key()), G(k + ".key"));
        EXPECT_EQ(std::to_string(frames.value().wire_len()), G(k + ".wire_len"));
        std::vector<Bytes> all;
        while (auto f = frames.value().next()) all.push_back(f->to_vec());
        ASSERT_EQ(std::to_string(all.size()), G(k + ".n"));
        for (size_t i = 0; i < all.size(); ++i) EXPECT_EQ(hex(all[i]), G(k + "." + std::to_string(i))) << k << " " << i;

        std::vector<Bytes> chunks;
        size_t next = 0;
        auto r = send_packet_chunks(packet, max, gb, next, [&](std::span<const uint8_t> c) -> Result<void> {
            chunks.emplace_back(c.begin(), c.end());
            return Ok();
        });
        std::string ret = r.is_ok() ? std::to_string(std::get<0>(r.value())) + "," +
                                          std::to_string(std::get<1>(r.value())) + "," +
                                          std::to_string(std::get<2>(r.value()))
                                    : err_or(r.error());
        EXPECT_EQ(ret, G("spc." + std::to_string(max) + ".ret"));
        EXPECT_EQ(hex64(fnv(chunks)), G("spc." + std::to_string(max) + ".fnv"));
    }
    EXPECT_EQ(std::to_string(canonical_packet_progress_key(0x123456789ABCDEF0ull, 110)), G("progress.canonical"));
    EXPECT_EQ(std::to_string(SideTransportFrames::single(shared_bytes::convert<SharedBytes>(raw)).progress_key()), G("single.key"));
}

TEST(SideBundleGolden, TemplatesFullAndCompactFrames) {
    ensure_types();
    const uint64_t ts0 = 1767225607518ull;
    for (const char* name : {"nonce", "plain", "epoch", "list", "contract", "origin", "ack", "sized"}) {
        std::string n = name;
        Bytes raw = GB("canon." + n);
        auto parts = extract_side_header_template(raw);
        if (parts.is_err()) {
            EXPECT_EQ(err_or(parts.error()), G("tmpl." + n));
            continue;
        }
        const auto& t = parts.value().template_;
        auto dt = t.data_type();
        std::string got = hex64(t.hash) + "," + std::to_string(t.base_flags) + "," + hex(t.header()) + "," +
                          debug_opt(t.source_address()) + "," +
                          (dt ? "Some(" + std::to_string(dt->as_u32()) + ")" : std::string("None")) + "," +
                          (t.is_ack() ? "true" : "false") + "," +
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
                          (t.has_target_contract() ? "true" : "false");
#else
                          G("tmpl." + n).substr(G("tmpl." + n).rfind(',') + 1);
#endif
        EXPECT_EQ(got, G("tmpl." + n));
        const std::tuple<uint32_t, uint8_t, int64_t> fulls[] = {
            {3, 5, -40}, {1, 0, 0}, {300, 7, 123456}, {0x1FFFFFFF, 2, INT64_MIN / 4}};
        for (auto [id, gen, delta] : fulls) {
            auto full = encode_full_frame(raw, id, gen, delta);
            std::string key = "full." + n + "." + std::to_string(id) + "." + std::to_string(gen);
            EXPECT_EQ(hex(full.span()), G(key)) << key;
            auto back = decode_full_frame(full.span());
            ASSERT_TRUE(back.is_ok()) << key;
            EXPECT_EQ(std::get<0>(back.value()), id);
            EXPECT_EQ(std::get<1>(back.value()), gen);
            EXPECT_EQ(std::get<2>(back.value()), delta);
            EXPECT_EQ(std::get<3>(back.value()).to_vec(), raw);
        }
        auto view = extract_side_header_template_view(raw).value();
        const std::tuple<uint32_t, uint8_t, uint64_t> compacts[] = {
            {1, 6, ts0}, {300, 7, ts0 + 100}, {2, 0, ts0 - 5000000}};
        for (auto [id, gen, base] : compacts) {
            auto head = compact_frame_head(view, id, gen, base);
            auto c = frame_with_crc_from_parts({head.as_slice(), view.payload});
            std::string key = "compact." + n + "." + std::to_string(id);
            EXPECT_EQ(hex(c.span()), G(key)) << key;
            auto idgen = template_id_and_gen(c.span());
            ASSERT_TRUE(idgen.is_ok());
            auto back = reconstruct_side_compact_frame(t, c.span(), std::get<2>(idgen.value()), base);
            EXPECT_EQ(back.is_ok() ? hex(back.value().span()) : err_or(back.error()), G(key + ".back")) << key;
        }
    }
}

TEST(SideBundleGolden, MutatedSideFramesDecodeLikeUpstream) {
    ensure_types();
    const uint64_t ts0 = 1767225607518ull;
    Bytes full = GB("mut.full.base");
    Bytes compact = GB("mut.compact.base");
    Bytes chunk = GB("mut.chunk.base");
    auto tmpl = extract_side_header_template(GB("canon.nonce")).value().template_;
    for (size_t i = 0; i + 4 < full.size(); ++i) {
        for (uint8_t x : {0x01, 0x40, 0xFF}) {
            Bytes b = full;
            b[i] ^= x;
            b = fix_crc(b);
            auto r = decode_full_frame(b);
            std::string got = r.is_ok() ? "ok:" + std::to_string(std::get<0>(r.value())) + ":" +
                                              std::to_string(std::get<1>(r.value())) + ":" +
                                              std::to_string(std::get<2>(r.value())) + ":" +
                                              hex(std::get<3>(r.value()).span())
                                        : err_or(r.error());
            EXPECT_EQ(got, G("mut.full." + std::to_string(i) + "." + std::to_string(x)));
        }
    }
    for (size_t i = 0; i + 4 < compact.size(); ++i) {
        for (uint8_t x : {0x01, 0x40, 0xFF}) {
            Bytes b = compact;
            b[i] ^= x;
            b = fix_crc(b);
            std::string got;
            auto crc = check_frame_crc(b);
            if (crc.is_err()) {
                got = err_or(crc.error());
            } else {
                auto idgen = template_id_and_gen(b);
                if (idgen.is_err()) {
                    got = err_or(idgen.error());
                } else {
                    auto [id, gen, off] = idgen.value();
                    auto f = reconstruct_side_compact_frame(tmpl, b, off, ts0);
                    got = f.is_ok() ? "ok:" + std::to_string(id) + ":" + std::to_string(gen) + ":" + hex(f.value().span())
                                    : err_or(f.error());
                }
            }
            EXPECT_EQ(got, G("mut.compact." + std::to_string(i) + "." + std::to_string(x)));
        }
    }
    auto chunk_outcome = [](const Bytes& b) {
        auto body = checked_chunk_body(b);
        if (body.is_err()) return err_or(body.error());
        auto h = parse_chunk_header(body.value());
        if (h.is_err()) return err_or(h.error());
        auto [t, i, n, len] = h.value();
        return "ok:" + std::to_string(t) + ":" + std::to_string(i) + ":" + std::to_string(n) + ":" + std::to_string(len);
    };
    for (size_t i = 0; i < std::min<size_t>(chunk.size(), 12); ++i) {
        for (uint8_t x : {0x01, 0x40, 0xFF}) {
            Bytes b = chunk;
            b[i] ^= x;
            EXPECT_EQ(chunk_outcome(fix_crc(b)), G("mut.chunk." + std::to_string(i) + "." + std::to_string(x)));
        }
    }
    for (size_t cut = 0; cut < chunk.size(); ++cut) {
        Bytes b(chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(cut));
        EXPECT_EQ(chunk_outcome(fix_crc(b)), G("cut.chunk." + std::to_string(cut)));
    }
}

TEST(SideBundleGolden, PeekerClassifiesLikeUpstream) {
    ensure_types();
    for (bool header_templates : {true, false}) {
        auto peeker = side_peek::SideFramePeeker::make(header_templates);
        for (size_t i = 0;; ++i) {
            auto it = golden().find("peek.seq." + std::to_string(i));
            if (it == golden().end()) {
                EXPECT_GT(i, 10u);
                break;
            }
            Bytes f = unhex(it->second);
            auto info = peeker.peek(f);
            std::string got = "none";
            if (info) {
                const char* kinds[] = {"canonical", "full", "compact", "chunk"};
                got = std::to_string(info->ty.as_u32()) + ":" + kinds[static_cast<int>(info->kind)] + ":" +
                      debug_opt(info->reliable_flags);
            }
            EXPECT_EQ(got, G("peek." + std::to_string(int(header_templates)) + "." + std::to_string(i))) << i;
            auto ty = side_peek::peek_side_frame_type(f);
            EXPECT_EQ(ty ? "Some(" + std::to_string(ty->as_u32()) + ")" : std::string("None"),
                      G("peektype." + std::to_string(i)));
        }
    }
}

// ------------------------------------------------------------ bundles

std::vector<Bytes> golden_frames(const std::string& prefix, size_t n) {
    std::vector<Bytes> out;
    for (size_t i = 0; i < n; ++i) out.push_back(GB(prefix + std::to_string(i)));
    return out;
}

constexpr std::string_view NODES[] = {"GS", "RRLS", "RF", "FC", "PB", "AB", "VB", "GB", "DAQ"};

struct NodeTableReset {
    ~NodeTableReset() { wire_bundle::set_node_table({}); }
};

TEST(SideBundleGolden, BundlesMatchUpstream) {
    ensure_types();
    NodeTableReset reset;
    wire_bundle::set_node_table({});
    size_t n = std::stoul(G("bundle.n"));
    auto frames = golden_frames("bundle.frame.", n);
    for (size_t i = 0; i < n; ++i)
        EXPECT_EQ(wire_bundle::frame_bundleable(frames[i]) ? "true" : "false", G("bundle.ok." + std::to_string(i)));
    for (size_t k = 1; k <= n; ++k) {
        auto refs = test::spans(frames, k);
        auto b = wire_bundle::pack_bundle(refs);
        ASSERT_TRUE(b.is_ok());
        EXPECT_EQ(hex(b.value()), G("bundle.pack." + std::to_string(k))) << k;
        auto back = wire_bundle::unpack_bundle_frames(b.value());
        ASSERT_TRUE(back.is_ok());
        EXPECT_EQ(back.value(), std::vector<Bytes>(frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(k)));
    }
    for (size_t i = 0; i < n; ++i) {
        std::span<const uint8_t> one[] = {frames[i]};
        EXPECT_EQ(hex(wire_bundle::pack_bundle(one).value()), G("bundle.one." + std::to_string(i)));
    }
    const std::pair<size_t, bool> writers[] = {{64, false}, {200, true}, {1000, true}, {100000, true}};
    for (auto [budget, rc] : writers) {
        auto w = wire_bundle::BundleWriter::make(budget, rc);
        std::string costs;
        for (const auto& f : frames) {
            auto c = w.cost(f);
            if (!costs.empty()) costs += ",";
            costs += c.is_ok() ? std::to_string(c.value()) : "-1";
            if (!w.try_push(f).value()) break;
        }
        size_t count = w.count();
        auto b = std::move(w).finish();
        std::string got = std::to_string(count) + ":" + costs + ":" + (b ? hex(*b) : std::string("none"));
        EXPECT_EQ(got, G("bundle.writer." + std::to_string(budget) + "." + std::to_string(int(rc))));
    }
    auto w = wire_bundle::BundleWriter::make(SIZE_MAX, true);
    for (const auto& f : frames) ASSERT_TRUE(w.try_push(f).value());
    EXPECT_EQ(hex(*std::move(w).finish()), G("bundle.rc"));
}

TEST(SideBundleGolden, MutatedBundlesDecodeLikeUpstream) {
    ensure_types();
    NodeTableReset reset;
    wire_bundle::set_node_table({});
    size_t n = std::stoul(G("bundle.n"));
    auto frames = golden_frames("bundle.frame.", n);
    Bytes plain = GB("bundle.pack." + std::to_string(n));
    Bytes rc = GB("bundle.rc");
    for (auto [name, base] : {std::pair<std::string, Bytes*>{"plain", &plain}, {"rc", &rc}}) {
        for (size_t i = 0; i < base->size(); ++i) {
            for (uint8_t x : {0x01, 0x80}) {
                Bytes b = *base;
                b[i] ^= x;
                std::string k = name + "." + std::to_string(i) + "." + std::to_string(x);
                EXPECT_EQ(bundle_outcome(b), G("bmut." + k)) << k;
                EXPECT_EQ(bundle_outcome(fix_crc(b)), G("bmutfix." + k)) << k;
            }
        }
        for (size_t cut = 0; cut < base->size(); ++cut)
            EXPECT_EQ(bundle_outcome(std::span<const uint8_t>(base->data(), cut)),
                      G("bcut." + name + "." + std::to_string(cut)));
    }
    // Fuzz behind a valid CRC (same generator as upstream's).
    Bytes body(plain.begin(), plain.end() - 4);
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    for (uint32_t round = 0; round < 2000; ++round) {
        Bytes b;
        switch (round % 4) {
            case 0: {
                b = body;
                uint64_t times = 1 + next() % 4;
                for (uint64_t t = 0; t < times; ++t) {
                    size_t i = static_cast<size_t>(next()) % b.size();
                    b[i] = static_cast<uint8_t>(next());
                }
                break;
            }
            case 1: {
                b = body;
                size_t i = 1 + static_cast<size_t>(next()) % (b.size() - 1);
                size_t k = static_cast<size_t>(next()) % 8;
                if ((next() & 1) == 0) {
                    b.erase(b.begin() + static_cast<std::ptrdiff_t>(i),
                            b.begin() + static_cast<std::ptrdiff_t>(std::min(i + k, b.size())));
                } else {
                    for (size_t j = 0; j < k; ++j) b.insert(b.begin() + static_cast<std::ptrdiff_t>(i), static_cast<uint8_t>(next()));
                }
                break;
            }
            default: {
                size_t len = static_cast<size_t>(next()) % 96;
                b.push_back(wire_bundle::BUNDLE_MARKER);
                for (size_t j = 0; j < len; ++j) b.push_back(static_cast<uint8_t>(next()));
            }
        }
        b.insert(b.end(), {0, 0, 0, 0});
        b = fix_crc(b);
        EXPECT_EQ(hex64(fnv({b})) + ":" + bundle_outcome(b), G("bfuzz." + std::to_string(round))) << round;
    }
}

TEST(SideBundleGolden, NodeTableBundlesMatchUpstream) {
    ensure_types();
    NodeTableReset reset;
    wire_bundle::set_node_table(NODES);
    auto tf = golden_frames("table.frame.", 5);
    auto tb = wire_bundle::pack_bundle(test::spans(tf));
    ASSERT_TRUE(tb.is_ok());
    EXPECT_EQ(hex(tb.value()), G("table.pack"));
    EXPECT_EQ(wire_bundle::unpack_bundle_frames(tb.value()).value(), tf);
    size_t n = std::stoul(G("bundle.n"));
    auto frames = golden_frames("bundle.frame.", n);
    EXPECT_EQ(hex(wire_bundle::pack_bundle(test::spans(frames)).value()), G("table.pack.all"));
    auto w = wire_bundle::BundleWriter::make(SIZE_MAX, true);
    for (const auto& f : tf) ASSERT_TRUE(w.try_push(f).value());
    EXPECT_EQ(hex(*std::move(w).finish()), G("table.rc"));
    Bytes golden_tb = GB("table.pack");
    for (size_t i = 0; i < golden_tb.size(); ++i) {
        Bytes b = golden_tb;
        b[i] ^= 0x01;
        EXPECT_EQ(bundle_outcome(fix_crc(b)), G("tmut." + std::to_string(i))) << i;
    }
    wire_bundle::set_node_table(std::span<const std::string_view>(NODES, 3));
    EXPECT_EQ(bundle_outcome(golden_tb), G("table.short.decode"));
    wire_bundle::set_node_table({});
    EXPECT_EQ(bundle_outcome(golden_tb), G("table.none.decode"));
    EXPECT_EQ(debug_opt(wire_bundle::frame_priority(tf[3])), G("table.priority"));
}

// ------------------------------------------------------------ batches

#if SEDSNET_FEATURE_BATCH_DELTA
using namespace sedsnet::wire_bundle::batch;
namespace lz_lite = sedsnet::wire_bundle::lz_lite;

std::string batch_outcome(std::span<const uint8_t> bytes) {
    return decode_outcome(bytes, [](auto b, auto& each) { return unpack_batch(b, each); });
}

std::vector<std::pair<std::string, BatchOptions>> opts_list() {
    std::vector<std::pair<std::string, BatchOptions>> v;
    for (auto [cname, codec] : {std::pair<const char*, OuterCodec>{"none", OuterCodec::None},
                                {"lz", OuterCodec::LzLite},
                                {"zstd", OuterCodec::Zstd}}) {
        for (bool gc : {false, true}) {
            BatchOptions o;
            o.codec = codec;
            o.group_crc = gc;
            v.emplace_back(std::string(cname) + "." + std::to_string(int(gc)), o);
        }
    }
    return v;
}

/// A zstd-coded batch (bflags codec 0x08).
bool zstd_coded(const Bytes& b) { return b.size() > 1 && (b[1] & CODEC_MASK) == 0x08; }

TEST(SideBundleGolden, BatchesMatchUpstream) {
    ensure_types();
    NodeTableReset reset;
    wire_bundle::set_node_table({});
    size_t n = std::stoul(G("batch.n"));
    auto frames = golden_frames("batch.frame.", n);
    size_t zstd_total = 0, zstd_same = 0;
    for (const auto& [name, opts] : opts_list()) {
        for (size_t k = 1; k <= n; ++k) {
            auto b = pack_batch(test::spans(frames, k), opts);
            ASSERT_TRUE(b.is_ok());
            std::string key = name + "." + std::to_string(k);
            Bytes want = GB("batch.pack." + key);
            bool zstd = zstd_coded(want) || zstd_coded(b.value());
            if (zstd) {
                zstd_total += 1;
                if (b.value() == want) zstd_same += 1;
            } else {
                EXPECT_EQ(hex(b.value()), hex(want)) << key;
            }
            // Ours and upstream's decode to the same frames.
            EXPECT_EQ(batch_outcome(b.value()), G("batch.unpack." + key)) << key;
            EXPECT_EQ(batch_outcome(want), G("batch.unpack." + key)) << key;
        }
    }
#if SEDSNET_FEATURE_BATCH_ZSTD
    std::printf("[ zstd ] %zu of %zu zstd-coded batches byte-identical to upstream\n", zstd_same,
                zstd_total);
#endif
    auto refs = test::spans(frames);
    {
        BatchOptions o;
        o.max_raw_bytes = 120;
        auto w = BatchWriter::make(o);
        std::string pushed;
        for (auto f : refs) {
            if (!pushed.empty()) pushed += ",";
            pushed += w.try_push(f).value() ? "true" : "false";
        }
        EXPECT_EQ(pushed + ":" + std::to_string(w.raw_len()) + ":" + hex(*w.finish()), G("batch.budget120"));
    }
    {
        auto w = BatchWriter::make(BatchOptions{});
        for (size_t i = 0; i < 20; ++i) ASSERT_TRUE(w.try_push(refs[i]).value());
        EXPECT_EQ(hex(*w.encode(OuterCodec::LzLite)), G("batch.encode.lz"));
        EXPECT_EQ(hex(*w.encode(OuterCodec::None)), G("batch.encode.none"));
        // heap_bytes sums buffer capacities, whose growth policy differs
        // between Rust's Vec and std::vector: not compared byte for byte.
        EXPECT_GT(w.heap_bytes(), 0u);
    }
    {
        std::vector<Bytes> big;
        for (uint64_t i = 0; i < 64; ++i) {
            auto p = test::radio_packet(DataType::named("GOLD_SB_BLOB"), "FC", 1767225607518ull + i * 10,
                                        noise(0x2545F491u, 2000), 0);
            big.push_back(wire_format::pack_packet(p).to_vec());
        }
        BatchOptions o;
        o.node_table = false;
        auto w = BatchWriter::make(o);
        size_t pushed = 0;
        for (const auto& f : big) {
            if (!w.try_push(f).value()) break;
            pushed += 1;
        }
        EXPECT_EQ(std::to_string(pushed) + ":" + hex(*w.finish()), G("batch.bound"));
        auto u = BatchWriter::make(o).unbounded();
        for (const auto& f : big) ASSERT_TRUE(u.try_push(f).value());
        auto bomb = *u.finish();
        EXPECT_EQ(hex(bomb), G("batch.bomb"));
        EXPECT_EQ(batch_outcome(GB("batch.bomb")), G("batch.bomb.decode"));
    }
    wire_bundle::set_node_table(NODES);
    auto tb = pack_batch(refs, BatchOptions{});
    EXPECT_EQ(hex(tb.value()), G("batch.table"));
    EXPECT_EQ(batch_outcome(GB("batch.table")), G("batch.table.decode"));
    wire_bundle::set_node_table({});
    EXPECT_EQ(batch_outcome(GB("batch.table")), G("batch.table.none.decode"));
}

TEST(SideBundleGolden, MutatedBatchesDecodeLikeUpstream) {
    ensure_types();
    NodeTableReset reset;
    wire_bundle::set_node_table({});
    size_t n = std::stoul(G("batch.n"));
    for (const auto& [name, opts] : opts_list()) {
        (void)opts;
        // Upstream's batch bytes: decoder behaviour is compared on the same input.
        Bytes base = GB("batch.pack." + name + "." + std::to_string(n));
        for (size_t i = 0; i < base.size(); ++i) {
            Bytes m = base;
            m[i] ^= 0x20;
            std::string k = name + "." + std::to_string(i);
            EXPECT_EQ(batch_outcome(m), G("btmut." + k)) << k;
            EXPECT_EQ(batch_outcome(fix_crc(m)), G("btmutfix." + k)) << k;
        }
        uint32_t seed = 0x9E3779B9u;
        auto rnd = [&] {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            return seed;
        };
        for (int k = 0; k < 600; ++k) {
            Bytes b = base;
            uint32_t times = rnd() % 4 + 1;
            for (uint32_t t = 0; t < times; ++t) {
                size_t i = rnd() % b.size();
                b[i] = static_cast<uint8_t>(rnd());
            }
            if (rnd() % 5 == 0) b.resize(rnd() % b.size());
            if (rnd() % 2 == 0 && b.size() > 4) b = fix_crc(b);
            std::string key = "btfuzz." + name + "." + std::to_string(k);
            EXPECT_EQ(hex64(fnv({b})) + ":" + batch_outcome(b), G(key)) << key;
        }
    }
}

TEST(SideBundleGolden, LzLiteStreamsMatchUpstream) {
    auto frames = golden_frames("batch.frame.", std::stoul(G("batch.n")));
    wire_bundle::set_node_table({});
    Bytes long_input;
    for (uint32_t i = 0; i < 5000; ++i) long_input.push_back(static_cast<uint8_t>(i % 7 + i / 300));
    const std::pair<const char*, Bytes> inputs[] = {
        {"empty", {}},
        {"one", {1}},
        {"two", {1, 2}},
        {"abc", Bytes{'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c'}},
        {"run", Bytes(300, 7)},
        {"noise", noise(0x12345678u, 1000)},
        {"body", pack_batch(test::spans(frames), BatchOptions{}).value()},
        {"long", long_input},
    };
    for (const auto& [name, input] : inputs) {
        Bytes c;
        lz_lite::compress(input, c);
        EXPECT_EQ(hex(c), G(std::string("lz.c.") + name)) << name;
        Bytes d;
        ASSERT_TRUE(lz_lite::decompress(c, input.size(), d));
        EXPECT_EQ(d, input);
    }
    Bytes d;
    uint32_t x = 99;
    for (int k = 0; k < 2000; ++k) {
        Bytes junk;
        uint32_t len = x % 40;
        for (uint32_t j = 0; j < len; ++j) {
            x = x * 1103515245u + 12345u;
            junk.push_back(static_cast<uint8_t>(x >> 16));
        }
        size_t raw = x % 200;
        bool ok = lz_lite::decompress(junk, raw, d);
        EXPECT_EQ(ok ? "ok:" + hex(d) : std::string("none"), G("lz.d." + std::to_string(k))) << k;
    }
}
#endif

}  // namespace
