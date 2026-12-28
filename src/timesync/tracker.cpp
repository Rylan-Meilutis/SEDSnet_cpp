// Port of src/timesync/tracker.rs.
#if SEDSNET_FEATURE_TIMESYNC

#include "config/tuning.hpp"
#include "timesync.hpp"

namespace sedsnet::timesync {

namespace {
uint64_t sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }
}  // namespace

TimeSyncTracker TimeSyncTracker::make(TimeSyncConfig cfg) {
    TimeSyncTracker out;
    out.cfg_ = cfg;
    out.local_id_ = config::runtime_device_identifier();
    out.local_tag_ = timesync_sender_tag(out.local_id_);
    return out;
}

TimeSyncTracker::TimeSyncTracker(const TimeSyncTracker& other)
    : cfg_(other.cfg_),
      local_id_(other.local_id_),
      current_source_(other.current_source_),
      local_anchored_(other.local_anchored_),
      local_tag_(other.local_tag_) {
    for (const auto& [name, src] : other.sources_) sources_.emplace(name, std::make_unique<TimeSyncSource>(*src));
}

TimeSyncTracker& TimeSyncTracker::operator=(const TimeSyncTracker& other) {
    if (this != &other) *this = TimeSyncTracker(other);
    return *this;
}

void TimeSyncTracker::set_local_sender(std::string_view sender) { local_tag_ = timesync_sender_tag(sender); }

void TimeSyncTracker::set_step_policy(std::optional<uint64_t> step_threshold_ms,
                                      std::optional<uint32_t> reference_slew_ppm) {
    if (step_threshold_ms) cfg_.step_threshold_ms = *step_threshold_ms;
    if (reference_slew_ppm) cfg_.reference_slew_ppm = *reference_slew_ppm;
}

const TimeSyncSource* TimeSyncTracker::current_source() const {
    if (!current_source_) return nullptr;
    auto it = sources_.find(*current_source_);
    return it == sources_.end() ? nullptr : it->second.get();
}

TimeSyncUpdate TimeSyncTracker::refresh(uint64_t now_ms) {
    for (auto it = sources_.begin(); it != sources_.end();) {
        it = source_is_active(*it->second, now_ms, cfg_.source_timeout_ms) ? std::next(it) : sources_.erase(it);
    }
    return reselect_source(now_ms);
}

const TimeSyncSource* TimeSyncTracker::best_active_source(uint64_t now_ms) const {
    return best_of(sources_, cfg_, local_tag_, now_ms);
}

const TimeSyncSource* TimeSyncTracker::best_of(const peer_record::PeerMap<TimeSyncSource>& sources,
                                               const TimeSyncConfig& cfg, uint32_t local_tag, uint64_t now_ms) {
    const TimeSyncSource* best = nullptr;
    std::tuple<bool, uint64_t, uint8_t> best_rank{};
    for (const auto& [name, boxed] : sources) {
        const TimeSyncSource& src = *boxed;
        const TimeSyncQuality quality = src.quality();
        if (!(source_is_active(src, now_ms, cfg.source_timeout_ms) && quality.upstream != local_tag &&
              quality.stratum <= TIMESYNC_MAX_STRATUM)) {
            continue;
        }
        const auto rank = quality.rank();
        // Lowest rank, then lowest sender; the first of equals wins (as min_by).
        if (best == nullptr || rank < best_rank || (rank == best_rank && src.sender < best->sender)) {
            best = &src;
            best_rank = rank;
        }
    }
    return best;
}

bool TimeSyncTracker::is_candidate(const TimeSyncSource& src, uint64_t now_ms) const {
    const TimeSyncQuality quality = src.quality();
    return source_is_active(src, now_ms, cfg_.source_timeout_ms) && quality.upstream != local_tag_ &&
           quality.stratum <= TIMESYNC_MAX_STRATUM;
}

std::optional<uint64_t> TimeSyncTracker::local_candidate_priority(uint64_t now_ms, bool has_usable_time) const {
    return local_candidate_priority_with(best_active_source(now_ms), has_usable_time);
}

