// Port of the types of src/router/isr_queue.rs: the interrupt-safe RX queue.
// A tiny atomic try-lock so enqueue never blocks; if contended, push/pop
// return `Io("rx queue busy")`. Bodies are in router/isr_queue.cpp.
#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <utility>

#include "queue.hpp"
#include "router/common.hpp"
#include "router/queue_items.hpp"

namespace sedsnet::router {

class IsrRxQueue;

/// `IsrRxQueueGuard<'a>`: exclusive access to the queue while held; releases
/// the try-lock when destroyed. Moving it disarms the source.
class IsrRxQueueGuard {
public:
    explicit IsrRxQueueGuard(const IsrRxQueue* owner) : owner_(owner) {}
    IsrRxQueueGuard(IsrRxQueueGuard&& o) noexcept : owner_(std::exchange(o.owner_, nullptr)) {}
    IsrRxQueueGuard(const IsrRxQueueGuard&) = delete;
    IsrRxQueueGuard& operator=(const IsrRxQueueGuard&) = delete;
    IsrRxQueueGuard& operator=(IsrRxQueueGuard&&) = delete;
    /// `Drop` (router/isr_queue.cpp).
    ~IsrRxQueueGuard();

    // ---- router/isr_queue.rs (Deref / DerefMut) ----
    BoundedDeque<RouterRxItem>& operator*() const;
    BoundedDeque<RouterRxItem>* operator->() const;

private:
    const IsrRxQueue* owner_;
};

/// `IsrRxQueue`: `busy: AtomicBool` + `q: UnsafeCell<BoundedDeque<..>>`
/// (`mutable` here, guarded by `busy`).
class IsrRxQueue {
public:
    // ---- router/isr_queue.rs ----
    /// `IsrRxQueue::new`.
    IsrRxQueue(size_t max_bytes, size_t starting_bytes, double grow_mult);
    Result<IsrRxQueueGuard> try_lock() const;
    Result<void> push_back_prioritized(RouterRxItem item) const;
    Result<std::optional<RouterRxItem>> pop_front() const;
    Result<void> clear() const;
    std::optional<std::pair<size_t, size_t>> snapshot() const;

    mutable std::atomic<bool> busy{false};
    mutable BoundedDeque<RouterRxItem> q;
};

}  // namespace sedsnet::router
