// Port of src/fec/tests.rs (upstream `#[cfg(all(test, feature = "fec"))]`)
// plus the decoder-only checks an XOR receive-only build can run.
#include <gtest/gtest.h>

#include <algorithm>

#include "crc32.hpp"
#include "fec.hpp"
#include "macros.hpp"

using namespace sedsnet;
using namespace sedsnet::fec;

using Frame = std::vector<uint8_t>;

namespace {

Frame frame(uint32_t seed, size_t len) {
    Frame f(len);
    for (size_t i = 0; i < len; ++i) {
        f[i] = static_cast<uint8_t>((seed * 2654435761u + static_cast<uint32_t>(i) * 7919u) >> 8);
    }
    f[0] &= 0x1F;  // never a marker byte
    push_le<uint32_t>(f, crc32::crc32(f));
    return f;
}

bool contains(const std::vector<Frame>& v, const Frame& f) { return std::find(v.begin(), v.end(), f) != v.end(); }

#if SEDSNET_FEC_RX
std::pair<std::vector<Frame>, FecDecoder> decode(uint8_t window, const std::vector<Frame>& wire,
                                                 const std::vector<size_t>& lost) {
    FecDecoder dec(window);
    std::vector<Frame> got;
    for (size_t n = 0; n < wire.size(); ++n) {
        if (std::find(lost.begin(), lost.end(), n) != lost.end()) continue;
        const Frame& f = wire[n];
        if (is_repair(f)) {
            dec.accept_repair(f, [&](std::span<const uint8_t> r) { got.emplace_back(r.begin(), r.end()); });
        } else {
            dec.accept_source(f);
            got.push_back(f);
        }
    }
    return {std::move(got), std::move(dec)};
}
#endif

}  // namespace

TEST(Fec, AdaptivePolicyHasHysteresis) {
    EXPECT_EQ(adapt_repairs(1, 1, std::nullopt), 1);
    EXPECT_EQ(adapt_repairs(1, 1, 10), 0);
    EXPECT_EQ(adapt_repairs(1, 0, 25), 0) << "stays off until 3 %";
    EXPECT_EQ(adapt_repairs(1, 0, 30), 1);
    EXPECT_EQ(adapt_repairs(1, 1, 25), 1);
    EXPECT_EQ(adapt_repairs(0, 0, 200), 0) << "never above the base 0";
    EXPECT_EQ(adapt_repairs(1, 1, 400), 0) << "saturated: ARQ only";
    EXPECT_EQ(adapt_repairs(1, 0, 320), 0) << "stays off until 30 %";
    EXPECT_EQ(adapt_repairs(1, 0, 290), std::min<uint8_t>(FEC_MAX_R, 2));
    if (FEC_MAX_R > 1) {
        EXPECT_EQ(adapt_repairs(1, 1, 150), 2);
        EXPECT_EQ(adapt_repairs(1, 2, 130), 2) << "keeps the extra repair to 12 %";
        EXPECT_EQ(adapt_repairs(1, 2, 110), 1);
    } else {
        EXPECT_EQ(adapt_repairs(1, 1, 300), 1);
    }
}

TEST(Fec, AutoParametersResolve) {
    EXPECT_EQ(FecParams(), FecParams::AUTO);
    EXPECT_TRUE(FecParams::AUTO.is_auto() && FecParams::AUTO.validate());
    EXPECT_TRUE(!FecParams::OFF.sends_repairs() && !FecParams::RADIO.is_auto());
    EXPECT_EQ(FecParams::for_link(0, true), FecParams::RADIO);
    auto ip = FecParams::for_link(0, false);
    EXPECT_EQ(ip.k, FEC_LINK_MAX_K);
    EXPECT_EQ(ip.r, 1);
    EXPECT_EQ(ip.flush_ms, FEC_LINK_FLUSH_MS);
    EXPECT_TRUE(ip.adaptive);
    EXPECT_EQ(FecParams::for_link(64, false).k, 16);
    EXPECT_EQ(FecParams::for_link(48, false).k, 13);
    EXPECT_EQ(FecParams::for_link(32, false).k, 5);
    EXPECT_EQ(FecParams::for_link(29, false).k, FEC_LINK_MIN_K);
    EXPECT_EQ(FecParams::for_link(28, false), FecParams::OFF);
    EXPECT_EQ(FecParams::for_link(8, false), FecParams::OFF) << "classic CAN";
    FecParams with = FecParams::AUTO;
    with.flush_ms = 30;
    with.window = 24;
    auto p = with.resolve(64, false);
    EXPECT_EQ(p.k, 16);
    EXPECT_EQ(p.r, 1);
    EXPECT_EQ(p.flush_ms, 30u);
    EXPECT_EQ(p.window, 24);
    EXPECT_EQ(FecParams::AUTO.resolve(8, false), FecParams::OFF);
    auto fixed = FecParams::make(4, 1, 0);
    EXPECT_EQ(fixed.resolve(8, false), fixed);
    EXPECT_TRUE(is_repair(std::vector<uint8_t>{0x68}));
    EXPECT_TRUE(is_repair(std::vector<uint8_t>{0x69, 1}));
    EXPECT_FALSE(is_repair(std::vector<uint8_t>{}));
    EXPECT_FALSE(is_repair(std::vector<uint8_t>{0x6A}));
}

