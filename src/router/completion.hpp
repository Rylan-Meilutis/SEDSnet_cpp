// Port of the types of src/router/completion.rs (std only): opt-in
// SDK-owned bookkeeping for asynchronous packed transports (retry trackers
// and packed write leases). Bodies are in router/completion.cpp.
#pragma once

#if SEDSNET_FEATURE_STD

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "lock.hpp"
#include "router/common.hpp"
#include "router/handlers.hpp"
#include "router/queue_items.hpp"

namespace sedsnet::router {

/// `SERIAL`: process-wide serial numbers, starting at 1.
inline std::atomic<uint64_t> SERIAL{1};

/// `serial`.
uint64_t serial();
/// `next_serial`: 0 once the counter is exhausted.
uint64_t next_serial(std::atomic<uint64_t>& counter);

/// `Intent`: the retry intent recorded in the thread-local `INTENT` while a
/// router hands a write to a leased side.
struct Intent {
    uint64_t router = 0;
    uint64_t parent = 0;
    uint64_t birth = 0;
    bool retry = false;
};

/// `thread_local! { static INTENT: Cell<Option<Intent>> }`.
inline thread_local std::optional<Intent> INTENT;

/// `is_retry_intent`.
bool is_retry_intent();

/// `IntentGuard`: restores the previous thread-local intent when destroyed.
/// Moving it disarms the source.
class IntentGuard {
public:
    explicit IntentGuard(std::optional<Intent> previous) : previous_(previous), armed_(true) {}
    IntentGuard(IntentGuard&& o) noexcept : previous_(o.previous_), armed_(std::exchange(o.armed_, false)) {}
    IntentGuard(const IntentGuard&) = delete;
    IntentGuard& operator=(const IntentGuard&) = delete;
    IntentGuard& operator=(IntentGuard&&) = delete;
    /// `Drop`: `INTENT.set(self.0)` (router/completion.cpp).
    ~IntentGuard();

private:
    std::optional<Intent> previous_;
    bool armed_;
};

/// Independent limits for pending ownership and physically drained history
/// (`RetryTrackerLimits`).
struct RetryTrackerLimits {
    size_t max_pending = 32;
    size_t max_pending_bytes = 2048;
    size_t history_entries = 4;
    size_t history_bytes = 768;
};

/// `History`.
struct History {
    uint64_t parent = 0;
    uint64_t birth = 0;
    sedsnet::SharedSlice<uint8_t> bytes;
};

inline constexpr uint8_t ADMITTED = 1;
inline constexpr uint8_t STARTED = 2;
inline constexpr uint8_t DRAINED = 4;
inline constexpr uint8_t RETIRED = 8;
inline constexpr uint8_t DISCARDED = 16;

/// `Write`: one logical transport write.
struct Write {
    sedsnet::SharedSlice<uint8_t> bytes;
    uint64_t fence = 0;
    uint64_t parent = 0;
    uint64_t birth = 0;
    bool eligible = false;
    std::atomic<uint64_t> admitted{0};
    std::atomic<uint8_t> flags{0};
};

/// `Ledger` (completion.rs; not `payload_codec::Ledger`).
struct Ledger {
    uint64_t fence = 0;
    std::vector<std::weak_ptr<Write>> pending;
    std::vector<History> history;
    /// End-to-end parents whose tracked write physically drained since the
    /// router last looked, with the router-clock drain instant (ms).
    std::vector<std::pair<uint64_t, uint64_t>> drained;
};

/// `TrackerInner`.
struct TrackerInner {
    uint64_t router = 0;
    /// The owning router's clock (drain instants share its timebase).
    std::shared_ptr<Clock> clock;
    std::atomic<uint64_t> side{0};
    RetryTrackerLimits limits;
    lock::RouterMutex<Ledger> ledger;
};

class PackedWriteLease;

/// A side-instance handle (`RetryTracker`, `Arc<TrackerInner>`). Equality is
/// `Arc::ptr_eq`.
class RetryTracker {
public:
    explicit RetryTracker(std::shared_ptr<TrackerInner> inner) : inner_(std::move(inner)) {}
    const std::shared_ptr<TrackerInner>& inner() const { return inner_; }

    // ---- router/completion.rs ----
    Result<void> invalidate_generation() const;
    PackedWriteLease offer(std::span<const uint8_t> bytes) const;

    friend bool operator==(const RetryTracker& a, const RetryTracker& b) { return a.inner_ == b.inner_; }

private:
    std::shared_ptr<TrackerInner> inner_;
};

/// Decision at the physical IO boundary (`WriteStart`).
enum class WriteStart {
    Ready,
    PendingAdmission,
    Retired,
};

/// Opaque ownership of ONE logical transport write (`PackedWriteLease`).
/// Copies refer to that same write. Keep it through drain.
class PackedWriteLease {
public:
    PackedWriteLease(std::shared_ptr<Write> write, std::shared_ptr<TrackerInner> tracker)
        : write_(std::move(write)), tracker_(std::move(tracker)) {}

    // ---- router/completion.rs ----
    std::span<const uint8_t> bytes() const;
    Result<void> admit() const;
    bool discard_if_retired() const;
    WriteStart try_start() const;
    static Result<WriteStart> try_start_batch(std::span<const PackedWriteLease* const> leases);
    Result<void> report_drained() const;

    const std::shared_ptr<Write>& write() const { return write_; }
    const std::shared_ptr<TrackerInner>& tracker() const { return tracker_; }

private:
    std::shared_ptr<Write> write_;
    std::shared_ptr<TrackerInner> tracker_;
};

// ---- router/completion.rs (free functions) ----
bool canonical(std::span<const uint8_t> bytes);
bool same_contract(uint64_t id, const RouterItem& data, std::span<const uint8_t> bytes);

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_STD
