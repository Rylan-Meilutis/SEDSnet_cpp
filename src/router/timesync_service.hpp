// Port of the types of src/router/timesync_service.rs (feature `timesync`):
// the router's time sync runtime. Bodies are in router/timesync_service.cpp.
#pragma once

#if SEDSNET_FEATURE_TIMESYNC

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "peer_record.hpp"
#include "router/common.hpp"
#include "router/timesync_v2.hpp"
#include "timesync.hpp"
#include "timesync/clock.hpp"
#include "timesync/slew.hpp"
#include "timesync/tracker.hpp"

namespace sedsnet::router {

/// `PendingTimeSyncRequest`.
struct PendingTimeSyncRequest {
    uint64_t seq = 0;
    uint64_t t1_mono_ms = 0;
    std::string source;
};

/// `RemoteTimeSyncSource`.
struct RemoteTimeSyncSource {
    /// Rust `size_of::<RemoteTimeSyncSource>()` (40 on aarch64-apple-darwin,
    /// 32 on thumbv7em-none-eabihf and arm-linux-androideabi; measured with
    /// rustc 1.99.1 on upstream 6b8f12a), charged by `peer_record`.
    static constexpr size_t RUST_SIZE = sizeof(void*) == 8 ? 40 : 32;
    uint64_t last_sample_mono_ms = 0;
    uint64_t sample_unix_ms = 0;
    std::optional<RouterSideId> side;
    /// Time-base epoch of `sample_unix_ms`.
    uint16_t epoch = 0;
};

/// `TimeSyncRuntime`.
struct TimeSyncRuntime {
    std::optional<timesync::TimeSyncConfig> cfg;
    std::optional<timesync::TimeSyncTracker> tracker;
    timesync::NetworkClock clock;
    timesync::SlewedNetworkClock disciplined_clock;
    peer_record::PeerMap<RemoteTimeSyncSource> remote_sources;
    uint64_t next_seq = 0;
    uint64_t next_announce_mono_ms = 0;
    uint64_t next_request_mono_ms = 0;
    std::optional<PendingTimeSyncRequest> pending_request;
    bool clock_anchored = false;
    TimeSyncV2 v2;
    /// Survives configuration changes: an epoch never goes back.
    EpochState epoch;
    /// The leader `poll_timesync` elected last, kept so the next poll can
    /// refresh it in place.
    std::optional<timesync::TimeSyncLeader> leader_scratch;

    // ---- router/timesync_service.rs ----
    /// `TimeSyncRuntime::new`.
    TimeSyncRuntime(std::optional<timesync::TimeSyncConfig> cfg, std::shared_ptr<std::atomic<uint16_t>> epoch);
};

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_TIMESYNC