#if SEDSNET_FEATURE_FEC

namespace {

std::vector<Frame> encode_split(FecParams params, size_t mtu, const std::vector<Frame>& frames) {
    FecEncoder enc(params);
    std::vector<Frame> wire;
    auto push = [&] {
        auto r = enc.emit_repairs_split(mtu, [&](std::span<const uint8_t> b) -> Result<void> {
            wire.emplace_back(b.begin(), b.end());
            return Ok();
        });
        ASSERT_TRUE(r.is_ok());
    };
    for (const auto& f : frames) {
        wire.push_back(f);
        if (enc.protect(f, 0)) push();
    }
    push();
    return wire;
}

std::vector<Frame> encode(FecParams params, const std::vector<Frame>& frames) { return encode_split(params, 0, frames); }

std::vector<Frame> frames_of(size_t n, uint32_t seed0, size_t len0, size_t step) {
    std::vector<Frame> v;
    for (size_t s = 0; s < n; ++s) v.push_back(frame(seed0 + static_cast<uint32_t>(s), len0 + step * s));
    return v;
}

uint32_t probes(uint8_t k, uint32_t nframes, uint64_t gap_ms) {
    FecEncoder enc(FecParams::make(k, 1, 0).with_adaptive(true));
    enc.set_active_repairs(0);
    uint32_t repairs = 0;
    for (uint32_t i = 0; i < nframes; ++i) {
        if (enc.protect(frame(i, 30), static_cast<uint64_t>(i) * gap_ms)) {
            auto r = enc.emit_repairs([&](std::span<const uint8_t>) -> Result<void> {
                repairs += 1;
                return Ok();
            });
            EXPECT_TRUE(r.is_ok());
        }
    }
    return repairs;
}

}  // namespace

TEST(Fec, XorParityRecoversOneLossOfVariableLengthFrames) {
    std::vector<Frame> frames;
    for (uint32_t s = 0; s < 8; ++s) frames.push_back(frame(s, 10 + 13 * s));
    auto wire = encode(FecParams::make(8, 1, 0), frames);
    ASSERT_EQ(wire.size(), 9u);
    for (size_t lost = 0; lost < 8; ++lost) {
        auto [got, dec] = decode(8, wire, {lost});
        EXPECT_EQ(dec.recovered(), 1u);
        EXPECT_TRUE(contains(got, frames[lost]));
    }
}

TEST(Fec, TooManyLossesRecoverNothingWrong) {
    // Two losses in the second block (the first one primes the receiver).
    auto frames = frames_of(12, 7, 40, 0);
    auto wire = encode(FecParams::make(6, 1, 0), frames);
    auto [got, dec] = decode(8, wire, {7, 8});
    EXPECT_EQ(dec.recovered(), 0u);
    EXPECT_EQ(dec.unrecoverable(), 1u);
    EXPECT_EQ(got.size(), 10u);
}

TEST(Fec, PartialBlocksFlushAndRepairsAreCrcChecked) {
    auto frames = frames_of(3, 50, 20, 0);
    FecEncoder enc(FecParams::make(8, 1, 30));
    for (const auto& f : frames) EXPECT_FALSE(enc.protect(f, 5));
    EXPECT_FALSE(enc.due(20));
    EXPECT_TRUE(enc.due(35));
    Frame rep;
    ASSERT_TRUE(enc.emit_repairs([&](std::span<const uint8_t> b) -> Result<void> {
                       rep.assign(b.begin(), b.end());
                       return Ok();
                   })
                    .is_ok());
    EXPECT_EQ(rep[2], 3);
    FecDecoder dec(8);
    dec.accept_source(frames[0]);
    dec.accept_source(frames[2]);
    Frame bad = rep;
    bad[10] ^= 1;
    std::vector<Frame> out;
    auto sink = [&](std::span<const uint8_t> f) { out.emplace_back(f.begin(), f.end()); };
    dec.accept_repair(bad, sink);
    EXPECT_TRUE(out.empty());
    dec.accept_repair(rep, sink);
    EXPECT_EQ(out, std::vector<Frame>{frames[1]});
}

