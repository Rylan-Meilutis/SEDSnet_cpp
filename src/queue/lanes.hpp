// Port of src/queue/lanes.rs: arbitration tag lanes kept beside the ring
// while fair admission is enabled (`std` or `fair-admission`). Included by
// queue.hpp; without fair lanes the bookkeeping hooks are no-ops.
#pragma once

namespace sedsnet::queue {

#if SEDSNET_QUEUE_FAIR_LANES

// ---- tag lane bookkeeping (no-ops while no lane is allocated) ----

template <class T>
void BoundedDeque<T>::lane_added(size_t index) {
    if (!lane_) return;
    TagLane& lane = *lane_;
    const size_t len = lane.tags.len();
    const bool grows = len == lane.tags.capacity();
    bool room = !grows;
    if (grows) {
        const size_t bytes = (len + 1) > SIZE_MAX / (2 * sizeof(ItemTag)) ? SIZE_MAX : (len + 1) * 2 * sizeof(ItemTag);
        room = memory_admission::check(bytes, bytes).is_ok() && lane.tags.try_reserve(1);
    }
    if (room) {
        if (lane.hint) {
            const ItemTag tag = *lane.hint;
            lane.hint.reset();
            lane.tags.insert(index, tag);
            if (lane.summary && !lane.summary->add(index, tag)) lane.summary.reset();
        } else {
            lane.tags.insert(index, ItemTag{});
            lane.untagged += 1;
            // An unclassified item: the summary cannot know its class.
            lane.summary.reset();
        }
    } else {
        lane_.reset();
    }
}

template <class T>
std::optional<typename BoundedDeque<T>::TagRuns> BoundedDeque<T>::current_tags(uint32_t generation) const {
    if (!lane_) return std::nullopt;
    const TagLane& lane = *lane_;
    if (lane.generation == generation && lane.untagged == 0 && lane.tags.len() == q_.len()) {
        return lane.tags.as_slices();
    }
    return std::nullopt;
}

template <class T>
void BoundedDeque<T>::set_tag_hint(uint32_t generation, ItemTag tag) {
    if (lane_ && lane_->generation == generation) lane_->hint = tag;
}

template <class T>
void BoundedDeque<T>::lane_cleared() {
    lane_.reset();
}

template <class T>
void BoundedDeque<T>::lane_removed(size_t index) {
    if (!lane_) return;
    TagLane& lane = *lane_;
    if (auto tag = lane.tags.remove(index)) {
        if (!tag->is_tagged()) {
            lane.untagged -= 1;
            lane.summary.reset();
        } else if (lane.summary) {
            lane.summary->remove(index, *tag);
        }
    }
    if (q_.is_empty()) lane_.reset();
}

template <class T>
void BoundedDeque<T>::lane_changed(size_t index) {
    if (!lane_) return;
    TagLane& lane = *lane_;
    ItemTag* tag = lane.tags.get(index);
    if (tag != nullptr && tag->is_tagged()) {
        *tag = ItemTag{};
        lane.untagged += 1;
        lane.summary.reset();
    }
}

/// Classify every untagged item (all of them after a generation change).
/// `false`: there is no lane and `allocate` is false, or none could be
/// allocated; the caller classifies directly.
template <class T>
template <class C>
bool BoundedDeque<T>::tag_items(uint32_t generation, bool allocate, C classify) {
    if (!lane_) {
        if (!allocate) return false;
        const size_t len = q_.len();
        const size_t bytes =
            sat_add(len > SIZE_MAX / sizeof(ItemTag) ? SIZE_MAX : len * sizeof(ItemTag), RUST_TAG_LANE_BYTES + 16);
        if (memory_admission::check(bytes, bytes).is_err()) return false;
        VecDeque<ItemTag> tags;
        if (!tags.try_reserve_exact(len)) return false;
        tags.resize(len, ItemTag{});
        auto lane = std::unique_ptr<TagLane>(new (std::nothrow) TagLane());
        if (!lane) return false;
        lane->tags = std::move(tags);
        lane->generation = generation;
        lane->summary.reset();
        lane->untagged = len;
        lane->hint.reset();
        lane_ = std::move(lane);
    }
    TagLane& lane = *lane_;
    lane.hint.reset();
    if (lane.generation != generation) {
        for (ItemTag& tag : lane.tags) tag = ItemTag{};
        lane.generation = generation;
        lane.untagged = lane.tags.len();
        lane.summary.reset();
    }
    // New entries are usually the newest: look from the back, and stop
    // once none is left untagged.
    for (size_t i = std::min(q_.len(), lane.tags.len()); i-- > 0;) {
        if (lane.untagged == 0) break;
        ItemTag& tag = lane.tags[i];
        if (!tag.is_tagged()) {
            tag = classify(q_[i]);
            lane.untagged -= 1;
        }
    }
    return true;
}

/// The queue's current bulk summary for `threshold`, with its victim
/// candidate resolved, after `tag_items` succeeded. `None`: unknown (no
/// summary, another threshold, several owners); rescan and `set_summary`.
template <class T>
std::optional<std::pair<BulkSummary, std::optional<std::pair<size_t, uint8_t>>>> BoundedDeque<T>::summary(
    uint8_t threshold) {
    if (!lane_) return std::nullopt;
    TagLane& lane = *lane_;
    if (!lane.summary || lane.summary->threshold != threshold) return std::nullopt;
    auto best = lane.summary->best(lane.tags);
    if (best) return std::make_pair(*lane.summary, *best);
    lane.summary.reset();
    return std::nullopt;
}

#else  // !SEDSNET_QUEUE_FAIR_LANES

/// Without fair admission no queue keeps arbitration tags.
template <class T>
void BoundedDeque<T>::lane_added(size_t) {}
template <class T>
void BoundedDeque<T>::lane_removed(size_t) {}
template <class T>
void BoundedDeque<T>::lane_changed(size_t) {}
template <class T>
void BoundedDeque<T>::lane_cleared() {}

#endif  // SEDSNET_QUEUE_FAIR_LANES

}  // namespace sedsnet::queue
