// Port of the time sync unit tests: src/timesync/calendar_tests.rs,
// src/timesync/slew_absolute_target_tests.rs (the clock tests; the
// router-driven `remote_source_projection_survives_embedded_polling...`
// is in tests/router/timesync_slew_absolute_target_test.cpp), src/timesync/fast_path_equivalence_tests.rs
// and tests/peer_clock_allocation.rs (allocation refusal through the
// memory-admission probe, which is how the port's staged allocations fail).
#include <gtest/gtest.h>

#include <vector>

#include "memory_admission.hpp"
#include "timesync.hpp"
#include "timesync_discipline.hpp"

using namespace sedsnet;
using namespace sedsnet::timesync;
using namespace sedsnet::timesync_discipline;

namespace {

NetworkTime nt(int32_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute, uint8_t second,
               uint32_t nanosecond) {
    NetworkTime t;
    t.year = year;
    t.month = month;
    t.day = day;
    t.hour = hour;
    t.minute = minute;
    t.second = second;
    t.nanosecond = nanosecond;
    return t;
}

struct Rng {
    uint64_t s;
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    uint64_t wide() {
        uint64_t bits = next() % 65;
        if (bits == 0) return 0;
        return next() >> (64 - bits);
    }
};

#if defined(__SIZEOF_INT128__)
using native_i128 = __int128;
native_i128 to_native(i128 v) {
    return static_cast<native_i128>((static_cast<unsigned __int128>(static_cast<uint64_t>(v.hi)) << 64) | v.lo);
}
i128 from_native(native_i128 v) {
    i128 out;
    out.lo = static_cast<uint64_t>(v);
    out.hi = static_cast<int64_t>(static_cast<uint64_t>(static_cast<unsigned __int128>(v) >> 64));
    return out;
}

std::optional<NetworkTime> reference_from_unix_ns(native_i128 unix_ns) {
    if (unix_ns < 0) return std::nullopt;
    native_i128 q = unix_ns / 1'000'000'000;
    if (q > static_cast<native_i128>(UINT64_MAX)) return std::nullopt;
    uint64_t secs = static_cast<uint64_t>(q);
    uint32_t nanos = static_cast<uint32_t>(unix_ns % 1'000'000'000);
    auto civil = civil_from_days(secs / 86'400);
    if (!civil) return std::nullopt;
    auto [y, m, d] = *civil;
    uint32_t sod = static_cast<uint32_t>(secs % 86'400);
    return nt(y, static_cast<uint8_t>(m), static_cast<uint8_t>(d), static_cast<uint8_t>(sod / 3'600),
              static_cast<uint8_t>((sod % 3'600) / 60), static_cast<uint8_t>(sod % 60), nanos);
}

std::optional<uint64_t> reference_as_unix_ms(const NetworkTime& t) {
    auto ns = t.as_unix_ns();
    if (!ns) return std::nullopt;
    native_i128 v = to_native(*ns);
    if (v < 0) return std::nullopt;
    native_i128 ms = v / 1'000'000;
    if (ms > static_cast<native_i128>(UINT64_MAX)) return std::nullopt;
    return static_cast<uint64_t>(ms);
}
#endif

int64_t reference_read_ns(int64_t anchor_unix, int64_t pending, uint32_t ppm, int64_t rate, int64_t elapsed) {
    auto sat = [](int64_t a, int64_t b) {
        int64_t o;
        if (__builtin_add_overflow(a, b, &o)) return b > 0 ? INT64_MAX : INT64_MIN;
        return o;
    };
    int64_t max_adjust = mul_div(elapsed, static_cast<int64_t>(ppm), 1'000'000);
    int64_t slew = pending < -max_adjust ? -max_adjust : (pending > max_adjust ? max_adjust : pending);
    return sat(sat(sat(anchor_unix, elapsed), mul_div(elapsed, rate, 1'000'000'000)), slew);
}

}  // namespace

// ---- calendar_tests.rs ----

TEST(TimesyncCalendar, RoundtripsEraAndYearBoundaries) {
    for (int32_t year : {1970, 1999, 2000, 2024, 2100, 2400, 9999, INT32_MAX}) {
        for (auto [month, day] : {std::pair<uint8_t, uint8_t>{1, 1}, {2, 28}, {3, 1}, {12, 31}}) {
            NetworkTime expected = nt(year, month, day, 23, 59, 59, 999'999'999);
            EXPECT_EQ(NetworkTime::from_unix_ns(*expected.as_unix_ns()), expected) << year;
        }
    }
    NetworkTime leap = nt(2024, 2, 29, 0, 0, 0, 123);
    EXPECT_EQ(NetworkTime::from_unix_ns(*leap.as_unix_ns()), leap);
    EXPECT_EQ(NetworkTime::from_unix_ns(i128_from_u64(0))->year, 1970);
}

TEST(TimesyncCalendar, OutOfRangeCalendarTimestampsAreRejectedWithoutWraparound) {
    EXPECT_EQ(NetworkTime::from_unix_ns(i128_from_i64(-1)), std::nullopt);
    EXPECT_EQ(NetworkTime::from_unix_ns(i128_max()), std::nullopt);
    i128 last = *nt(INT32_MAX, 12, 31, 23, 59, 59, 999'999'999).as_unix_ns();
    EXPECT_EQ(NetworkTime::from_unix_ns(last + i128_from_u64(1)), std::nullopt);
}

// ---- slew_absolute_target_tests.rs ----

TEST(TimesyncSlew, RepeatedAbsoluteTargetDoesNotAccumulatePhaseError) {
    for (uint64_t target : {9'900ULL, 10'100ULL}) {
        auto once = SlewedNetworkClock::make(50'000);
        once.steer_unix_ms(0, 10'000);
        once.steer_unix_ms(0, target);
        auto repeated = once;
        for (int i = 0; i < 100; ++i) repeated.steer_unix_ms(0, target);
        for (uint64_t elapsed_ms : {1ULL, 100ULL, 1'000ULL, 2'000ULL, 3'000ULL, 10'000ULL}) {
            EXPECT_EQ(repeated.read_unix_ms(elapsed_ms * 1'000'000), once.read_unix_ms(elapsed_ms * 1'000'000));
        }
    }
}

TEST(TimesyncSlew, AdvancingAbsoluteTargetsConvergeWithBoundedMonotonicSlew) {
    for (int64_t offset_ms : {-100LL, 100LL}) {
        auto clock = SlewedNetworkClock::make(50'000);
        clock.steer_unix_ms(0, 10'000);
        int64_t previous = 10'000'000'000LL;
        for (uint64_t elapsed_ms = 1; elapsed_ms <= 5'000; ++elapsed_ms) {
            uint64_t now_ns = elapsed_ms * 1'000'000;
            uint64_t target_ms = static_cast<uint64_t>(10'000 + static_cast<int64_t>(elapsed_ms) + offset_ms);
            clock.steer_unix_ms(now_ns, target_ms);
            int64_t current = i128_as_i64(*clock.read_unix_ns(now_ns));
            int64_t delta = current - previous;
            ASSERT_GE(delta, 950'000);
            ASSERT_LE(delta, 1'050'000);
            previous = current;
        }
        EXPECT_EQ(clock.read_unix_ms(5'000'000'000ULL), static_cast<uint64_t>(15'000 + offset_ms));
    }
}

// ---- fast_path_equivalence_tests.rs ----

TEST(TimesyncFastPath, SmallDivisorDivisionIsExact) {
    Rng rng{0x9E37'79B9'7F4A'7C15ULL};
    std::vector<uint64_t> xs = {0, 1, 999'999, 1'000'000, 1'000'000'000, UINT64_MAX, UINT64_MAX - 1,
                                uint64_t{1} << 63, (uint64_t{1} << 63) - 1};
    for (int i = 0; i < 200'000; ++i) xs.push_back(rng.wide());
    for (uint64_t x : xs) {
        ASSERT_EQ(div_u64_1e6(x), x / 1'000'000) << x;
        ASSERT_EQ(div_u64_1e9(x), x / 1'000'000'000) << x;
        uint32_t d = static_cast<uint32_t>(rng.next() % ((1u << 21) - 1)) + 1;
        ASSERT_EQ(div_u64_small(x, d), x / d) << x << "/" << d;
    }
}

TEST(TimesyncFastPath, Pow10ScalingMatchesMulDivIncludingOverflowAndSigns) {
    Rng rng{0xD1B5'4A32'D192'ED03ULL};
    for (int i = 0; i < 200'000; ++i) {
        int64_t a = static_cast<int64_t>(rng.wide());
        int64_t mag = static_cast<int64_t>(rng.wide() >> 33);
        int64_t b = mag * ((rng.next() & 1) == 0 ? 1 : -1);
        for (int64_t c : {1'000'000LL, 1'000'000'000LL}) ASSERT_EQ(mul_div_pow10(a, b, c), mul_div(a, b, c));
    }
    for (auto [a, b] : {std::pair<int64_t, int64_t>{INT64_MIN, 1}, {INT64_MAX, 1}, {INT64_MIN, -1}, {INT64_MAX, 999'999},
                        {-1, 1}}) {
        for (int64_t c : {1'000'000LL, 1'000'000'000LL}) EXPECT_EQ(mul_div_pow10(a, b, c), mul_div(a, b, c));
    }
}

#if defined(__SIZEOF_INT128__)
TEST(TimesyncFastPath, CalendarConversionsMatchThe128BitFormulas) {
    Rng rng{0x2545'F491'4F6C'DD1DULL};
    const native_i128 i128_max_native = to_native(i128_max());
    std::vector<native_i128> values = {-1,
                                       0,
                                       static_cast<native_i128>(1'767'225'600'123'456'789LL),
                                       static_cast<native_i128>(UINT32_MAX) * 1'000'000'000,
                                       static_cast<native_i128>(UINT32_MAX) * 1'000'000'000 + 999'999'999,
                                       static_cast<native_i128>(UINT64_MAX),
                                       static_cast<native_i128>(UINT64_MAX) + 1,
                                       i128_max_native};
    for (int i = 0; i < 100'000; ++i) {
        native_i128 scale = rng.next() % 4 == 0 ? static_cast<native_i128>(rng.wide() % 1'000) : 1;
        native_i128 v = static_cast<native_i128>(rng.wide()) * scale;
        if (rng.next() % 16 == 0) v = -v;
        values.push_back(v);
    }
    for (native_i128 ns : values) {
        auto fast = NetworkTime::from_unix_ns(from_native(ns));
        ASSERT_EQ(fast, reference_from_unix_ns(ns));
        if (fast) ASSERT_EQ(fast->as_unix_ms(), reference_as_unix_ms(*fast));
    }
    for (int32_t year : {INT32_MIN, -1, 0, 1969, 1970, 2026, 2106, 2262, 2263, 2554, INT32_MAX}) {
        NetworkTime t = nt(year, 7, 4, 23, 59, 59, 999'999'999);
        EXPECT_EQ(t.as_unix_ms(), reference_as_unix_ms(t)) << year;
    }
}
#endif

TEST(TimesyncFastPath, SlewedClockReadsMatchTheReferenceFormula) {
    Rng rng{0x1234'5678'9ABC'DEF1ULL};
    for (int i = 0; i < 50'000; ++i) {
        const uint32_t ppms[6] = {0, 1, 50, 500, 50'000, 999'999};
        uint32_t ppm = ppms[rng.next() % 6];
        auto clock = SlewedNetworkClock::make(ppm);
        uint64_t anchor_mono = rng.next() % (uint64_t{1} << 50);
        int64_t target = static_cast<int64_t>(rng.next() % (uint64_t{1} << 62));
        int64_t rate = static_cast<int64_t>(rng.next() % 40'000'001) - 20'000'000;
        clock.discipline_ns(anchor_mono, target, rate, true);
        // A second steer leaves a pending correction to slew out.
        uint64_t later = anchor_mono + rng.next() % (uint64_t{1} << 40);
        int64_t mag = static_cast<int64_t>(rng.wide() >> 1) % 10'000'000'000LL;
        int64_t offset = mag * ((rng.next() & 1) == 0 ? 1 : -1);
        int64_t before = i128_as_i64(*clock.read_unix_ns(later));
        int64_t biased;
        if (__builtin_add_overflow(before, offset, &biased)) biased = offset > 0 ? INT64_MAX : INT64_MIN;
        clock.discipline_ns(later, biased, rate, false);
        for (int k = 0; k < 4; ++k) {
            uint64_t now = later + rng.wide() % (uint64_t{1} << 46);
            int64_t elapsed = static_cast<int64_t>(std::min<uint64_t>(now - later, INT64_MAX));
            int64_t expect = reference_read_ns(clock.anchor_unix_ns(), clock.pending_adjust_ns(), ppm, rate, elapsed);
            ASSERT_EQ(clock.read_unix_ns(now), std::optional<i128>(i128_from_i64(expect)));
            std::optional<uint64_t> ms;
            if (expect >= 0) ms = static_cast<uint64_t>(expect) / 1'000'000;
            ASSERT_EQ(clock.read_unix_ms(now), ms);
            ASSERT_EQ(clock.has_unix_time(now), ms.has_value());
        }
    }
}

TEST(TimesyncFastPath, SourceClockMillisecondReadMatchesTheCalendarReading) {
    Rng rng{0x0F1E'2D3C'4B5A'6978ULL};
    for (int i = 0; i < 5'000; ++i) {
        NetworkClock clock;
        uint64_t base_ms = rng.next() % 9'000'000'000'000ULL;
        uint64_t anchor = rng.next() % (uint64_t{1} << 40);
        if (rng.next() % 3 == 0) {
            // Date and time from separate sources (the merged path).
            auto full = PartialNetworkTime::from_unix_ms(base_ms);
            auto date = full;
            date.hour.reset();
            date.minute.reset();
            date.second.reset();
            date.nanosecond.reset();
            clock.update_source("date", 1, date, 0, anchor, std::nullopt);
            auto tod = full;
            tod.year.reset();
            tod.month.reset();
            tod.day.reset();
            clock.update_source("tod", 2, tod, 0, anchor, std::nullopt);
        } else {
            clock.update_source("gps", 1, PartialNetworkTime::from_unix_ms(base_ms), 0, anchor, std::nullopt);
        }
        uint64_t now = anchor + rng.wide() % (uint64_t{1} << 50);
        auto all = [](std::string_view) { return true; };
        auto reading = clock.current_time_filtered(now, all);
        ASSERT_EQ(clock.current_unix_ms_filtered(now, all), reading ? reading->unix_time_ms : std::nullopt);
        ASSERT_EQ(clock.current_unix_ms_filtered(now, [](std::string_view) { return false; }), std::nullopt);
    }
}

// ---- tests/peer_clock_allocation.rs ----

namespace {
int g_probe_calls = 0;
int g_probe_target = 0;
bool fail_nth(size_t, size_t) { return ++g_probe_calls != g_probe_target; }
}  // namespace

TEST(TimesyncPeerClockAllocation, RefusedRecordAllocationKeepsOldClock) {
    NetworkClock clock;
    ASSERT_TRUE(clock.try_update_source("BASE", 10, PartialNetworkTime::from_unix_ms(100'000), 0, 0, std::nullopt));
    auto before = clock.current_time(0);
    g_probe_calls = 0;
    g_probe_target = 1;
    memory_admission::set_probe(fail_nth);
    auto result = clock.try_update_source("NEW", 0, PartialNetworkTime::from_unix_ms(200'000), 0, 0, std::nullopt);
    memory_admission::set_probe(nullptr);
    ASSERT_TRUE(result.is_err());
    EXPECT_TRUE(result.error().is(TelemetryError::Kind::Io, "memory pressure"));
    EXPECT_EQ(clock.current_time(0), before);
    clock.remove_source("BASE");
    EXPECT_EQ(clock.current_time(0), std::nullopt);
    ASSERT_TRUE(clock.try_update_source("NEW", 0, PartialNetworkTime::from_unix_ms(200'000), 0, 0, std::nullopt));
    EXPECT_EQ(clock.current_time(0)->unix_time_ms, std::optional<uint64_t>(200'000));
}

TEST(TimesyncPeerClockAllocation, KnownSourceRefreshNeedsNoAllocation) {
    NetworkClock clock;
    ASSERT_TRUE(clock.try_update_source("BASE", 10, PartialNetworkTime::from_unix_ms(100'000), 0, 0, std::nullopt));
    g_probe_calls = 0;
    g_probe_target = 1;
    memory_admission::set_probe(fail_nth);
    auto result = clock.try_update_source("BASE", 0, PartialNetworkTime::from_unix_ms(200'000), 0, 0, std::nullopt);
    memory_admission::set_probe(nullptr);
    EXPECT_TRUE(result.is_ok());
    EXPECT_EQ(g_probe_calls, 0);
    EXPECT_EQ(clock.current_time(0)->unix_time_ms, std::optional<uint64_t>(200'000));
}

// ---- protocol / status basics ----

TEST(TimesyncProtocol, QualityWordRoundTripsAndRanksNumerically) {
    TimeSyncQuality q;
    q.anchored = true;
    q.stratum = 3;
    q.priority = 42;
    q.upstream = 0xABCD;
    uint64_t w = encode_timesync_priority(q);
    EXPECT_EQ(decode_timesync_quality(w, TIMESYNC_UTC_FLOOR_MS), q);
    // Times before the UTC floor are never anchored.
    EXPECT_FALSE(decode_timesync_quality(w, TIMESYNC_UTC_FLOOR_MS - 1).anchored);
    auto legacy = decode_timesync_quality(7, TIMESYNC_UTC_FLOOR_MS);
    EXPECT_TRUE(legacy.anchored);
    EXPECT_EQ(legacy.stratum, TIMESYNC_LEGACY_STRATUM);
    EXPECT_EQ(legacy.priority, 7u);
}

TEST(TimesyncProtocol, StepReasonNamesAndCodes) {
    EXPECT_STREQ(step_reason_name(TimeSyncStepReason::LocalSource), "local_source");
    EXPECT_STREQ(step_reason_name(TimeSyncStepReason::Raised), "raised");
    EXPECT_EQ(step_reason_code(TimeSyncStepReason::Joined), 8);
    EXPECT_EQ(compare_network_stamps({1, 5}, {0, 9}), std::strong_ordering::greater);
}

TEST(TimesyncProtocol, ConfigDefaultsMatchUpstream) {
    TimeSyncConfig cfg;
    EXPECT_EQ(cfg.role, TimeSyncRole::Consumer);
    EXPECT_EQ(cfg.priority, 100u);
    EXPECT_EQ(cfg.source_timeout_ms, 5'000u);
    EXPECT_EQ(cfg.announce_interval_ms, 1'000u);
    EXPECT_EQ(cfg.request_interval_ms, 1'000u);
    EXPECT_TRUE(cfg.consumer_promotion_enabled);
    EXPECT_EQ(cfg.max_slew_ppm, 50'000u);
    EXPECT_EQ(cfg.step_threshold_ms, 1'000u);
    EXPECT_EQ(cfg.reference_slew_ppm, 20u);
    EXPECT_EQ(cfg.step_threshold_ns(), 1'000'000'000u);
    cfg.step_threshold_ms = 0;
    EXPECT_EQ(cfg.step_threshold_ns(), 1'000'000u);
}
