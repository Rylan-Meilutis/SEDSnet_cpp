// Port of the types of src/router/replay_window.rs: per-source anti-replay
// windows over application frame origins (RFC 6479 ring bitmaps). Bodies are
// in router/replay_window.cpp.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "../config.hpp"
#include "diagnostics.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

/// `WINDOW`.
inline constexpr size_t WINDOW = config::RX_REPLAY_WINDOW;
/// `WORDS`.
inline constexpr size_t WORDS = WINDOW / 64;
static_assert(WINDOW >= 128 && WINDOW <= 16'384 && (WINDOW & (WINDOW - 1)) == 0,
              "RX_REPLAY_WINDOW must be a power of two from 128 to 16384");

/// The verdict on a reliable frame's origin (`ReplayVerdict`).
enum class ReplayVerdict {
    /// Not seen before: deliver it (now marked).
    New,
    /// Already accepted: do not deliver again; receipt it as before.
    Duplicate,
    /// Below the window floor or from the source's previous epoch: drop it
    /// without delivery and without a receipt.
    Stale,
    /// Every source slot is in use by a recently heard source: the caller
    /// judges the frame by packet ID instead.
    Deferred,
};

/// An application frame's source address, origin and timestamp
/// (`RemoteOrigin`).
struct RemoteOrigin {
    uint32_t source = 0;
    wire_format::ReliableOrigin origin;
    uint64_t timestamp_ms = 0;

    // ---- router/replay_window.rs ----
    static std::optional<RemoteOrigin> of_frame(const wire_format::RoutingFrameInfo& info);

    friend bool operator==(const RemoteOrigin&, const RemoteOrigin&) = default;
};

/// `block`.
uint16_t block(uint16_t seq);

/// `ReplayPeer`.
struct ReplayPeer {
    uint32_t source = 0;
    uint16_t epoch = 0;
    uint16_t prev_epoch = 0;
    uint16_t hwm = 0;
    uint64_t last_ms = 0;
    /// Newest timestamp of a frame accepted in this epoch.
    uint64_t max_ts = 0;
    /// After a restart with the same epoch: the previous run's newest
    /// timestamp. Frames stamped at or before it are that run's copies.
    /// 0: none.
    uint64_t old_run_ts = 0;
    /// Ring bitmap (RFC 6479): sequence `s` is bit `s % 64` of word
    /// `(s / 64) % WORDS`.
    std::array<uint64_t, WORDS> bits{};

    // ---- router/replay_window.rs ----
    static ReplayPeer start(uint32_t source, wire_format::ReliableOrigin origin, uint64_t ts, uint16_t prev_epoch,
                            uint64_t now_ms);
    static std::pair<size_t, uint64_t> slot(uint16_t seq);
    void mark(uint16_t seq);
    ReplayVerdict check(uint16_t seq);
    void forget(uint16_t seq);
};

/// Anti-replay windows of every source this router accepts reliable frames
/// from (`ReplayTable`; at most `RX_REPLAY_PEERS`, allocated as sources
/// appear).
struct ReplayTable {
    std::vector<ReplayPeer> peers;
    diagnostics::AntiReplayStats stats;

    // ---- router/replay_window.rs ----
    ReplayVerdict check(RemoteOrigin remote, uint64_t now_ms);
    ReplayVerdict check_inner(RemoteOrigin remote, uint64_t now_ms);
    void forget(uint32_t source, wire_format::ReliableOrigin origin);
};

/// Entropy mixed into the boot epoch of every router created afterwards
/// (`BOOT_ENTROPY`). Bits 0..16: entropy folded to 16 bits, or the fixed
/// epoch when `BOOT_EPOCH_FIXED` is set.
inline std::atomic<uint32_t> BOOT_ENTROPY{0};
inline constexpr uint32_t BOOT_EPOCH_FIXED = uint32_t{1} << 16;

/// `set_boot_entropy` (public: `router::set_boot_entropy`).
void set_boot_entropy(uint32_t entropy);
/// `set_boot_epoch` (public: `router::set_boot_epoch`).
void set_boot_epoch(uint16_t epoch);
/// `boot_epoch`: the boot epoch stamped on every reliable frame a new router
/// originates.
uint16_t boot_epoch(uint64_t now_ms, uint64_t instance_seq);

}  // namespace sedsnet::router
