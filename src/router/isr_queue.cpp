// Port of src/router/isr_queue.rs.
#include "router.hpp"

namespace sedsnet::router {

BoundedDeque<RouterRxItem>& IsrRxQueueGuard::operator*() const { return owner_->q; }

BoundedDeque<RouterRxItem>* IsrRxQueueGuard::operator->() const { return &owner_->q; }

IsrRxQueueGuard::~IsrRxQueueGuard() {
    if (owner_ != nullptr) {
        owner_->busy.store(false, std::memory_order_release);
    }
}

IsrRxQueue::IsrRxQueue(size_t max_bytes, size_t starting_bytes, double grow_mult)
    : q(BoundedDeque<RouterRxItem>::make(max_bytes, starting_bytes, grow_mult)) {}

Result<IsrRxQueueGuard> IsrRxQueue::try_lock() const {
    bool expected = false;
    if (busy.compare_exchange_strong(expected, true, std::memory_order_acquire, std::memory_order_relaxed)) {
        return IsrRxQueueGuard(this);
    }
    return TelemetryError::Io("rx queue busy");
}

Result<void> IsrRxQueue::push_back_prioritized(RouterRxItem item) const {
    SEDS_TRY_ASSIGN(auto g, try_lock());
    return g->push_back_prioritized(std::move(item), [](const RouterRxItem& queued) { return queued.priority; });
}

Result<std::optional<RouterRxItem>> IsrRxQueue::pop_front() const {
    SEDS_TRY_ASSIGN(auto g, try_lock());
    // Usually empty: skip moving an empty result through the queue.
    if (g->is_empty()) {
        return std::optional<RouterRxItem>();
    }
    return g->pop_front();
}

Result<void> IsrRxQueue::clear() const {
    SEDS_TRY_ASSIGN(auto g, try_lock());
    g->clear();
    return {};
}

std::optional<std::pair<size_t, size_t>> IsrRxQueue::snapshot() const {
    auto g = try_lock();
    if (!g) {
        return std::nullopt;
    }
    return std::make_pair((*g)->len(), (*g)->bytes_used());
}

}  // namespace sedsnet::router
