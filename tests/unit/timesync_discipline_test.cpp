// Tests for src/timesync_discipline.{hpp,cpp}: the upstream
// `timesync_discipline.rs` unit tests, plus exactness checks of the integer
// helpers against plain 64/128-bit arithmetic.

#include "timesync_discipline.hpp"

#include <gtest/gtest.h>

#if SEDSNET_FEATURE_TIMESYNC

#include <cstdint>
#include <limits>

namespace {

using namespace sedsnet::timesync_discipline;
using i128 = __int128;

constexpr std::uint64_t S = 1'000'000'000;
constexpr std::uint64_t MS = 1'000'000;

i128 abs128(i128 v) { return v < 0 ? -v : v; }

/// A simulated follower: local monotonic = true time * (1 + skew).
struct Path {
    std::int64_t skew_ppb;
    i128 offset_ns;

    std::uint64_t local(std::uint64_t true_ns) const {
        return static_cast<std::uint64_t>(static_cast<i128>(true_ns) +
                                          static_cast<i128>(true_ns) * skew_ppb / 1'000'000'000);
    }
    std::int64_t net(std::uint64_t true_ns) const {
        return static_cast<std::int64_t>(static_cast<i128>(true_ns) + offset_ns);
    }
    /// One exchange starting at true time `t` with uplink/downlink delays and turnaround.
    DisciplineSample exchange(std::uint64_t t, std::uint64_t up, std::uint64_t turn, std::uint64_t down) const {
        const std::uint64_t t1 = local(t);
        const std::int64_t t2 = net(t + up);
        const std::int64_t t3 = net(t + up + turn);
        const std::uint64_t t4 = local(t + up + turn + down);
        auto sample = exchange_sample(t1, t2, t3, t4, 0, 0, 0);
        EXPECT_TRUE(sample.has_value()) << "valid exchange";
        DisciplineSample s = sample.value_or(DisciplineSample{});
        // The faster direction is at its physical minimum.
        s.min_half_delay_ns =
            static_cast<std::uint32_t>(std::min({up, down, static_cast<std::uint64_t>(s.half_delay_ns)}));
        return s;
    }
    /// Error of `target` against truth at local time `mono`.
    i128 error(const ClockDiscipline& d, std::uint64_t true_ns) const {
        const std::uint64_t mono = local(true_ns);
        return static_cast<i128>(d.target(mono)->net_ns - net(true_ns));
    }
};

TEST(TimesyncDiscipline, SymmetricExchangeRecoversOffsetExactly) {
    auto s = exchange_sample(1'000, 5'000'000'000 + 1'500, 5'000'000'000 + 9'000'000, 9'002'000, 0, 0, 0);
    ASSERT_TRUE(s);
    // round trip 9.001 ms, turnaround 8.9985 ms, delay 2.5 us
    EXPECT_EQ(s->half_delay_ns, 1'250u);
    EXPECT_EQ(s->mono_ns, 1'000u + 9'001'000u / 2);
}

TEST(TimesyncDiscipline, LongResponderQueueDoesNotBiasTheSample) {
    // 7 s spent in the responder's radio queue: turnaround, not path delay.
    const Path p{0, 123'456'789};
    const auto s = p.exchange(10 * S, 25 * MS, 7 * S, 25 * MS);
    EXPECT_EQ(static_cast<std::uint64_t>(s.half_delay_ns), 25 * MS);
    ClockDiscipline d;
    d.offer(s);
    const i128 err = p.error(d, 20 * S);
    EXPECT_LT(abs128(err), 1'000) << "error " << static_cast<long long>(err) << " ns";
}

TEST(TimesyncDiscipline, RejectsImpossibleAndOverflowingExchanges) {
    EXPECT_FALSE(exchange_sample(10, 0, 0, 5, 0, 0, 0));
    EXPECT_FALSE(exchange_sample(0, 10, 5, 100, 0, 0, 0));
    // turnaround longer than the round trip
    EXPECT_FALSE(exchange_sample(0, 0, 200, 100, 0, 0, 0));
    EXPECT_FALSE(exchange_sample(0, 0, 0, 5 * S, 0, 0, 0));
}

TEST(TimesyncDiscipline, LearnsOnePercentHsiAndHoldsOverSixtySeconds) {
    const Path p{10'000'000, static_cast<i128>(1'767'225'600'000'000'000LL)};
    ClockDiscipline d;
    std::uint64_t t = 0;
    // Jittery radio exchanges: 25 ms base, 0-40 ms queue noise either way.
    std::uint64_t seed = 7;
    auto rnd = [&seed]() {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return (seed >> 33) % (40 * MS);
    };
    for (int i = 0; i < 24; ++i) {
        std::uint64_t up;
        std::uint64_t down;
        if (i % 3 == 0) {
            up = 25 * MS;
            down = 25 * MS;
        } else {
            // Rust evaluates tuple fields left to right.
            up = 25 * MS + rnd();
            down = 25 * MS + rnd();
        }
        d.offer(p.exchange(t, up, 3 * MS, down));
        t += 5 * S;
    }
    const std::int64_t rate = d.rate_ppb();
    // local runs 1% fast, so network-minus-local falls at about -1%.
    EXPECT_LT(std::abs(rate + 9'900'990), 2'000) << "rate " << rate;
    const i128 err_now = p.error(d, t);
    EXPECT_LT(abs128(err_now), 200'000) << "phase error " << static_cast<long long>(err_now);
    const i128 held = p.error(d, t + 60 * S);
    EXPECT_LT(abs128(held), 1'000'000) << "holdover error after 60 s " << static_cast<long long>(held);
    EXPECT_EQ(d.quality(p.local(t), true, 0).first, SyncState::Locked);
    const auto [state, bound] = d.quality(p.local(t + 60 * S), false, 0);
    EXPECT_EQ(state, SyncState::Holdover);
    EXPECT_GE(static_cast<i128>(bound), abs128(held)) << "bound " << bound;
}

TEST(TimesyncDiscipline, PopcornSamplesAreRejectedUntilThePathReallyChanges) {
    const Path p{0, 0};
    ClockDiscipline d;
    std::uint64_t t = 0;
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(d.offer(p.exchange(t, 20 * MS, MS, 20 * MS)));
        t += S;
    }
    // One sample with 500 ms of one-sided queueing would be 250 ms off.
    EXPECT_FALSE(d.offer(p.exchange(t, 520 * MS, MS, 20 * MS)));
    t += S;
    const i128 err = p.error(d, t);
    EXPECT_LT(abs128(err), 1'000) << "popcorn leaked: " << static_cast<long long>(err);
    // A persistent change is accepted after MAX_REJECT_RUN rejections.
    bool accepted = false;
    for (int i = 0; i <= MAX_REJECT_RUN; ++i) {
        accepted |= d.offer(p.exchange(t, 200 * MS, MS, 200 * MS));
        t += S;
    }
    EXPECT_TRUE(accepted);
}

TEST(TimesyncDiscipline, QualityFlagTracksBoundWithHysteresis) {
    const Path p{0, 0};
    ClockDiscipline d;
    EXPECT_EQ(d.quality(0, true, 0).first, SyncState::Unsynced);
    std::uint64_t t = 0;
    d.offer(p.exchange(t, 2 * MS, MS, 2 * MS));
    EXPECT_EQ(d.quality(p.local(t), true, 0).first, SyncState::Acquiring);
    for (int i = 0; i < 4; ++i) {
        t += S;
        d.offer(p.exchange(t, 2 * MS, MS, 2 * MS));
    }
    const auto [state, bound] = d.quality(p.local(t + 3 * MS), true, 0);
    EXPECT_EQ(state, SyncState::Locked);
    EXPECT_LT(bound, 3 * MS);
    // A large pending slew unlocks; hysteresis keeps lock between 20 and 40 ms.
    EXPECT_EQ(d.quality(p.local(t), true, 30 * MS).first, SyncState::Locked);
    EXPECT_EQ(d.quality(p.local(t), true, 45 * MS).first, SyncState::Acquiring);
    EXPECT_EQ(d.quality(p.local(t), true, 30 * MS).first, SyncState::Acquiring);
    // Long silence: holdover, then unlocked when the bound grows past 40 ms.
    EXPECT_EQ(d.quality(p.local(t), true, 0).first, SyncState::Locked);
    EXPECT_EQ(d.quality(p.local(t + 30 * S), false, 0).first, SyncState::Holdover);
    EXPECT_EQ(d.quality(p.local(t + 3'000 * S), false, 0).first, SyncState::Acquiring);
}

TEST(TimesyncDiscipline, StampUncertaintyAndDeficitEvidenceWidenTheBound) {
    const Path p{0, 0};
    ClockDiscipline d;
    std::uint64_t t = 0;
    for (int i = 0; i < 5; ++i) {
        auto s = p.exchange(t, 2 * MS, MS, 2 * MS);
        s.stamp_error_ns = 300'000;
        d.offer(s);
        t += S;
    }
    const std::uint64_t now = p.local(t);
    const std::uint64_t base = d.error_bound_ns(now).value();
    EXPECT_GE(base, 300'000u) << "configured stamp uncertainty carried: " << base;
    // A round trip 38 ms below the minimum: some stamp is that far off.
    d.note_stamp_deficit(38 * MS, now);
    const auto [state, bound] = d.quality(now, true, 0);
    EXPECT_GE(bound, base - 300'000 + 38 * MS) << "deficit carried: " << bound;
    EXPECT_EQ(state, SyncState::Acquiring);
    // The evidence survives a source change, and lapses after the window
    // span without a new deficit.
    d.restart_keep_frequency();
    for (int i = 0; i < 5; ++i) {
        d.offer(p.exchange(t, 2 * MS, MS, 2 * MS));
        t += S;
    }
    EXPECT_GE(d.error_bound_ns(p.local(t)).value(), 38 * MS);
    const std::uint64_t later = now + MAX_WINDOW_SPAN_NS + S;
    for (int i = 0; i < 5; ++i) {
        d.offer(p.exchange(later + t, 2 * MS, MS, 2 * MS));
        t += S;
    }
    EXPECT_LT(d.error_bound_ns(p.local(later + t)).value(), 5 * MS);
}

TEST(TimesyncDiscipline, ErrorCodesRoundUpAndSaturate) {
    for (std::uint64_t ns : {0ull, 999ull, 1'000ull, 15'000ull, 16'000ull, 17'000ull, 1'000'000ull, 12'345'678ull,
                             23'600'000ull, 6'000'000'000ull, 1'000'000'000'000ull}) {
        const std::uint8_t code = encode_error_code(ns);
        EXPECT_LT(code, 127) << ns << " saturated";
        const std::uint64_t back = decode_error_code(code);
        EXPECT_GE(back, ns) << ns << " -> " << int(code) << " -> " << back;
        EXPECT_LE(back, ns + ns / 4 + 1'000) << ns << " -> " << back << " too coarse";
    }
    EXPECT_EQ(decode_error_code(encode_error_code(UINT64_MAX)), UINT64_MAX);
    EXPECT_EQ(encode_error_code(UINT64_MAX), 127);
}

// ---- additional checks of the port ----------------------------------------

TEST(TimesyncDiscipline, SyncStateCodes) {
    EXPECT_EQ(sync_state_code(SyncState::Unsynced), 0);
    EXPECT_EQ(sync_state_code(SyncState::Acquiring), 1);
    EXPECT_EQ(sync_state_code(SyncState::Locked), 2);
    EXPECT_EQ(sync_state_code(SyncState::Holdover), 3);
    EXPECT_FALSE(sync_state_is_synced(SyncState::Unsynced));
    EXPECT_FALSE(sync_state_is_synced(SyncState::Acquiring));
    EXPECT_TRUE(sync_state_is_synced(SyncState::Locked));
    EXPECT_TRUE(sync_state_is_synced(SyncState::Holdover));
}

TEST(TimesyncDiscipline, DivisionHelpersAreExact) {
    std::uint64_t x = 0x9E3779B97F4A7C15ull;
    const std::uint64_t fixed[] = {0, 1, 999'999, 1'000'000, 999'999'999, 1'000'000'000, UINT64_MAX, UINT64_MAX - 1,
                                   1ull << 63};
    for (std::uint64_t v : fixed) {
        EXPECT_EQ(div_u64_1e6(v), v / 1'000'000) << v;
        EXPECT_EQ(div_u64_1e9(v), v / 1'000'000'000) << v;
        EXPECT_EQ(div_u64_small(v, 7), v / 7) << v;
        EXPECT_EQ(div_u64_small(v, (1u << 21) - 1), v / ((1u << 21) - 1)) << v;
    }
    for (int i = 0; i < 10'000; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        const std::uint64_t v = x >> (i % 64);
        ASSERT_EQ(div_u64_1e6(v), v / 1'000'000) << v;
        ASSERT_EQ(div_u64_1e9(v), v / 1'000'000'000) << v;
    }
}

TEST(TimesyncDiscipline, MulDivMatchesWideArithmeticAndSaturates) {
    EXPECT_EQ(mul_div(5, 7, 0), 0);
    EXPECT_EQ(mul_div(-7, 3, 2), -10);  // truncation toward zero
    EXPECT_EQ(mul_div(7, -3, 2), -10);
    constexpr std::int64_t big = std::numeric_limits<std::int64_t>::max();
    // Overflowing product: split path, exact when the quotient fits.
    EXPECT_EQ(mul_div(big, 1'000, 1'000'000'000), static_cast<std::int64_t>(static_cast<i128>(big) * 1'000 / 1'000'000'000));
    EXPECT_EQ(mul_div(big, big, 1), big);
    EXPECT_EQ(mul_div(std::numeric_limits<std::int64_t>::min(), 2, 1), std::numeric_limits<std::int64_t>::min());
    std::uint64_t x = 0x2545F4914F6CDD1Dull;
    for (int i = 0; i < 10'000; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        const auto a = static_cast<std::int64_t>(x) >> (i % 40);
        const std::int64_t b = static_cast<std::int64_t>((x >> 20) % 60'000'001) - 30'000'000;
        for (std::int64_t c : {std::int64_t{1'000'000}, std::int64_t{1'000'000'000}}) {
            const std::int64_t want = mul_div(a, b, c);
            ASSERT_EQ(mul_div_pow10(a, b, c), want) << a << " " << b << " " << c;
            const i128 exact = static_cast<i128>(a) * b / c;
            if (exact >= std::numeric_limits<std::int64_t>::min() && exact <= big) {
                // Within range the split path stays within one of exact.
                const i128 diff = static_cast<i128>(want) - exact;
                ASSERT_LE(abs128(diff), 1) << a << " " << b << " " << c;
            }
        }
    }
}

TEST(TimesyncDiscipline, ResetAndDefaults) {
    ClockDiscipline d;
    EXPECT_TRUE(d.is_empty());
    EXPECT_EQ(d.len(), 0u);
    EXPECT_FALSE(d.target(0));
    EXPECT_FALSE(d.error_bound_ns(0));
    EXPECT_FALSE(d.newest_mono_ns());
    const auto peek = d.peek_quality(0, true, 0);
    EXPECT_EQ(peek.first, SyncState::Unsynced);
    EXPECT_EQ(peek.second, UINT64_MAX);
    const Path p{0, 1'000};
    EXPECT_TRUE(d.offer(p.exchange(S, MS, MS, MS)));
    // Same or older midpoint is refused.
    EXPECT_FALSE(d.offer(p.exchange(S, MS, MS, MS)));
    EXPECT_EQ(d.len(), 1u);
    d.reset();
    EXPECT_EQ(d, ClockDiscipline{});
}

TEST(TimesyncDiscipline, FullWindowReplacesWorstSample) {
    const Path p{0, 0};
    ClockDiscipline d;
    std::uint64_t t = 0;
    for (std::size_t i = 0; i < DISCIPLINE_SAMPLES; ++i) {
        ASSERT_TRUE(d.offer(p.exchange(t, 2 * MS, MS, 2 * MS)));
        t += S;
    }
    EXPECT_EQ(d.len(), DISCIPLINE_SAMPLES);
    // Equally good samples rotate (the oldest scores worst by age).
    EXPECT_TRUE(d.offer(p.exchange(t, 2 * MS, MS, 2 * MS)));
    EXPECT_EQ(d.len(), DISCIPLINE_SAMPLES);
}

}  // namespace

#else

TEST(TimesyncDiscipline, DisabledWithoutTimesyncFeature) { GTEST_SKIP() << "SEDSNET_FEATURE_TIMESYNC is off"; }

#endif
