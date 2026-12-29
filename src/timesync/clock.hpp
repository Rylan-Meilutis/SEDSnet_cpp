// Port of src/timesync/clock.rs: network clock source table and leader
// election helpers. Included by timesync.hpp.
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "error.hpp"
#include "peer_record.hpp"
#include "timesync/network_time.hpp"

namespace sedsnet::timesync {

/// `NetworkTimeSourceState` (private upstream; named here because the
/// source table's type spells it).
struct NetworkTimeSourceState {
    /// Rust `size_of::<NetworkTimeSourceState>()` (72 on 32-bit ARM and
    /// 64-bit targets alike; measured with rustc 1.99.1 on
    /// thumbv7em-none-eabihf and aarch64-apple-darwin), charged by
    /// `peer_record`.
    static constexpr size_t RUST_SIZE = 72;
    uint64_t priority = 0;
    uint64_t updated_mono_ms = 0;
    uint64_t anchor_mono_ns = 0;
    std::optional<uint64_t> ttl_ms;
    PartialNetworkTime time;
};

/// `PreparedClockSource<'a>` (`pub(crate)`): a staged source update.
struct PreparedClockSource {
    peer_record::Prepared<NetworkTimeSourceState> value;
};

/// Aggregates multiple partial or complete time sources into a current network-time reading.
class NetworkClock {
public:
    NetworkClock() = default;
    NetworkClock(const NetworkClock& other);
    NetworkClock& operator=(const NetworkClock& other);
    NetworkClock(NetworkClock&&) = default;
    NetworkClock& operator=(NetworkClock&&) = default;

    /// Inserts or replaces a named source used when assembling current network time.
    /// Keeps the historical infallible signature: failure preserves the
    /// previous reading instead of publishing a partially replaced source.
    void update_source(std::string_view source, uint64_t priority, PartialNetworkTime time, uint64_t updated_mono_ms,
                       uint64_t anchor_mono_ns, std::optional<uint64_t> ttl_ms);

    /// Fallible source update. Allocation refusal preserves the prior reading.
    Result<void> try_update_source(std::string_view source, uint64_t priority, PartialNetworkTime time,
                                   uint64_t updated_mono_ms, uint64_t anchor_mono_ns, std::optional<uint64_t> ttl_ms);

    /// (`pub(crate)` upstream.)
    Result<PreparedClockSource> prepare_source(std::string_view source, uint64_t priority, PartialNetworkTime time,
                                               uint64_t updated_mono_ms, uint64_t anchor_mono_ns,
                                               std::optional<uint64_t> ttl_ms) const;
    /// (`pub(crate)` upstream.)
    void commit_source(PreparedClockSource update);

    /// Removes a previously registered source by identifier.
    void remove_source(std::string_view source);

    /// Drops sources whose optional TTL has expired relative to `now_mono_ms`.
    void prune_expired(uint64_t now_mono_ms);

    /// Returns the best current reading by preferring complete sources, then merging partial ones.
    std::optional<NetworkTimeReading> current_time(uint64_t now_mono_ns) const {
        return current_time_filtered(now_mono_ns, [](std::string_view) { return true; });
    }

    /// `current_time_filtered(..).unix_time_ms` without building the calendar
    /// reading in the usual case (a complete source and a time before 2262).
    /// (`pub(crate)` upstream.)
    template <class Keep>
    std::optional<uint64_t> current_unix_ms_filtered(uint64_t now_mono_ns, Keep&& keep) const {
        auto sources = filtered_sources(keep);
        return current_unix_ms_from(sources, now_mono_ns);
    }

    /// Like [`Self::current_time`], using only sources whose identifier
    /// passes `keep`. (`pub(crate)` upstream.)
    template <class Keep>
    std::optional<NetworkTimeReading> current_time_filtered(uint64_t now_mono_ns, Keep&& keep) const {
        auto sources = filtered_sources(keep);
        if (sources.empty()) return std::nullopt;
        return reading_from_sources(sources, now_mono_ns);
    }

    /// (name, state) pairs in identifier order.
    using SourceRef = std::pair<std::string_view, const NetworkTimeSourceState*>;

private:
    /// Sources whose identifier passes `keep`, in identifier order.
    template <class Keep>
    std::vector<SourceRef> filtered_sources(Keep& keep) const {
        std::vector<SourceRef> out;
        for (const auto& [name, src] : sources_) {
            if (keep(std::string_view(name))) out.emplace_back(std::string_view(name), src.get());
        }
        return out;
    }
    static std::optional<uint64_t> current_unix_ms_from(const std::vector<SourceRef>& sources, uint64_t now_mono_ns);
    static std::optional<NetworkTimeReading> reading_from_sources(const std::vector<SourceRef>& sources,
                                                                  uint64_t now_mono_ns);

    peer_record::PeerMap<NetworkTimeSourceState> sources_;
};

}  // namespace sedsnet::timesync
