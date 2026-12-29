// Port of src/queue/push.rs: admission paths, growth, prepared batches,
// replacement and prioritized insertion. Included by queue.hpp.
#pragma once

namespace sedsnet::queue {

template <class T>
Result<void> BoundedDeque<T>::prepare_push_fifo(size_t cost) {
    if (q_.capacity() == 0) return Err(TelemetryError::Io("queue unavailable"));
    if (cost > max_bytes_) return Err(TelemetryError::PacketTooLarge("Item exceeds maximum byte budget"));

    while (!q_.is_empty() && cur_bytes_ + cost > max_bytes_) (void)pop_front();

    if (q_.len() >= max_elems_) (void)pop_front();

    if (!ensure_room_for_one()) {
        // Reuse existing storage when allocator headroom refuses growth.
        (void)pop_front();
    }
    return Ok();
}

/// Ensure there is room for one more element *without* `push_back` triggering growth.
///
/// Multiplicative growth: new_cap = ceil(cap * grow_num / grow_den), capped at max_elems.
/// Always guarantees progress by forcing target_cap >= cap + 1 when growing.
template <class T>
bool BoundedDeque<T>::ensure_room_for_one() {
    const size_t len = q_.len();
    const size_t cap = q_.capacity();

    if (len < cap) return true;

    // A multiplier of exactly 1.0 deliberately disables live queue
    // reallocations. The bounded queue retains its startup capacity and
    // applies the existing priority/FIFO eviction policy when full.
    if (fixed_capacity_) {
        (void)pop_front();
        return true;
    }

    // Hard length cap: ring eviction.
    if (len >= max_elems_) {
        (void)pop_front();
        return true;
    }

    // If we've reached the cap (or allocator rounded capacity above it), don't grow.
    if (cap >= max_elems_) {
        (void)pop_front();
        return true;
    }

    // ---- multiplicative growth ----
    // ceil(cap * grow_num / grow_den) without floats.
    const size_t scaled = sat_add(cap > SIZE_MAX / (grow_num_ == 0 ? 1 : grow_num_) ? SIZE_MAX : cap * grow_num_,
                                  grow_den_ - 1);
    size_t target_cap = scaled / grow_den_;

    // Ensure we actually grow (avoid target_cap == cap).
    target_cap = std::max(target_cap, cap + 1);

    // Cap growth at max_elems.
    target_cap = std::min(target_cap, max_elems_);

    // Reserve exactly the delta from current capacity to requested capacity.
    const size_t add = sat_sub(target_cap, cap);
    if (add > 0) {
        // Reallocation temporarily holds both old and new buffers. Probe
        // the complete new allocation before touching the allocator, then
        // use fallible reservation so fragmentation cannot trigger OOM.
        const size_t item = RustSizeOf<T>::value;
        const size_t bytes = sat_add(item != 0 && target_cap > SIZE_MAX / item ? SIZE_MAX : target_cap * item, 32);
        if (memory_admission::check(bytes, bytes).is_err() || !q_.try_reserve_exact(add)) return false;
    } else {
        // Shouldn't happen due to max(cap+1), but keep it safe.
        (void)pop_front();
    }
    return true;
}

#if SEDSNET_FEATURE_STD
/// Pure, conservative reservation check: no growth, parking or eviction.
/// The caller must keep exclusive queue ownership through commit.
template <class T>
bool BoundedDeque<T>::fits_prepared_batch(std::span<const size_t> costs) const {
    if (costs.size() > SIZE_MAX - q_.len()) return false;
    const size_t len = q_.len() + costs.size();
    size_t bytes = cur_bytes_;
    for (size_t cost : costs) {
        if (cost > SIZE_MAX - bytes) return false;
        bytes += cost;
    }
    return len <= max_elems_ && len <= q_.capacity() && bytes <= max_bytes_;
}

/// Infallible only after fits_prepared_batch under the same exclusive owner.
/// Cached cost/priority were obtained before publication. No trait callbacks
/// or allocator growth are introduced at this commit boundary.
template <class T>
template <class F>
void BoundedDeque<T>::push_prepared_batch_item(T value, size_t cost, uint8_t priority, F priority_of) {
    const size_t one[1] = {cost};
    if (!fits_prepared_batch(one)) SEDSNET_PANIC("invariant violated in push.hpp");
    insert_prioritized_prepared(std::move(value), cost, priority, priority_of);
}
#endif

/// Replace one retained owner with a fully charged group under one owner.
/// No allocation, growth, parking or eviction; costs are queue metadata.
template <class T>
bool BoundedDeque<T>::fits_replacement_group(size_t index, std::span<const size_t> costs) const {
    const T* old = q_.get(index);
    if (old == nullptr) return false;
    if (costs.empty()) return false;
    const size_t extra = costs.size() - 1;
    if (extra > SIZE_MAX - q_.len()) return false;
    const size_t len = q_.len() + extra;
    const size_t old_cost = byte_cost(*old);
    if (old_cost > cur_bytes_) return false;
    size_t bytes = cur_bytes_ - old_cost;
    for (size_t cost : costs) {
        if (cost > SIZE_MAX - bytes) return false;
        bytes += cost;
    }
    return len <= max_elems_ && len <= q_.capacity() && bytes <= max_bytes_;
}

/// Caller already checked the single replacement under the same owner.
template <class T>
void BoundedDeque<T>::replace_prepared_item(size_t index, T item, size_t cost) {
    const T* current = q_.get(index);
    if (current == nullptr) SEDSNET_PANIC("checked retained owner");  // "checked retained owner"
    const size_t old = byte_cost(*current);
    if (old > cur_bytes_) SEDSNET_PANIC("invariant violated in push.hpp");
    const size_t used = cur_bytes_ - old;
    if (cost > SIZE_MAX - used) SEDSNET_PANIC("invariant violated in push.hpp");
    cur_bytes_ = used + cost;
    q_[index] = std::move(item);
    lane_changed(index);
}

/// Caller keeps the same exclusive owner between preflight and replacement.
template <class T>
template <class F>
void BoundedDeque<T>::replace_prepared_group(size_t index, std::vector<std::pair<T, size_t>> values, F priority_of) {
    // Costs and values were checked as one transaction by the caller.
    if (values.empty()) SEDSNET_PANIC("invariant violated in push.hpp");
    auto it = values.begin();
    replace_prepared_item(index, std::move(it->first), it->second);
    for (++it; it != values.end(); ++it) {
        const uint8_t priority = priority_of(it->first);
        insert_prioritized_prepared(std::move(it->first), it->second, priority, priority_of);
    }
}

/// Push to back, evicting from front as needed to stay within byte budget.
///
/// Guarantees:
/// - Never grows allocation beyond `max_elems`; refused growth reuses a slot.
/// - Maintains `cur_bytes` consistency.
template <class T>
Result<void> BoundedDeque<T>::push_back(T v) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(park_for_queue(v));
#endif
    const size_t cost = byte_cost(v);
    SEDS_TRY(prepare_push_fifo(cost));

