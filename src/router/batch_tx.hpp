// Port of the types of src/router/batch_tx.rs (feature `batch-delta`):
// router-owned delta batching on side egress. Bodies are in
// router/batch_tx.cpp.
#pragma once

#if SEDSNET_FEATURE_BATCH_DELTA

#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "router/common.hpp"
#include "wire_bundle/batch.hpp"

namespace sedsnet::router {

/// The refusal a frame gets when it must wait for a batch the side has not
/// taken yet (`BATCH_BUSY`): transient, so the frame is retried like any
/// refused frame.
inline TelemetryError batch_busy() { return TelemetryError::Io("side tx busy"); }

/// Smallest useful room left for one more item (`MIN_ITEM_ROOM`); below it a
/// batch goes out without waiting for its delay.
inline constexpr size_t MIN_ITEM_ROOM = 6;

/// One side's batch waiting to go out (`PendingBatch`).
struct PendingBatch {
    wire_bundle::batch::BatchWriter writer;
    /// When the oldest item joined.
    uint64_t first_ms = 0;
    /// The items in order, sent alone when only one joined or when the
    /// side's peers no longer take batches.
    std::vector<std::pair<SharedBytes, DataType>> frames;
    /// Highest item priority, handed to priority-aware side callbacks.
    uint8_t priority = 0;
    size_t budget = 0;

    // ---- router/batch_tx.rs ----
    static PendingBatch make(size_t budget, uint64_t now);
    PendingBatch rest(size_t from) const;
};

/// Exempt flags by type, one atomic load per frame (`EXEMPT_CACHE`): slot
/// word `id << 16 | generation << 1 | exempt`, initially `u32::MAX`.
/// Defined in router/batch_tx.cpp.
extern std::atomic<uint32_t> EXEMPT_CACHE[32];

// ---- router/batch_tx.rs (free functions) ----
bool batch_exempt_type_uncached(DataType ty);
bool batch_exempt_by_delivery_meta(DataType ty);
bool batch_exempt_type(DataType ty);
uint32_t type_bit(DataType ty);
std::optional<std::pair<bool, bool>> batch_link_locked(const RouterInner& st, RouterSideId side, uint64_t now);
size_t batch_budget(const RouterSideOptions& opts);

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_BATCH_DELTA