std::optional<uint64_t> TimeSyncTracker::local_candidate_priority_with(const TimeSyncSource* best,
                                                                       bool has_usable_time) const {
    // Local UTC also outranks an unanchored remote for opportunistic roles.
    auto remote_may_lead = [&]() { return best != nullptr && (!local_anchored_ || best->quality().anchored); };
    switch (cfg_.role) {
        case TimeSyncRole::Consumer:
            if (has_usable_time && cfg_.consumer_promotion_enabled && !remote_may_lead()) return cfg_.priority;
            return std::nullopt;
        case TimeSyncRole::Source: return cfg_.priority;
        case TimeSyncRole::Auto:
            if (has_usable_time && !remote_may_lead()) return cfg_.priority;
            return std::nullopt;
    }
    return std::nullopt;
}

std::optional<TimeSyncLeader> TimeSyncTracker::leader(uint64_t now_ms, bool has_usable_time) const {
    auto elected = leader_ref(now_ms, has_usable_time);
    if (!elected) return std::nullopt;
    if (elected->local) return TimeSyncLeader::Local(elected->priority);
    return TimeSyncLeader::Remote(*elected->remote);
}

void TimeSyncTracker::leader_into(uint64_t now_ms, bool has_usable_time, std::optional<TimeSyncLeader>& out) const {
    store_leader(leader_ref(now_ms, has_usable_time), out);
}

bool TimeSyncTracker::leader_is_remote(uint64_t now_ms, bool has_usable_time) const {
    auto elected = leader_ref(now_ms, has_usable_time);
    return elected && !elected->local;
}

std::optional<TimeSyncTracker::LeaderRef> TimeSyncTracker::leader_ref(uint64_t now_ms, bool has_usable_time) const {
    return leader_ref_with(best_active_source(now_ms), has_usable_time);
}

std::optional<TimeSyncTracker::LeaderRef> TimeSyncTracker::leader_ref_with(const TimeSyncSource* remote,
                                                                           bool has_usable_time) const {
    auto local_priority = local_candidate_priority_with(remote, has_usable_time);
    if (local_priority && remote) {
        const std::tuple<bool, uint64_t, uint8_t> local{!local_anchored_, *local_priority, 0};
        const auto remote_rank = remote->quality().rank();
        if (local < remote_rank || (local == remote_rank && local_id_ < remote->sender)) {
            return LeaderRef{true, *local_priority, nullptr};
        }
        return LeaderRef{false, 0, remote};
    }
    if (local_priority) return LeaderRef{true, *local_priority, nullptr};
    if (remote) return LeaderRef{false, 0, remote};
    return std::nullopt;
}

std::optional<uint64_t> TimeSyncTracker::local_announce_priority(uint64_t now_ms, bool has_usable_time) const {
    auto elected = leader_ref(now_ms, has_usable_time);
    if (!elected || !elected->local) return std::nullopt;
    return announce_priority_for(elected->priority, now_ms);
}

uint64_t TimeSyncTracker::announce_priority_for(uint64_t priority, uint64_t now_ms) const {
    bool tie_exists = false;
    for (const auto& [name, src] : sources_) {
        if (!is_candidate(*src, now_ms)) continue;
        const TimeSyncQuality q = src->quality();
        if (q.priority == priority && q.stratum == 0 && q.anchored == local_anchored_) {
            tie_exists = true;
            break;
        }
    }
    return tie_exists ? sat_sub(priority, 1) : priority;
}

std::optional<uint64_t> TimeSyncTracker::poll_election(uint64_t now_ms, bool has_usable_time,
                                                       std::optional<TimeSyncLeader>& leader) {
    const uint64_t timeout_ms = cfg_.source_timeout_ms;
    for (auto it = sources_.begin(); it != sources_.end();) {
        it = source_is_active(*it->second, now_ms, timeout_ms) ? std::next(it) : sources_.erase(it);
    }
    const TimeSyncSource* best = best_of(sources_, cfg_, local_tag_, now_ms);
    const bool same = best == nullptr ? !current_source_.has_value()
                                      : (current_source_.has_value() && *current_source_ == best->sender);
    if (!same) current_source_ = best ? std::optional<std::string>(best->sender) : std::nullopt;
    auto elected = leader_ref_with(best, has_usable_time);
    store_leader(elected, leader);
    if (elected && elected->local) return announce_priority_for(elected->priority, now_ms);
    return std::nullopt;
}

