// Port of src/timesync/network_time.rs: partial and complete network time
// values and civil calendar conversion. Included by timesync.hpp.
#pragma once

#include <cstdint>
#include <optional>
#include <tuple>

#include "i128_ops.hpp"

namespace sedsnet::timesync {

struct NetworkTime;

/// Partial calendar/time-of-day reading assembled from one or more sources.
struct PartialNetworkTime {
    /// Calendar year, if known.
    std::optional<int32_t> year;
    /// Calendar month in the range `1..=12`, if known.
    std::optional<uint8_t> month;
    /// Day of month in the range `1..=31`, if known.
    std::optional<uint8_t> day;
    /// Hour of day in the range `0..=23`, if known.
    std::optional<uint8_t> hour;
    /// Minute in the range `0..=59`, if known.
    std::optional<uint8_t> minute;
    /// Second in the range `0..=59`, if known.
    std::optional<uint8_t> second;
    /// Nanosecond within the current second, if known.
    std::optional<uint32_t> nanosecond;

    /// Builds a complete partial-time value from Unix milliseconds when conversion succeeds.
    static PartialNetworkTime from_unix_ms(uint64_t unix_ms);
    /// `From<NetworkTime>`.
    static PartialNetworkTime from(const NetworkTime& value);

    /// Returns `true` when year, month, and day are all present.
    bool is_complete_date() const { return year.has_value() && month.has_value() && day.has_value(); }
    /// Returns `true` when hour, minute, and second are all present.
    bool is_complete_time() const { return hour.has_value() && minute.has_value() && second.has_value(); }
    /// Converts this value into a full [`NetworkTime`] when all required fields are present.
    std::optional<NetworkTime> to_network_time() const;

    bool operator==(const PartialNetworkTime&) const = default;
};

/// Fully specified calendar and time-of-day in UTC-like Unix time representation.
struct NetworkTime {
    /// Calendar year.
    int32_t year = 0;
    /// Calendar month in the range `1..=12`.
    uint8_t month = 0;
    /// Day of month in the range `1..=31`.
    uint8_t day = 0;
    /// Hour of day in the range `0..=23`.
    uint8_t hour = 0;
    /// Minute in the range `0..=59`.
    uint8_t minute = 0;
    /// Second in the range `0..=59`.
    uint8_t second = 0;
    /// Nanosecond within the current second.
    uint32_t nanosecond = 0;

    /// Converts a non-negative Unix nanosecond timestamp into calendar/time fields.
    static std::optional<NetworkTime> from_unix_ns(i128 unix_ns);
    /// Converts this calendar/time value into Unix nanoseconds if the fields are valid.
    std::optional<i128> as_unix_ns() const;
    /// Converts this calendar/time value into non-negative Unix milliseconds.
    std::optional<uint64_t> as_unix_ms() const;

    bool operator==(const NetworkTime&) const = default;

private:
    /// Whole Unix seconds of valid fields (fits i64 for every i32 year).
    std::optional<int64_t> unix_secs() const;
};

/// Best-effort current network-time reading from the assembled clock state.
struct NetworkTimeReading {
    /// Partial or complete calendar/time-of-day reading.
    PartialNetworkTime time;
    /// Absolute Unix milliseconds when the reading is complete enough to derive them.
    std::optional<uint64_t> unix_time_ms;

    bool operator==(const NetworkTimeReading&) const = default;
};

/// Advances a complete [`NetworkTime`] forward by an elapsed monotonic duration.
/// (`pub(crate)` upstream.)
std::optional<NetworkTime> advance_network_time(const NetworkTime& base, uint64_t elapsed_ns);

/// `civil_from_days` (`pub(super)` upstream; visible for the tests).
std::optional<std::tuple<int32_t, uint32_t, uint32_t>> civil_from_days(uint64_t z);

}  // namespace sedsnet::timesync