TEST(Fec, SplitRepairsFitTheLinkAndRecover) {
    auto frames = frames_of(4, 300, 40, 5);
    for (size_t mtu : {16u, 24u, 40u, 64u}) {
        auto wire = encode_split(FecParams::make(4, 1, 0), mtu, frames);
        std::vector<Frame> pieces;
        for (const auto& f : wire) {
            if (is_repair(f)) pieces.push_back(f);
        }
        EXPECT_GT(pieces.size(), 1u) << "mtu " << mtu << " splits";
        for (const auto& p : pieces) {
            EXPECT_EQ(p[0], FEC_REPAIR_PIECE_MARKER);
            EXPECT_LE(p.size(), mtu) << "mtu " << mtu;
        }
        for (size_t lost = 0; lost < frames.size(); ++lost) {
            auto [got, dec] = decode(0, wire, {lost});
            EXPECT_EQ(dec.recovered(), 1u) << "mtu " << mtu << " lost " << lost;
            EXPECT_TRUE(contains(got, frames[lost]));
        }
        // A lost piece loses the repair, never yields a wrong frame.
        size_t first_piece = static_cast<size_t>(
            std::find_if(wire.begin(), wire.end(), [](const Frame& f) { return is_repair(f); }) - wire.begin());
        for (size_t gone = first_piece; gone < wire.size(); ++gone) {
            auto [got, dec] = decode(0, wire, {1, gone});
            EXPECT_EQ(dec.recovered(), 0u);
            EXPECT_EQ(got.size(), 3u);
        }
    }
    // Big enough links get whole repairs.
    auto wire = encode_split(FecParams::make(4, 1, 0), 1024, frames);
    for (const auto& f : wire) {
        if (is_repair(f)) EXPECT_EQ(f[0], FEC_REPAIR_MARKER);
    }
}

TEST(Fec, RepeatedAndReorderedPiecesAreHarmless) {
    auto frames = frames_of(2, 900, 60, 0);
    auto wire = encode_split(FecParams::make(2, 1, 0), 24, frames);
    FecDecoder dec(0);
    dec.accept_source(frames[0]);
    std::vector<Frame> pieces;
    for (const auto& f : wire) {
        if (is_repair(f)) pieces.push_back(f);
    }
    std::vector<Frame> out;
    auto sink = [&](std::span<const uint8_t> f) { out.emplace_back(f.begin(), f.end()); };
    // A later piece before the first one is dropped; then the full set, with
    // one piece repeated, rebuilds the frame once.
    dec.accept_repair(pieces[1], sink);
    for (size_t i = 0; i < pieces.size(); ++i) {
        dec.accept_repair(pieces[i], sink);
        if (i == 0) dec.accept_repair(pieces[i], sink);
    }
    EXPECT_EQ(out, std::vector<Frame>{frames[1]});
}

TEST(Fec, RepairOverheadMatchesFormat) {
    std::vector<Frame> frames;
    for (uint32_t s = 0; s < 4; ++s) frames.push_back(frame(s, 60));
    auto wire = encode(FecParams::make(4, 1, 0), frames);
    // header 4 + tags 2k + symbol (2 + 64) + crc 4
    EXPECT_EQ(wire[4].size(), 4u + 8 + 66 + 4);
    EXPECT_EQ(wire.size(), 5u);
}

