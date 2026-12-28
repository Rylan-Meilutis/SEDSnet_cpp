// Port of src/timesync/network_time.rs.
#if SEDSNET_FEATURE_TIMESYNC

#include "timesync.hpp"
#include "timesync_discipline.hpp"
#include "wide_div.hpp"

namespace sedsnet::timesync {

namespace {

int32_t div_euclid_i32(int32_t a, int32_t b) {
    int32_t q = a / b;
    if (a % b < 0) q = b > 0 ? q - 1 : q + 1;
    return q;
}
int32_t rem_euclid_i32(int32_t a, int32_t b) {
    int32_t r = a % b;
    if (r < 0) r = b > 0 ? r + b : r - b;
    return r;
}

int64_t days_from_civil(int32_t year, uint32_t month, uint32_t day) {
    int32_t era = div_euclid_i32(year, 400);
    int32_t yoe = rem_euclid_i32(year, 400) - (month <= 2 ? 1 : 0);
    if (yoe < 0) {
        era -= 1;
        yoe += 400;
    }
    int32_t mp = static_cast<int32_t>(month) + (month > 2 ? -3 : 9);
    int32_t doy = (153 * mp + 2) / 5 + static_cast<int32_t>(day) - 1;
    int32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146'097 + static_cast<int64_t>(doe) - 719'468;
}

}  // namespace

PartialNetworkTime PartialNetworkTime::from_unix_ms(uint64_t unix_ms) {
    i128 unix_ns = i128_from_u64(unix_ms) * i128_from_u64(1'000'000);
    if (auto full = NetworkTime::from_unix_ns(unix_ns)) return from(*full);
    return PartialNetworkTime{};
}

PartialNetworkTime PartialNetworkTime::from(const NetworkTime& value) {
    PartialNetworkTime out;
    out.year = value.year;
    out.month = value.month;
    out.day = value.day;
    out.hour = value.hour;
    out.minute = value.minute;
    out.second = value.second;
    out.nanosecond = value.nanosecond;
    return out;
}

std::optional<NetworkTime> PartialNetworkTime::to_network_time() const {
    if (!year || !month || !day || !hour || !minute || !second) return std::nullopt;
    NetworkTime out;
    out.year = *year;
    out.month = *month;
    out.day = *day;
    out.hour = *hour;
    out.minute = *minute;
    out.second = *second;
    out.nanosecond = nanosecond.value_or(0);
    return out;
}

std::optional<NetworkTime> NetworkTime::from_unix_ns(i128 unix_ns) {
    if (i128_is_negative(unix_ns)) return std::nullopt;

    // Every Unix time before 2554 fits u64 nanoseconds: one 64-bit
    // division instead of 128-bit ones (software division on Cortex-M).
    uint64_t secs = 0;
    uint32_t nanos = 0;
    if (auto ns = i128_to_u64(unix_ns)) {
        secs = timesync_discipline::div_u64_1e9(*ns);
        nanos = static_cast<uint32_t>(*ns - secs * 1'000'000'000ULL);
    } else {
        // At least 2^64 here: the quotient fits u64 until year ~5.8e11.
        auto q = wide_div::div_wide(static_cast<uint64_t>(unix_ns.hi), unix_ns.lo, 1'000'000'000ULL);
        if (!q) return std::nullopt;
        secs = q->first;
        nanos = static_cast<uint32_t>(q->second);
    }
    // Before 2106 the seconds fit 32 bits and divide in hardware.
    uint64_t days = 0;
    uint32_t sod = 0;
    if (secs <= UINT32_MAX) {
        uint32_t s = static_cast<uint32_t>(secs);
        days = static_cast<uint64_t>(s / 86'400);
        sod = s % 86'400;
    } else {
        days = secs / 86'400;
        sod = static_cast<uint32_t>(secs % 86'400);
    }
    auto civil = civil_from_days(days);
    if (!civil) return std::nullopt;
    auto [year, month, day] = *civil;

    NetworkTime out;
    out.year = year;
    out.month = static_cast<uint8_t>(month);
    out.day = static_cast<uint8_t>(day);
    out.hour = static_cast<uint8_t>(sod / 3'600);
    out.minute = static_cast<uint8_t>((sod % 3'600) / 60);
    out.second = static_cast<uint8_t>(sod % 60);
    out.nanosecond = nanos;
    return out;
}

std::optional<int64_t> NetworkTime::unix_secs() const {
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59 ||
        nanosecond >= 1'000'000'000u) {
        return std::nullopt;
    }
    int64_t days = days_from_civil(year, month, day);
    return days * 86'400 + static_cast<int64_t>(hour) * 3'600 + static_cast<int64_t>(minute) * 60 +
           static_cast<int64_t>(second);
}

std::optional<i128> NetworkTime::as_unix_ns() const {
    auto secs = unix_secs();
    if (!secs) return std::nullopt;
    return i128_from_i64(*secs) * i128_from_u64(1'000'000'000ULL) + i128_from_u64(nanosecond);
}

std::optional<uint64_t> NetworkTime::as_unix_ms() const {
    // ns = secs * 1e9 + nanosecond with 0 <= nanosecond < 1e9, so ns < 0
    // exactly when secs < 0, and ns / 1e6 = secs * 1000 + nanosecond / 1e6:
    // no 128-bit division (a long software routine on Cortex-M).
    auto secs = unix_secs();
    if (!secs || *secs < 0) return std::nullopt;
    uint64_t s = static_cast<uint64_t>(*secs);
    if (s > UINT64_MAX / 1'000) return std::nullopt;
    uint64_t ms = s * 1'000;
    uint64_t add = nanosecond / 1'000'000u;
    if (ms > UINT64_MAX - add) return std::nullopt;
    return ms + add;
}

std::optional<NetworkTime> advance_network_time(const NetworkTime& base, uint64_t elapsed_ns) {
    auto unix_ns = base.as_unix_ns();
    if (!unix_ns) return std::nullopt;
    return NetworkTime::from_unix_ns(*unix_ns + i128_from_u64(elapsed_ns));
}

std::optional<std::tuple<int32_t, uint32_t, uint32_t>> civil_from_days(uint64_t z) {
    z += 719'468;
    // Days fit 32 bits for 11 million years: divide in hardware then.
    uint64_t era = z <= UINT32_MAX ? static_cast<uint64_t>(static_cast<uint32_t>(z) / 146'097u) : z / 146'097;
    // A Gregorian era contains exactly 146097 days. Its remaining
    // arithmetic fits in 32 bits, avoiding repeated software i64 divisions
    // on Cortex-M while retaining the full representable year range.
    uint32_t doe = static_cast<uint32_t>(z - era * 146'097);
    uint32_t yoe = (doe - doe / 1'460 + doe / 36'524 - doe / 146'096) / 365;
    uint64_t y = static_cast<uint64_t>(yoe) + era * 400;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1;
    uint32_t m = mp < 10 ? mp + 3 : mp - 9;
    uint64_t year = y + (m <= 2 ? 1 : 0);
    if (year > static_cast<uint64_t>(INT32_MAX)) return std::nullopt;
    return std::make_tuple(static_cast<int32_t>(year), m, d);
}

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