    // The growth/eviction pass has already made a slot available.
    q_.push_back(std::move(v));
    lane_added(q_.len() - 1);
    cur_bytes_ = sat_add(cur_bytes_, cost);
    return Ok();
}

/// Observe removed entries so queue owners can release replay reservations.
/// Refusing the incoming entry never reports it as an earlier eviction.
template <class T>
template <class F, class E>
Result<void> BoundedDeque<T>::push_back_prioritized_observed(T v, F priority_of, E evicted) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(park_for_queue(v));
#endif
    if (q_.capacity() == 0) return Err(TelemetryError::Io("queue unavailable"));
    const size_t cost = byte_cost(v);
    if (cost > max_bytes_) return Err(TelemetryError::PacketTooLarge("Item exceeds maximum byte budget"));

    const uint8_t new_priority = priority_of(v);
    // All admission limits share one eviction point. Besides avoiding
    // repeated priority checks, this guarantees every removed entry has
    // its reservation released exactly once.
    for (;;) {
        const bool limit = sat_add(cur_bytes_, cost) > max_bytes_ || q_.len() >= max_elems_ ||
                           (fixed_capacity_ && q_.len() >= q_.capacity());
        if (!limit && ensure_room_for_one()) break;
        const T* tail = q_.back();
        const uint8_t tail_priority = tail != nullptr ? priority_of(*tail) : 0;
        if (tail_priority > new_priority || (new_priority == 254 && tail_priority == new_priority)) {
            return Err(TelemetryError::Io("priority queue saturated"));
        }
        auto old = pop_back();
        if (!old) return Err(TelemetryError::Io("queue unavailable"));
        evicted(std::move(*old));
    }

    insert_prioritized_prepared(std::move(v), cost, new_priority, priority_of);
    return Ok();
}

