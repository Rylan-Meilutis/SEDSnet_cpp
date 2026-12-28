// Port of src/queue/pop.rs: removal paths, FIFO and fair-priority
// selection, deferred turns and retention. Included by queue.hpp.
#pragma once

namespace sedsnet::queue {

/// Pop from front, updating byte count.
template <class T>
std::optional<T> BoundedDeque<T>::pop_front() {
    auto v = q_.pop_front();
    if (!v) return std::nullopt;
    lane_removed(0);
    cur_bytes_ = sat_sub(cur_bytes_, byte_cost(*v));
    return v;
}

/// Bounded fairness for a ready RX queue sorted by descending priority.
/// Protected control never yields. The usual path checks only its ends;
/// scan for the first low-priority item only once per bounded bulk burst.
template <class T>
template <class F>
std::optional<T> BoundedDeque<T>::pop_front_bulk_fair(uint8_t& priority_burst, uint8_t max_priority_burst,
                                                      F priority_of) {
    const T* head = q_.front();
    if (head == nullptr) {
        priority_burst = 0;
        return std::nullopt;
    }
    const uint8_t front = priority_of(*head);
    const T* tail = q_.back();
    const uint8_t lowest = tail != nullptr ? priority_of(*tail) : front;
    if (front >= 200 || front == lowest) {
        priority_burst = 0;
        return pop_front();
    }
    if (priority_burst < max_priority_burst) {
        priority_burst += 1;
        return pop_front();
    }
    priority_burst = 0;
    // Explicit indexing avoids a second generic iterator traversal on
    // small MCUs. The first match retains FIFO within the lowest priority.
    size_t index = 0;
    while (index < q_.len() && priority_of(q_[index]) != lowest) index += 1;
    return remove_pos(index);
}

template <class T>
template <class F>
void BoundedDeque<T>::update_metadata(size_t index, F update) {
    T* item = q_.get(index);
    if (item == nullptr) return;
    update(*item);
    lane_changed(index);
}

template <class T>
template <class F, class G>
std::optional<T> BoundedDeque<T>::pop_front_fair_with_context(uint8_t& priority_burst, uint8_t max_priority_burst,
                                                              F priority_of, G eligible) {
    auto selected = select_front_fair_with_context(priority_burst, max_priority_burst, priority_of, eligible);
    if (!selected) return std::nullopt;
    return remove_pos(*selected);
}

template <class T>
template <class F, class G>
std::optional<std::pair<size_t, bool>> BoundedDeque<T>::select_front_fair_deferred(uint8_t& priority_burst,
                                                                                   uint8_t max_priority_burst,
                                                                                   F priority_of, G eligible) {
    // A lone eligible item with no turn owed: the general selection picks
    // it, resets the burst and owes no turn (nothing ranks above it).
    if (fair_owed_flags_ == 0 && q_.len() == 1 && eligible(q_, q_[0])) {
        priority_burst = 0;
        return std::make_pair(size_t{0}, false);
    }
    if ((fair_owed_flags_ & PRIORITY_TURN_PENDING) != 0 && (fair_owed_flags_ & PRIORITY_TURN_ACTIVE) == 0) {
        // A newly queued receipt/replay retains its existing control band,
        // but cannot postpone the owed lower band beyond the same bound.
        if (priority_burst < max_priority_burst) {
            for (size_t index = 0; index < q_.len(); ++index) {
                const T& item = q_[index];
                if (priority_of(item) == UINT8_MAX && eligible(q_, item)) {
                    priority_burst = priority_burst == UINT8_MAX ? UINT8_MAX : priority_burst + 1;
                    return std::make_pair(index, false);
                }
            }
        }
        for (size_t index = 0; index < q_.len(); ++index) {
            const T& item = q_[index];
            if (priority_of(item) == fair_owed_priority_ && eligible(q_, item)) {
                fair_owed_flags_ |= PRIORITY_TURN_ACTIVE;
                return std::make_pair(index, true);
            }
        }
        bool any_owed = false;
        for (const T& item : q_) {
            if (priority_of(item) == fair_owed_priority_) {
                any_owed = true;
                break;
            }
        }
        if (!any_owed) fair_owed_flags_ = 0;
    }
    const std::pair<uint8_t, uint8_t> before{priority_burst, fair_priority_cursor_};
    auto selected = select_front_fair_with_context(priority_burst, max_priority_burst, priority_of, eligible);
    if (!selected) return std::nullopt;
    const size_t index = *selected;
    const uint8_t priority = priority_of(q_[index]);
    if ((fair_owed_flags_ & PRIORITY_TURN_PENDING) != 0) {
        // Fallback work while the owner is temporarily absent/inflight
        // cannot spend or reset that owner's bounded control allowance.
        priority_burst = std::min(std::max(before.first, priority_burst), max_priority_burst);
    }

    // A temporarily ineligible/inflight owed band may not block other
    // bands, or lose its reservation to one of their selections.
    if (fair_owed_flags_ == 0) {
        bool higher = false;
        for (const T& item : q_) {
            if (priority_of(item) > priority) {
                higher = true;
                break;
            }
        }
        if (higher) {
            fair_owed_priority_ = priority;
            fair_owed_flags_ = PRIORITY_TURN_PENDING | PRIORITY_TURN_ACTIVE;
            priority_burst = before.first;
            fair_priority_cursor_ = before.second;
            return std::make_pair(index, true);
        }
    }
    return std::make_pair(index, false);
}

template <class T>
void BoundedDeque<T>::finish_deferred_turn(uint8_t priority, bool owns, bool admitted, bool retained,
                                           uint8_t& priority_burst) {
    if (!owns && admitted && (fair_owed_flags_ & PRIORITY_TURN_ACTIVE) != 0) {
        fair_owed_flags_ |= PRIORITY_TURN_NESTED_ADMISSION;
    }
    if (!owns || (fair_owed_flags_ & PRIORITY_TURN_ACTIVE) == 0 || fair_owed_priority_ != priority) return;
    if (admitted || !retained) {
        if ((fair_owed_flags_ & PRIORITY_TURN_PENDING) != 0) {
            fair_priority_cursor_ = priority;
            priority_burst = 0;
        }
        fair_owed_flags_ = 0;
    } else {
        // The owed band had its opportunity, but its transport capacity
        // can be independent of the control reserve. Keep its reservation
        // and permit another bounded control burst before retrying it.
        // Bound attempts, including refused urgent work, so independent
        // lower-band capacity also gets retried while controls are blocked.
        // A reentrant admission has already used that opportunity; do not
        // grant a second burst over its updated fairness accounting.
        if ((fair_owed_flags_ & PRIORITY_TURN_NESTED_ADMISSION) == 0) priority_burst = 0;
        fair_owed_flags_ &= static_cast<uint8_t>(~(PRIORITY_TURN_ACTIVE | PRIORITY_TURN_NESTED_ADMISSION));
    }
}

/// Select a service slot without copying/removing its owned payload.
/// Fairness cursor/burst updates match a normal pop; caller decides ownership.
template <class T>
template <class F, class G>
std::optional<size_t> BoundedDeque<T>::select_front_fair_with_context(uint8_t& priority_burst,
                                                                      uint8_t max_priority_burst, F&& priority_of,
                                                                      G&& eligible) {
    std::optional<std::pair<size_t, uint8_t>> first_ready;
    for (size_t index = 0; index < q_.len(); ++index) {
        const T& item = q_[index];
        if (eligible(q_, item)) {
            first_ready = std::make_pair(index, priority_of(item));
            break;
        }
    }
    if (!first_ready) return std::nullopt;
    const auto [front, front_priority] = *first_ready;
    size_t lower = front;
    uint8_t lower_priority = front_priority;
    uint8_t best_distance = UINT8_MAX;
    for (size_t index = front + 1; index < q_.len(); ++index) {
        const T& item = q_[index];
        if (!eligible(q_, item)) continue;
        const uint8_t priority = priority_of(item);
        if (priority >= front_priority) continue;
        const uint8_t distance = static_cast<uint8_t>(static_cast<uint8_t>(fair_priority_cursor_ - priority) - 1);
        if (lower == front || distance < best_distance) {
            lower = index;
            lower_priority = priority;
            best_distance = distance;
        }
    }
    if (lower != front && priority_burst >= max_priority_burst) {
        priority_burst = 0;
        fair_priority_cursor_ = lower_priority;
        return lower;
    }
    if (lower != front) {
        priority_burst = priority_burst == UINT8_MAX ? UINT8_MAX : priority_burst + 1;
    } else {
        priority_burst = 0;
    }
    return front;
}

template <class T>
template <class F>
Result<void> BoundedDeque<T>::update_admitted(size_t index, size_t new_cost, F update) {
    const T* current = q_.get(index);
    if (current == nullptr) return Err(TelemetryError::BadArg());
    const size_t old_cost = byte_cost(*current);
    const size_t used = sat_add(sat_sub(cur_bytes_, old_cost), new_cost);
    if (used > max_bytes_) return Err(TelemetryError::Io("queue full"));
    T* item = q_.get(index);  // "admitted queue entry"
    update(*item);
    cur_bytes_ = used;
    lane_changed(index);
    return Ok();
}

/// Pop from back, updating byte count.
template <class T>
std::optional<T> BoundedDeque<T>::pop_back() {
    auto v = q_.pop_back();
    if (!v) return std::nullopt;
    lane_removed(q_.len());
    cur_bytes_ = sat_sub(cur_bytes_, byte_cost(*v));
    return v;
}

/// Remove item at position, updating byte count.
template <class T>
std::optional<T> BoundedDeque<T>::remove_pos(size_t idx) {
    // The usual case (FIFO service): no general removal needed.
    if (idx == 0) return pop_front();
    auto v = q_.remove(idx);
    if (!v) return std::nullopt;
    lane_removed(idx);
    cur_bytes_ = sat_sub(cur_bytes_, byte_cost(*v));
    return v;
}

template <class T>
template <class F, class E>
void BoundedDeque<T>::retain_observed(F keep, E evicted) {
    size_t idx = 0;
    while (idx < q_.len()) {
        const T* item = q_.get(idx);
        const bool keep_item = item != nullptr && keep(*item);
        if (keep_item) {
            idx += 1;
        } else if (auto old = remove_pos(idx)) {
            evicted(std::move(*old));
        }
    }
}

}  // namespace sedsnet::queue