void TimeSyncTracker::store_leader(const std::optional<LeaderRef>& elected, std::optional<TimeSyncLeader>& out) {
    if (!elected) {
        out.reset();
        return;
    }
    if (elected->local) {
        out = TimeSyncLeader::Local(elected->priority);
        return;
    }
    const TimeSyncSource& src = *elected->remote;
    if (out && out->is_remote()) {
        TimeSyncSource& dst = out->remote;
        dst.sender = src.sender;  // clone_from: reuses the buffer
        dst.priority = src.priority;
        dst.last_announce_ms = src.last_announce_ms;
        dst.last_time_ms = src.last_time_ms;
    } else {
        out = TimeSyncLeader::Remote(src);
    }
}

Result<TimeSyncUpdate> TimeSyncTracker::handle_announce(const Packet& pkt, uint64_t recv_ms) {
    SEDS_TRY_ASSIGN(auto ann, decode_timesync_announce(pkt));
    if (pkt.sender() == std::string_view(local_id_)) return TimeSyncUpdate::NoChange;
    SEDS_TRY_ASSIGN(auto update, prepare_source(pkt.sender(), ann, recv_ms));
    return commit_source(std::move(update));
}

Result<PreparedTrackerSource> TimeSyncTracker::prepare_source(std::string_view sender, TimeSyncAnnounceFields ann,
                                                              uint64_t recv_ms) const {
    PreparedTrackerSource out;
    out.ignore = sender == std::string_view(local_id_);
    if (!out.ignore && sources_.find(sender) == sources_.end()) {
        TimeSyncSource incoming;
        SEDS_TRY_ASSIGN(incoming.sender, peer_record::try_string(sender));
        incoming.priority = ann.priority;
        incoming.last_announce_ms = recv_ms;
        incoming.last_time_ms = ann.time_ms;
        SEDS_TRY_ASSIGN(auto prepared, peer_record::prepare(sources_, sender, std::move(incoming)));
        out.insert = std::move(prepared);
    }
    out.sender = sender;
    out.priority = ann.priority;
    out.recv_ms = recv_ms;
    out.time_ms = ann.time_ms;
    return out;
}

TimeSyncUpdate TimeSyncTracker::commit_source(PreparedTrackerSource update) {
    if (update.ignore) return TimeSyncUpdate::NoChange;
    if (update.insert) {
        update.insert->commit(sources_);
    } else {
        // "prepared source remains present"
        TimeSyncSource& source = *sources_.find(update.sender)->second;
        source.priority = update.priority;
        source.last_announce_ms = update.recv_ms;
        source.last_time_ms = update.time_ms;
    }
    return reselect_source(update.recv_ms);
}

bool TimeSyncTracker::is_source_active(uint64_t now_ms) const {
    const TimeSyncSource* src = current_source();
    return src != nullptr && source_is_active(*src, now_ms, cfg_.source_timeout_ms);
}

bool TimeSyncTracker::source_is_active(const TimeSyncSource& src, uint64_t now_ms, uint64_t timeout_ms) {
    return sat_sub(now_ms, src.last_announce_ms) <= timeout_ms;
}

TimeSyncUpdate TimeSyncTracker::reselect_source(uint64_t now_ms) {
    // Compare in place: the selection rarely changes, and copying the
    // sender names allocated on every time sync poll.
    const TimeSyncSource* best = best_active_source(now_ms);
    const bool same = best == nullptr ? !current_source_.has_value()
                                      : (current_source_.has_value() && *current_source_ == best->sender);
    if (same) return TimeSyncUpdate::NoChange;
    current_source_ = best ? std::optional<std::string>(best->sender) : std::nullopt;
    return TimeSyncUpdate::SourceChanged;
}

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
