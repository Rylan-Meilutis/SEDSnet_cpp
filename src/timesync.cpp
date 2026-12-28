// Port of src/timesync.rs.
#if SEDSNET_FEATURE_TIMESYNC

#include "timesync.hpp"

#include "packet.hpp"

namespace sedsnet::timesync {

using namespace detail;

uint64_t encode_timesync_priority(TimeSyncQuality quality) {
    return QUALITY_MARKER | (quality.anchored ? 0 : QUALITY_UNANCHORED) |
           (std::min(quality.priority, QUALITY_PRIORITY_MAX) << QUALITY_PRIORITY_SHIFT) |
           (static_cast<uint64_t>(std::min(quality.stratum, TIMESYNC_MAX_STRATUM)) << QUALITY_STRATUM_SHIFT) |
           static_cast<uint64_t>(quality.upstream);
}

TimeSyncQuality decode_timesync_quality(uint64_t priority, uint64_t time_ms) {
    const bool plausible = time_ms >= TIMESYNC_UTC_FLOOR_MS;
    TimeSyncQuality out;
    if ((priority & QUALITY_MARKER) == 0) {
        out.anchored = plausible;
        out.stratum = plausible ? TIMESYNC_LEGACY_STRATUM : 0;
        out.priority = priority;
        out.upstream = 0;
        return out;
    }
    out.anchored = plausible && (priority & QUALITY_UNANCHORED) == 0;
    out.stratum = static_cast<uint8_t>((priority >> QUALITY_STRATUM_SHIFT) & 0xF);
    out.priority = (priority >> QUALITY_PRIORITY_SHIFT) & QUALITY_PRIORITY_MAX;
    out.upstream = static_cast<uint32_t>(priority);
    return out;
}

uint32_t timesync_sender_tag(std::string_view sender) { return packet::sender_address_u32(sender); }

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
