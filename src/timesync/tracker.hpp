// Port of src/timesync/tracker.rs: time sync tracker (source table, leader
// election and announce priority). Included by timesync.hpp.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "error.hpp"
#include "packet.hpp"
#include "peer_record.hpp"

namespace sedsnet::timesync {

/// `PreparedTrackerSource<'a>` (`pub(crate)`): a staged announce update.
struct PreparedTrackerSource {
    bool ignore = false;
    std::string_view sender;
    uint64_t priority = 0;
    uint64_t recv_ms = 0;
    uint64_t time_ms = 0;
    std::optional<peer_record::Prepared<TimeSyncSource>> insert;
};

/// Tracks remote time sources and performs leader/source selection decisions.
class TimeSyncTracker {
public:
    /// Creates a tracker with the supplied time sync configuration.
    static TimeSyncTracker make(TimeSyncConfig cfg);

    TimeSyncTracker(const TimeSyncTracker& other);
    TimeSyncTracker& operator=(const TimeSyncTracker& other);
    TimeSyncTracker(TimeSyncTracker&&) = default;
    TimeSyncTracker& operator=(TimeSyncTracker&&) = default;

    /// Declares whether local candidate time is traceable to UTC. Defaults to
    /// `false`; anchored remote sources then outrank the local candidate.
    void set_local_time_anchored(bool anchored) { local_anchored_ = anchored; }

    /// Sets the sender name downstream announces use to name this node as
    /// their source. (`pub(crate)` upstream.)
    void set_local_sender(std::string_view sender);

    /// Returns the tracker's active configuration.
    TimeSyncConfig config() const { return cfg_; }

    /// (`pub(crate)` upstream.)
    void set_step_policy(std::optional<uint64_t> step_threshold_ms, std::optional<uint32_t> reference_slew_ppm);

    /// Returns the currently selected remote source, if any.
    const TimeSyncSource* current_source() const;

    /// Removes stale sources and re-runs source selection.
    TimeSyncUpdate refresh(uint64_t now_ms);

    /// Returns the best currently active remote source: anchored time first, then
    /// priority, stratum and sender ID. Sources that follow this node, or exceed
    /// [`TIMESYNC_MAX_STRATUM`], are never selected.
    const TimeSyncSource* best_active_source(uint64_t now_ms) const;

    /// Returns the effective local candidate priority if the node may lead at `now_ms`.
    std::optional<uint64_t> local_candidate_priority(uint64_t now_ms, bool has_usable_time) const;

    /// Returns the elected leader between the local node and active remote sources.
    std::optional<TimeSyncLeader> leader(uint64_t now_ms, bool has_usable_time) const;

    /// [`Self::leader`] into `out`, reusing its sender buffer: no allocation
    /// while the same remote stays elected. (`pub(crate)` upstream.)
    void leader_into(uint64_t now_ms, bool has_usable_time, std::optional<TimeSyncLeader>& out) const;

    /// Whether [`Self::leader`] is a remote source (no allocation). (`pub(crate)` upstream.)
    bool leader_is_remote(uint64_t now_ms, bool has_usable_time) const;

    /// Returns the priority to advertise in local announce packets when leading.
    std::optional<uint64_t> local_announce_priority(uint64_t now_ms, bool has_usable_time) const;

    /// One poll's election: [`Self::refresh`], then [`Self::leader`] into
    /// `leader` (reusing its sender buffer) and returns
    /// [`Self::local_announce_priority`], selecting the best source once.
    /// (`pub(crate)` upstream.)
    std::optional<uint64_t> poll_election(uint64_t now_ms, bool has_usable_time, std::optional<TimeSyncLeader>& leader);

    /// Returns `true` when the local node should currently emit announce packets.
    bool should_announce(uint64_t now_ms, bool has_usable_time) const {
        return local_announce_priority(now_ms, has_usable_time).has_value();
    }

    /// Returns `true` when the local node should currently answer incoming requests.
    bool should_serve(uint64_t now_ms, bool has_usable_time) const { return should_announce(now_ms, has_usable_time); }

    /// Updates tracker state from an incoming announce packet.
    Result<TimeSyncUpdate> handle_announce(const Packet& pkt, uint64_t recv_ms);

    /// (`pub(crate)` upstream.)
    Result<PreparedTrackerSource> prepare_source(std::string_view sender, TimeSyncAnnounceFields ann,
                                                 uint64_t recv_ms) const;
    /// (`pub(crate)` upstream.)
    TimeSyncUpdate commit_source(PreparedTrackerSource update);

    /// Returns `true` when the current remote source is still within the active timeout window.
    bool is_source_active(uint64_t now_ms) const;

private:
    TimeSyncTracker() = default;

    /// A borrowed [`TimeSyncLeader`] (`LeaderRef<'a>`).
    struct LeaderRef {
        bool local = false;
        uint64_t priority = 0;
        const TimeSyncSource* remote = nullptr;
    };

    static const TimeSyncSource* best_of(const peer_record::PeerMap<TimeSyncSource>& sources,
                                         const TimeSyncConfig& cfg, uint32_t local_tag, uint64_t now_ms);
    bool is_candidate(const TimeSyncSource& src, uint64_t now_ms) const;
    std::optional<uint64_t> local_candidate_priority_with(const TimeSyncSource* best, bool has_usable_time) const;
    std::optional<LeaderRef> leader_ref(uint64_t now_ms, bool has_usable_time) const;
    std::optional<LeaderRef> leader_ref_with(const TimeSyncSource* remote, bool has_usable_time) const;
    uint64_t announce_priority_for(uint64_t priority, uint64_t now_ms) const;
    static void store_leader(const std::optional<LeaderRef>& elected, std::optional<TimeSyncLeader>& out);
    static bool source_is_active(const TimeSyncSource& src, uint64_t now_ms, uint64_t timeout_ms);
    TimeSyncUpdate reselect_source(uint64_t now_ms);

    TimeSyncConfig cfg_;
    std::string local_id_;
    peer_record::PeerMap<TimeSyncSource> sources_;
    std::optional<std::string> current_source_;
    bool local_anchored_ = false;
    uint32_t local_tag_ = 0;
};

}  // namespace sedsnet::timesync