// Call only after parking and all capacity/byte/element limits succeeded.
// A selected victim must not be followed by a second admission pass that
// can park again or choose a different entry to evict.
template <class T>
template <class F>
void BoundedDeque<T>::insert_prioritized_prepared(T v, size_t cost, uint8_t new_priority, F& priority_of) {
    // Priority insertion maintains descending order. Most sensor traffic
    // appends to its existing priority band; do not scan the whole backlog
    // just to discover that its insertion point is the tail.
    const T* tail = q_.back();
    const T* head = q_.front();
    if (tail == nullptr || priority_of(*tail) >= new_priority) {
        q_.push_back(std::move(v));
        lane_added(q_.len() - 1);
    } else if (head != nullptr && priority_of(*head) < new_priority) {
        q_.push_front(std::move(v));
        lane_added(0);
    } else {
        // Keep equal-priority FIFO order while locating a band boundary
        // in logarithmic work, including a wrapped backing ring.
        const size_t index = q_.partition_point([&](const T& existing) { return priority_of(existing) >= new_priority; });
        q_.insert(index, std::move(v));
        lane_added(index);
    }
    cur_bytes_ = sat_add(cur_bytes_, cost);
}

/// Apply a bounded cold-path selector before normal priority insertion.
/// Preparing all limits first prevents the insertion fallback from evicting
/// a different peer. Builds without fairness keep the original insertion.
template <class T>
template <class F, class V, class E>
Result<void> BoundedDeque<T>::push_back_prioritized_select(T v, F priority_of, V victim, E evicted) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(park_for_queue(v));
#endif
    if (q_.capacity() == 0) return Err(TelemetryError::Io("queue unavailable"));
    const size_t cost = byte_cost(v);
    if (cost > max_bytes_) return Err(TelemetryError::PacketTooLarge("Item exceeds maximum byte budget"));
    const uint8_t new_priority = priority_of(v);
    for (;;) {
        const bool limit = sat_add(cur_bytes_, cost) > max_bytes_ || q_.len() >= max_elems_ ||
                           (fixed_capacity_ && q_.len() >= q_.capacity());
        if (!limit && ensure_room_for_one()) break;
        const std::optional<size_t> index = victim(static_cast<const BoundedDeque&>(*this), static_cast<const T&>(v));
        if (!index) return Err(TelemetryError::Io("priority queue saturated"));
        const T* chosen = q_.get(*index);
        if (chosen == nullptr) return Err(TelemetryError::Io("priority queue saturated"));
        const uint8_t old_priority = priority_of(*chosen);
        if (old_priority > new_priority || (new_priority == 254 && old_priority == new_priority)) {
            return Err(TelemetryError::Io("priority queue saturated"));
        }
        if (auto old = remove_pos(*index)) evicted(std::move(*old));
    }
    insert_prioritized_prepared(std::move(v), cost, new_priority, priority_of);
    return Ok();
}

}  // namespace sedsnet::queue#include "platform.hpp"

