// Port of src/timesync/status.rs.
#if SEDSNET_FEATURE_TIMESYNC

#include <algorithm>

#include "timesync.hpp"

namespace sedsnet::timesync {

const char* step_reason_name(TimeSyncStepReason reason) {
    switch (reason) {
        case TimeSyncStepReason::LocalSource: return "local_source";
        case TimeSyncStepReason::Explicit: return "explicit";
        case TimeSyncStepReason::UtcAnchor: return "utc_anchor";
        case TimeSyncStepReason::SourceEpoch: return "source_epoch";
        case TimeSyncStepReason::Resync: return "resync";
        case TimeSyncStepReason::Diverged: return "diverged";
        case TimeSyncStepReason::Renamed: return "renamed";
        case TimeSyncStepReason::Joined: return "joined";
        case TimeSyncStepReason::Raised: return "raised";
    }
    return "";
}

bool NetworkStampAge::is_fresh(uint64_t max_age_ms, uint64_t max_ahead_ms) const {
    switch (kind) {
        case Kind::Age: {
            const int64_t ahead = static_cast<int64_t>(std::min<uint64_t>(max_ahead_ms, INT64_MAX));
            const int64_t age = static_cast<int64_t>(std::min<uint64_t>(max_age_ms, INT64_MAX));
            return age_ms >= -ahead && age_ms <= age;
        }
        case Kind::NewerEpoch: return since_ms <= max_age_ms;
        case Kind::OlderEpoch:
        case Kind::NoTime: return false;
    }
    return false;
}

uint8_t TimeSyncStatus::health_byte() const {
    uint8_t low = error_bound_ns == UINT64_MAX
                      ? 127
                      : static_cast<uint8_t>(
                            std::min<uint8_t>(timesync_discipline::encode_error_code(error_bound_ns), 125) + 1);
    return static_cast<uint8_t>(low | (timesync_discipline::sync_state_is_synced(state) ? 0x80 : 0));
}

std::optional<std::pair<bool, uint64_t>> decode_health_byte(uint8_t byte) {
    const uint8_t low = byte & 0x7F;
    if (low == 0) return std::nullopt;
    const uint64_t bound =
        low == 127 ? UINT64_MAX : timesync_discipline::decode_error_code(static_cast<uint8_t>(low - 1));
    return std::make_pair((byte & 0x80) != 0, bound);
}

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