TEST(Fec, AdaptiveSenderProbesWhileOff) {
    uint32_t blocks = 4 * static_cast<uint32_t>(FEC_PROBE_BLOCKS);
    // A slow link (k = 2, 200 ms per frame): one probe every FEC_PROBE_BLOCKS
    // blocks, none in the first ones.
    EXPECT_EQ(probes(2, 2 * blocks, 200), 3u);
    // A fast link (k = 16, 1 ms per frame): at most one probe per interval.
    uint32_t nframes = 20000;
    uint32_t got = probes(16, nframes, 1);
    uint32_t bound = static_cast<uint32_t>(nframes / FEC_PROBE_INTERVAL_MS);
    EXPECT_TRUE(got >= bound - 1 && got <= bound) << got << " probes in " << nframes << " ms";
    // Without a clock (now = 0) a stopped sender does not probe.
    EXPECT_EQ(probes(2, 2 * blocks, 0), 0u);
    // A non-adaptive sender set to 0 sends nothing.
    FecEncoder enc(FecParams::make(2, 1, 0));
    enc.set_active_repairs(0);
    for (uint32_t i = 0; i < 32; ++i) {
        if (enc.protect(frame(i, 30), 0)) {
            EXPECT_TRUE(enc.emit_repairs([](std::span<const uint8_t>) -> Result<void> {
                               return Err(TelemetryError::GenericError());
                           })
                            .is_ok());
        }
    }
}

TEST(Fec, ReceiverMeasuresTheSendersLoss) {
    auto frames = frames_of(400, 5000, 30, 0);
    auto wire = encode(FecParams::make(2, 1, 0), frames);
    // Lose every tenth source frame: 10 %.
    std::vector<size_t> lost;
    size_t sources = 0;
    for (size_t n = 0; n < wire.size(); ++n) {
        if (is_repair(wire[n])) continue;
        if (sources % 10 == 0) lost.push_back(n);
        ++sources;
    }
    auto [got, dec] = decode(0, wire, lost);
    auto loss = dec.loss_permille();
    ASSERT_TRUE(loss.has_value());
    EXPECT_TRUE(*loss >= 60 && *loss <= 140) << *loss;
    EXPECT_EQ(dec.stats().recovered_frames, lost.size());
    EXPECT_EQ(FecDecoder(0).loss_permille(), std::nullopt);
}

TEST(Fec, WindowFollowsTheSendersBlock) {
    auto frames = frames_of(32, 77, 30, 0);
    EXPECT_EQ(decode(0, encode(FecParams::make(16, 1, 0), frames), {}).second.window(), 20u);
    EXPECT_EQ(decode(0, encode(FecParams::make(2, 1, 0), frames), {}).second.window(), 6u);
    // A partial block (a flush) never shrinks the window below a full one.
    std::vector<Frame> first20(frames.begin(), frames.begin() + 20);
    EXPECT_EQ(decode(0, encode(FecParams::make(12, 1, 0), first20), {}).second.window(), 16u);
    EXPECT_EQ(decode(12, encode(FecParams::make(2, 1, 0), frames), {}).second.window(), 12u);
}

TEST(Fec, EncoderCountsWhatItSends) {
    std::vector<Frame> frames;
    for (uint32_t s = 0; s < 4; ++s) frames.push_back(frame(s, 20));
    FecEncoder enc(FecParams::make(2, 1, 0));
    size_t bytes = 0;
    for (const auto& f : frames) {
        if (enc.protect(f, 0)) {
            ASSERT_TRUE(enc.emit_repairs([&](std::span<const uint8_t> b) -> Result<void> {
                               bytes += b.size();
                               return Ok();
                           })
                            .is_ok());
        }
    }
    auto s = enc.stats();
    EXPECT_EQ(s.protected_frames, 4u);
    EXPECT_EQ(s.repair_frames_sent, 2u);
    EXPECT_EQ(s.repair_bytes_sent, bytes);
    EXPECT_EQ(s.active_repairs, 1);
}

TEST(Fec, AutoParametersFitTheLink) {
    // A full block's repair is at most two frames of the link.
    for (size_t mtu : {29u, 32u, 48u, 52u, 53u, 64u, 128u}) {
        auto p = FecParams::for_link(mtu, false);
        std::vector<Frame> frames;
        for (uint8_t s = 0; s < p.k; ++s) frames.push_back(frame(900 + s, mtu - 4));
        auto wire = encode_split(p, mtu, frames);
        size_t pieces = static_cast<size_t>(std::count_if(wire.begin(), wire.end(), [](const Frame& f) { return is_repair(f); }));
        EXPECT_LE(pieces, 2u) << "mtu " << mtu;
        for (const auto& f : wire) EXPECT_LE(f.size(), mtu) << "mtu " << mtu;
    }
}

