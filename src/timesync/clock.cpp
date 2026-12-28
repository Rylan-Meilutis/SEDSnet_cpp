// Port of src/timesync/clock.rs.
#if SEDSNET_FEATURE_TIMESYNC

#include <array>

#include "timesync.hpp"
#include "timesync_discipline.hpp"

namespace sedsnet::timesync {

namespace {

using SourceRef = NetworkClock::SourceRef;

/// Whether source `name`/`src` is preferred over `current`: lower priority
/// value first, then the lower identifier.
bool prefers(std::string_view name, const NetworkTimeSourceState& src, const SourceRef& current) {
    return src.priority < current.second->priority ||
           (src.priority == current.second->priority && name < current.first);
}

template <class F>
std::optional<SourceRef> best_source(const std::vector<SourceRef>& sources, F predicate) {
    std::optional<SourceRef> best;
    for (const auto& [name, src] : sources) {
        if (predicate(*src) && (!best || prefers(name, *src, *best))) best = SourceRef(name, src);
    }
    return best;
}

bool has_full_time(const NetworkTimeSourceState& src) { return src.time.to_network_time().has_value(); }

uint64_t saturating_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

}  // namespace

NetworkClock::NetworkClock(const NetworkClock& other) {
    for (const auto& [name, src] : other.sources_) {
        sources_.emplace(name, std::make_unique<NetworkTimeSourceState>(*src));
    }
}

NetworkClock& NetworkClock::operator=(const NetworkClock& other) {
    if (this != &other) {
        NetworkClock copy(other);
        sources_ = std::move(copy.sources_);
    }
    return *this;
}

void NetworkClock::update_source(std::string_view source, uint64_t priority, PartialNetworkTime time,
                                 uint64_t updated_mono_ms, uint64_t anchor_mono_ns, std::optional<uint64_t> ttl_ms) {
    (void)try_update_source(source, priority, time, updated_mono_ms, anchor_mono_ns, ttl_ms);
}

Result<void> NetworkClock::try_update_source(std::string_view source, uint64_t priority, PartialNetworkTime time,
                                             uint64_t updated_mono_ms, uint64_t anchor_mono_ns,
                                             std::optional<uint64_t> ttl_ms) {
    SEDS_TRY_ASSIGN(auto update, prepare_source(source, priority, time, updated_mono_ms, anchor_mono_ns, ttl_ms));
    commit_source(std::move(update));
    return Ok();
}

Result<PreparedClockSource> NetworkClock::prepare_source(std::string_view source, uint64_t priority,
                                                         PartialNetworkTime time, uint64_t updated_mono_ms,
                                                         uint64_t anchor_mono_ns,
                                                         std::optional<uint64_t> ttl_ms) const {
    NetworkTimeSourceState state;
    state.priority = priority;
    state.updated_mono_ms = updated_mono_ms;
    state.anchor_mono_ns = anchor_mono_ns;
    state.ttl_ms = ttl_ms;
    state.time = time;
    SEDS_TRY_ASSIGN(auto prepared, peer_record::prepare(sources_, source, std::move(state)));
    return PreparedClockSource{std::move(prepared)};
}

void NetworkClock::commit_source(PreparedClockSource update) { update.value.commit(sources_); }

void NetworkClock::remove_source(std::string_view source) {
    auto it = sources_.find(source);
    if (it != sources_.end()) sources_.erase(it);
}

void NetworkClock::prune_expired(uint64_t now_mono_ms) {
    for (auto it = sources_.begin(); it != sources_.end();) {
        const auto& src = *it->second;
        bool keep = !src.ttl_ms || saturating_sub(now_mono_ms, src.updated_mono_ms) <= *src.ttl_ms;
        it = keep ? std::next(it) : sources_.erase(it);
    }
}

std::optional<uint64_t> NetworkClock::current_unix_ms_from(const std::vector<SourceRef>& sources,
                                                           uint64_t now_mono_ns) {
    if (sources.empty()) return std::nullopt;
    auto full = best_source(sources, has_full_time);
    if (full) {
        auto base = full->second->time.to_network_time();
        auto base_ns = base ? base->as_unix_ns() : std::nullopt;
        if (base_ns) {
            uint64_t elapsed_ns = saturating_sub(now_mono_ns, full->second->anchor_mono_ns);
            // In [0, i64::MAX] the calendar round trip is exact and lands
            // on floor(ns / 1e6); anything else takes the full path.
            auto ns = i128_to_u64(*base_ns + i128_from_u64(elapsed_ns));
            if (ns && *ns <= static_cast<uint64_t>(INT64_MAX)) return timesync_discipline::div_u64_1e6(*ns);
        }
    }
    auto reading = reading_from_sources(sources, now_mono_ns);
    if (!reading) return std::nullopt;
    return reading->unix_time_ms;
}

std::optional<NetworkTimeReading> NetworkClock::reading_from_sources(const std::vector<SourceRef>& sources,
                                                                     uint64_t now_mono_ns) {
    auto full = best_source(sources, has_full_time);
    if (full) {
        if (auto base = full->second->time.to_network_time()) {
            uint64_t elapsed_ns = saturating_sub(now_mono_ns, full->second->anchor_mono_ns);
            if (auto advanced = advance_network_time(*base, elapsed_ns)) {
                return NetworkTimeReading{PartialNetworkTime::from(*advanced), advanced->as_unix_ms()};
            }
        }
    }

    // The best source of each field (year, month, day, hour, minute, second,
    // nanosecond) in one pass, with best_source's preference order.
    std::array<std::optional<SourceRef>, 7> best{};
    for (const auto& [name, src] : sources) {
        const auto& t = src->time;
        const bool present[7] = {t.year.has_value(),   t.month.has_value(),  t.day.has_value(),
                                 t.hour.has_value(),   t.minute.has_value(), t.second.has_value(),
                                 t.nanosecond.has_value()};
        for (size_t i = 0; i < 7; ++i) {
            if (present[i] && (!best[i] || prefers(name, *src, *best[i]))) best[i] = SourceRef(name, src);
        }
    }
    auto pick = [&](size_t i) -> const NetworkTimeSourceState* { return best[i] ? best[i]->second : nullptr; };
    const NetworkTimeSourceState* year = pick(0);
    const NetworkTimeSourceState* month = pick(1);
    const NetworkTimeSourceState* day = pick(2);
    const NetworkTimeSourceState* hour = pick(3);
    const NetworkTimeSourceState* minute = pick(4);
    const NetworkTimeSourceState* second = pick(5);
    const NetworkTimeSourceState* subsec = pick(6);

    PartialNetworkTime merged;
    if (year) merged.year = year->time.year;
    if (month) merged.month = month->time.month;
    if (day) merged.day = day->time.day;
    if (hour) merged.hour = hour->time.hour;
    if (minute) merged.minute = minute->time.minute;
    if (second) merged.second = second->time.second;
    if (subsec) merged.nanosecond = subsec->time.nanosecond;

    const NetworkTimeSourceState* time_src = second ? second : (minute ? minute : hour);
    if (time_src && merged.is_complete_date() && merged.is_complete_time()) {
        if (!merged.nanosecond) merged.nanosecond = 0;
        auto base = merged.to_network_time();
        if (!base) return std::nullopt;
        uint64_t elapsed_ns = saturating_sub(now_mono_ns, time_src->anchor_mono_ns);
        if (auto advanced = advance_network_time(*base, elapsed_ns)) {
            return NetworkTimeReading{PartialNetworkTime::from(*advanced), advanced->as_unix_ms()};
        }
    }

    return NetworkTimeReading{merged, std::nullopt};
}

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
