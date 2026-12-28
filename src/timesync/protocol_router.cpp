// Port of the router-facing helpers of src/timesync/protocol.rs
// (`send_timesync_announce`, `send_timesync_request`,
// `send_timesync_response`). They are split from timesync/protocol.cpp so the
// packet codec object does not pull the router into programs that only
// encode and decode time sync packets.
#if SEDSNET_FEATURE_TIMESYNC

#include "router.hpp"
#include "timesync.hpp"

namespace sedsnet::timesync {

/// Queues a time sync announce message through the router telemetry path.
Result<void> send_timesync_announce(const router::Router& router, uint64_t priority, uint64_t time_ms) {
    const uint64_t words[2] = {priority, time_ms};
    return router.log_ts<uint64_t>(DataType::TIME_SYNC_ANNOUNCE, time_ms, words);
}

/// Queues a time sync request message through the router telemetry path.
Result<void> send_timesync_request(const router::Router& router, uint64_t seq, uint64_t t1_ms) {
    const uint64_t words[2] = {seq, t1_ms};
    return router.log_ts<uint64_t>(DataType::TIME_SYNC_REQUEST, t1_ms, words);
}

/// Queues a time sync response message through the router telemetry path.
Result<void> send_timesync_response(const router::Router& router, uint64_t seq, uint64_t t1_ms, uint64_t t2_ms,
                                    uint64_t t3_ms) {
    const uint64_t words[4] = {seq, t1_ms, t2_ms, t3_ms};
    return router.log_ts<uint64_t>(DataType::TIME_SYNC_RESPONSE, t3_ms, words);
}

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