TEST(Fec, BlockThatStartedBeforeTheReceiverIsNotALossSample) {
    auto frames = frames_of(200, 7000, 30, 0);
    auto wire = encode(FecParams::make(4, 1, 0), frames);
    // The receiver starts mid-block: it never saw frames 0 and 1.
    FecDecoder dec(0);
    for (size_t n = 2; n < wire.size(); ++n) {
        if (is_repair(wire[n])) {
            dec.accept_repair(wire[n], [](std::span<const uint8_t>) {});
        } else {
            dec.accept_source(wire[n]);
        }
    }
    EXPECT_EQ(dec.loss_permille(), std::optional<uint16_t>(0));
    EXPECT_EQ(dec.recent_loss_permille(), std::optional<uint16_t>(0));
}

TEST(Fec, RecentLossEstimateRisesWithinAFewBlocks) {
    auto frames = frames_of(448, 8000, 30, 0);
    auto wire = encode(FecParams::make(16, 1, 0), frames);
    FecDecoder dec(0);
    int sources = 0;
    for (const auto& f : wire) {
        if (is_repair(f)) {
            dec.accept_repair(f, [](std::span<const uint8_t>) {});
        } else {
            sources += 1;
            if (sources <= 400 || sources % 5 != 0) dec.accept_source(f);
        }
    }
    auto longer = dec.loss_permille();
    auto recent = dec.recent_loss_permille();
    ASSERT_TRUE(longer && recent);
    EXPECT_LT(*longer, FEC_ADAPT_ON_PERMILLE);
    EXPECT_GE(*recent, 100);
}

TEST(Fec, MutedEncoderStillCountsBlocks) {
    FecEncoder enc(FecParams::make(2, 1, 0));
    enc.set_muted(true);
    size_t sent = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        if (enc.protect(frame(i, 30), 0)) {
            ASSERT_TRUE(enc.emit_repairs([&](std::span<const uint8_t>) -> Result<void> {
                               ++sent;
                               return Ok();
                           })
                            .is_ok());
        }
    }
    EXPECT_EQ(sent, 0u);
    EXPECT_EQ(enc.stats().protected_frames, 4u);
    EXPECT_FALSE(enc.awaits_flush());
}

#if !SEDSNET_FEC_XOR
TEST(FecReedSolomon, CauchyRowsAreMdsForAllSmallPatterns) {
    using detail::coeff;
    using detail::gf_mul;
    for (uint8_t k = 1; k <= FEC_MAX_K; ++k) {
        for (uint8_t i0 = 0; i0 < k; ++i0) {
            for (uint8_t i1 = i0 + 1; i1 < k; ++i1) {
                uint8_t det = gf_mul(coeff(0, i0), coeff(1, i1)) ^ gf_mul(coeff(0, i1), coeff(1, i0));
                ASSERT_NE(det, 0) << "k=" << int(k) << " cols " << int(i0) << "," << int(i1);
                det = gf_mul(coeff(2, i0), coeff(3, i1)) ^ gf_mul(coeff(2, i1), coeff(3, i0));
                ASSERT_NE(det, 0);
            }
        }
    }
}

namespace {
bool invertible(const std::vector<uint8_t>& rows, const std::vector<uint8_t>& cols) {
    using detail::coeff;
    using detail::gf_inv;
    using detail::gf_mul;
    size_t m = rows.size();
    std::vector<std::vector<uint8_t>> a;
    for (uint8_t j : rows) {
        std::vector<uint8_t> row;
        for (uint8_t i : cols) row.push_back(coeff(j, i));
        a.push_back(row);
    }
    for (size_t c = 0; c < m; ++c) {
        size_t p = c;
        while (p < m && a[p][c] == 0) ++p;
        if (p == m) return false;
        std::swap(a[c], a[p]);
        uint8_t inv = gf_inv(a[c][c]);
        std::vector<uint8_t> pr;
        for (uint8_t v : a[c]) pr.push_back(gf_mul(v, inv));
        for (size_t t = 0; t < m; ++t) {
            if (t == c) continue;
            uint8_t f = a[t][c];
            for (size_t x = 0; x < m; ++x) a[t][x] ^= gf_mul(f, pr[x]);
        }
        a[c] = pr;
    }
    return true;
}
}  // namespace

TEST(FecReedSolomon, EverySquareSubmatrixUpTo4IsInvertible) {
    const size_t k = FEC_MAX_K;
    for (size_t m = 1; m <= 4; ++m) {
        std::vector<uint8_t> cols;
        for (size_t i = 0; i < m; ++i) cols.push_back(static_cast<uint8_t>(i));
        for (;;) {
            for (unsigned rmask = 0; rmask < 16; ++rmask) {
                if (static_cast<size_t>(__builtin_popcount(rmask)) != m) continue;
                std::vector<uint8_t> rows;
                for (uint8_t j = 0; j < 4; ++j) {
                    if (rmask & (1u << j)) rows.push_back(j);
                }
                ASSERT_TRUE(invertible(rows, cols));
            }
            size_t i = m;
            while (i > 0 && cols[i - 1] == k - m + i - 1) --i;
            if (i == 0) break;
            cols[i - 1] += 1;
            for (size_t t = i; t < m; ++t) cols[t] = static_cast<uint8_t>(cols[t - 1] + 1);
        }
    }
}

TEST(FecReedSolomon, RsRecoversUpToRLossesInAnyPattern) {
    std::vector<Frame> frames;
    for (uint32_t s = 0; s < 10; ++s) frames.push_back(frame(100 + s, 5 + (s * 37) % 90));
    for (uint8_t r = 1; r <= 4; ++r) {
        auto wire = encode(FecParams::make(10, r, 0), frames);
        size_t n = wire.size();
        for (size_t a = 0; a < n; ++a) {
            for (size_t bb = a; bb < n; ++bb) {
                std::vector<size_t> lost = a == bb ? std::vector<size_t>{a} : std::vector<size_t>{a, bb};
                if (lost.size() > r) continue;
                auto [got, dec] = decode(16, wire, lost);
                for (const auto& f : frames) ASSERT_TRUE(contains(got, f)) << "r=" << int(r);
            }
        }
    }
}

TEST(FecReedSolomon, RsSplitRepairsRecoverTwoLosses) {
    std::vector<Frame> frames;
    for (uint32_t s = 0; s < 6; ++s) frames.push_back(frame(700 + s, 30 + s));
    auto wire = encode_split(FecParams::make(6, 2, 0), 20, frames);
    auto [got, dec] = decode(0, wire, {1, 4});
    EXPECT_EQ(dec.recovered(), 2u);
    EXPECT_TRUE(contains(got, frames[1]) && contains(got, frames[4]));
}

TEST(FecReedSolomon, RowZeroAloneIsXorParity) {
    // An XOR-only receiver uses row 0 of a Reed-Solomon sender's repairs.
    std::vector<Frame> frames;
    for (uint32_t s = 0; s < 5; ++s) frames.push_back(frame(40 + s, 33));
    auto rs = encode(FecParams::make(5, 3, 0), frames);
    auto x = encode(FecParams::make(5, 1, 0), frames);
    EXPECT_EQ(Frame(rs[5].begin() + 4, rs[5].end() - 4), Frame(x[5].begin() + 4, x[5].end() - 4));
}

TEST(FecReedSolomon, AdaptiveSenderAddsARepairAtHighLoss) {
    FecEncoder enc(FecParams::RADIO);
    enc.set_active_repairs(adapt_repairs(1, 1, 200));
    int n = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        if (enc.protect(frame(i, 30), 0)) {
            ASSERT_TRUE(enc.emit_repairs([&](std::span<const uint8_t>) -> Result<void> {
                               ++n;
                               return Ok();
                           })
                            .is_ok());
        }
    }
    EXPECT_EQ(n, 2);
}
#endif  // !SEDSNET_FEC_XOR

#endif  // SEDSNET_FEATURE_FEC

#if SEDSNET_FEC_RX
TEST(FecDecoderOnly, IgnoresNonRepairsAndBadCrcs) {
    FecDecoder dec(0);
    int out = 0;
    auto sink = [&](std::span<const uint8_t>) { ++out; };
    dec.accept_repair(frame(1, 20), sink);       // not a repair
    dec.accept_repair(Frame{0x68, 0, 1}, sink);  // too short
    Frame bogus{0x68, 0, 1, 0x10, 1, 2, 3, 4};
    dec.accept_repair(bogus, sink);  // CRC fails
    EXPECT_EQ(out, 0);
    EXPECT_EQ(dec.stats().repair_frames_received, 0u);
    EXPECT_EQ(dec.stats().loss_permille, FEC_LOSS_UNKNOWN);
    EXPECT_EQ(dec.window(), FEC_DEFAULT_WINDOW);
    EXPECT_TRUE(frame_crc_ok(frame(3, 9)));
    EXPECT_FALSE(frame_crc_ok(Frame{1, 2, 3, 4}));
}
#endif
