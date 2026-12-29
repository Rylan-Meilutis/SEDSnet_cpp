// Port of src/queue.rs (sedsnet 11.0.0): the router's bounded queues.
//
// `BoundedDeque<T>` behaviour is split by concern like upstream: fair-lane
// bookkeeping (queue/lanes.hpp), removal and fair selection (queue/pop.hpp)
// and admission paths (queue/push.hpp). Being a template, every member is
// defined in a header; those three headers are included at the end of this
// one.
//
// Mapping notes:
// - `trait ByteCost` becomes the free functions `queue::byte_cost(item)` and
//   `queue::park_for_queue(item)`: a class item provides member
//   `byte_cost() const` and, under `compact-packet-store`, optionally
//   `park_for_queue()`; `uint64_t` (the router's `recent_rx` IDs, upstream
//   `impl ByteCost for u64` in router/queue_items.rs) costs 8 bytes.
// - `size_of::<T>()` sizes element caps and growth probes. C++ layouts
//   differ from Rust's, so the queue reads `queue::RustSizeOf<T>::value`
//   (default `sizeof(T)`); router item types specialize it with the size the
//   Rust type has on the target, keeping `max_elems` identical.
// - Upstream panics (constructor argument checks, broken invariants) abort.
// - Closures (`priority_of`, `eligible`, `victim`, `evicted`, ...) are
//   template parameters with the same call shapes; `eligible` receives the
//   ring (`const VecDeque<T>&`) like upstream's `&VecDeque<T>`.
// - Upstream's `#[cfg(test)]` helpers (`pop_front_fair`,
//   `pop_front_fair_if`, `pop_front_fair_with_context`,
//   `priority_fair_cursor`) are always available here; the unit tests use
//   them.
#pragma once

#include <algorithm>
#include "platform.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "error.hpp"
#include "memory_admission.hpp"
#include "vec_deque.hpp"

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
#define SEDSNET_QUEUE_FAIR_LANES 1
#else
#define SEDSNET_QUEUE_FAIR_LANES 0
#endif

namespace sedsnet::queue {

// ---------------------------------------------------------------------------
// ByteCost
// ---------------------------------------------------------------------------

/// `ByteCost::byte_cost`: approximate heap+payload memory attributable to
/// this queued item.
template <class T>
inline size_t byte_cost(const T& item) {
    if constexpr (std::is_same_v<T, uint64_t>) {
        return sizeof(uint64_t);
    } else {
        return item.byte_cost();
    }
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
/// `ByteCost::park_for_queue` (default `Ok(())`).
template <class T>
inline Result<void> park_for_queue(T& item) {
    if constexpr (requires { item.park_for_queue(); }) {
        return item.park_for_queue();
    } else {
        return Ok();
    }
}
#endif

/// `size_of::<T>()` of the Rust type a C++ queue item stands for.
template <class T>
struct RustSizeOf {
    static constexpr size_t value = sizeof(T);
};

/// Convert float multiplier to ratio (num, den). (`float_to_ratio`.)
std::pair<size_t, size_t> float_to_ratio(double mult);

inline constexpr uint8_t PRIORITY_TURN_PENDING = 1;
inline constexpr uint8_t PRIORITY_TURN_ACTIVE = 2;
inline constexpr uint8_t PRIORITY_TURN_NESTED_ADMISSION = 4;

/// Admit queue storage before allocation (`admitted_initial_capacity`).
/// Fragmented board startup may fit a smaller fixed ring even when the
/// requested full compact ring cannot fit.
size_t admitted_initial_capacity(size_t capacity, size_t item_bytes);

/// `allocate_initial_ring`.
template <class T>
VecDeque<T> allocate_initial_ring(size_t capacity, size_t item_bytes) {
    VecDeque<T> ring;
    for (;;) {
        capacity = admitted_initial_capacity(capacity, item_bytes);
        if (capacity == 0 || ring.try_reserve_exact(capacity)) break;
        capacity /= 2;
    }
    return ring;
}

#if SEDSNET_QUEUE_FAIR_LANES
/// A queued item's arbitration class, as computed by the queue's owner:
/// an optional owner and, for owned items, an optional stream, with the
/// item's priority and byte cost so arbitration scans only the tags.
/// (`pub(crate)` upstream.)
struct ItemTag {
    uint32_t owner_ = 0;
    uint32_t stream_ = 0;
    uint32_t cost_ = 0;
    uint8_t priority_ = 0;
    uint8_t flags_ = 0;

    static constexpr uint8_t TAGGED = 1;
    static constexpr uint8_t OWNER = 2;
    static constexpr uint8_t STREAM = 4;

    /// `ItemTag::new`.
    static ItemTag make(std::optional<uint32_t> owner, std::optional<uint32_t> stream, uint8_t priority, size_t cost) {
        ItemTag tag;
        tag.owner_ = owner.value_or(0);
        tag.stream_ = stream.value_or(0);
        // Queue costs are bounded by the queue budget; saturate anyway.
        tag.cost_ = cost > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(cost);
        tag.priority_ = priority;
        tag.flags_ = static_cast<uint8_t>(TAGGED | (owner ? OWNER : 0) | (stream ? STREAM : 0));
        return tag;
    }

    /// `raw`: the packed form for tight scans.
    struct Raw {
        uint32_t owner;
        uint32_t stream;
        uint32_t cost;
        uint8_t priority;
        bool has_owner;
        bool has_stream;
    };
    Raw raw() const {
        return Raw{owner_, stream_, cost_, priority_, (flags_ & OWNER) != 0, (flags_ & STREAM) != 0};
    }
    uint8_t priority() const { return priority_; }
    size_t cost() const { return cost_; }
    std::optional<uint32_t> owner() const {
        return (flags_ & OWNER) != 0 ? std::optional<uint32_t>(owner_) : std::nullopt;
    }
    std::optional<uint32_t> stream() const {
        return (flags_ & STREAM) != 0 ? std::optional<uint32_t>(stream_) : std::nullopt;
    }
    bool is_tagged() const { return (flags_ & TAGGED) != 0; }

    bool operator==(const ItemTag&) const = default;
};
static_assert(sizeof(ItemTag) == 16, "ItemTag matches the Rust layout (size_of::<ItemTag>() == 16)");

/// One queue's owned items at or below a priority threshold, kept current
/// across every queue change while all of them have one owner. With it, the
/// bulk loads and the victim of a saturated queue need no scan.
/// (`pub(crate)` upstream.)
struct BulkSummary {
    static constexpr uint64_t NO_STREAM = UINT64_MAX;

    uint8_t threshold = 0;
    /// `None`: no owned item at or below the threshold.
    std::optional<uint32_t> owner;
    size_t count = 0;
    size_t bytes = 0;
    /// The first item of the lowest priority among them: (index, priority).
    std::optional<std::pair<size_t, uint8_t>> best_;
    /// After that item left: look from this index for the next item of the
    /// same priority before trusting `best` again.
    std::optional<std::pair<size_t, uint8_t>> resume_;
    /// The first item's stream (`u64::MAX`: none), and whether all share it.
    uint64_t stream = NO_STREAM;
    bool uniform = true;

    static BulkSummary empty(uint8_t threshold) {
        BulkSummary out;
        out.threshold = threshold;
        return out;
    }

    bool counts(ItemTag tag) const { return tag.priority_ <= threshold && tag.owner().has_value(); }

    /// Record an owned item at `index` (in queue order during a scan, or a
    /// newly added one). `false`: a second owner; the summary is unusable.
    [[nodiscard]] bool add(size_t index, ItemTag tag);

    /// Account for removing `tag` at `index`.
    void remove(size_t index, ItemTag tag);

    /// The victim candidate: the first item of the lowest priority. Resolves
    /// a pending search over `tags` (queue order); `None` when it is unknown
    /// and the caller must rescan.
    template <class Tags>
    std::optional<std::optional<std::pair<size_t, uint8_t>>> best(const Tags& tags) {
        if (count == 0) return std::optional<std::pair<size_t, uint8_t>>();
        if (best_) return best_;
        if (!resume_ || !owner) return std::nullopt;
        const auto [resume, lowest] = *resume_;
        const uint32_t want = *owner;
        for (size_t i = resume; i < tags.size(); ++i) {
            const ItemTag& tag = tags[i];
            if (counts(tag) && tag.owner_ == want && tag.priority_ == lowest) {
                best_ = std::make_pair(i, lowest);
                resume_.reset();
                return best_;
            }
        }
        return std::nullopt;
    }

    bool operator==(const BulkSummary&) const = default;
};

inline bool BulkSummary::add(size_t index, ItemTag tag) {
    if (best_ && index <= best_->first) best_->first += 1;
    if (resume_ && index < resume_->first) resume_->first += 1;
    if (!counts(tag)) return true;
    const uint32_t tag_owner = tag.owner_;
    const uint64_t tag_stream = tag.stream() ? static_cast<uint64_t>(*tag.stream()) : NO_STREAM;
    if (owner) {
        if (*owner != tag_owner) return false;
        uniform = uniform && tag_stream == stream;
    } else {
        owner = tag_owner;
        stream = tag_stream;
        uniform = true;
    }
    count += 1;
    bytes = bytes > SIZE_MAX - tag.cost() ? SIZE_MAX : bytes + tag.cost();
    const uint8_t priority = tag.priority_;
    if (best_) {
        const auto [b, lowest] = *best_;
        // Earlier than every remaining candidate of its priority, or lower.
        if (priority < lowest || (priority == lowest && index < b)) best_ = std::make_pair(index, priority);
    } else if (resume_) {
        const auto [r, lowest] = *resume_;
        if (priority < lowest || (priority == lowest && index < r)) {
            best_ = std::make_pair(index, priority);
            resume_.reset();
        }
    } else if (count == 1) {
        best_ = std::make_pair(index, priority);
    }
    return true;
}

inline void BulkSummary::remove(size_t index, ItemTag tag) {
    if (counts(tag) && owner && *owner == tag.owner_) {
        count -= 1;
        bytes = bytes > tag.cost() ? bytes - tag.cost() : 0;
        if (count == 0) {
            *this = empty(threshold);
            return;
        }
    }
    if (best_) {
        const auto [b, lowest] = *best_;
        if (b == index) {
            best_.reset();
            resume_ = std::make_pair(index, lowest);
        } else if (index < b) {
            best_ = std::make_pair(b - 1, lowest);
        }
    }
    if (resume_ && index < resume_->first) resume_->first -= 1;
}

/// One `ItemTag` per queued item, kept in step with every queue mutation.
/// An item enters untagged and is classified at most once per generation;
/// replacing or updating an item clears its tag. The lane is freed when the
/// queue empties, so its memory is held only through a saturation episode.
struct TagLane {
    VecDeque<ItemTag> tags;
    uint32_t generation = 0;
    std::optional<BulkSummary> summary;
    // Untagged entries: classification visits the lane only while some exist.
    size_t untagged = 0;
    // The tag of the item about to be added, when its owner already has it.
    std::optional<ItemTag> hint;
};

/// `size_of::<TagLane>()` of the Rust layout, used by the lane's admission
/// probe: 152 on aarch64-apple-darwin, 104 on thumbv7em-none-eabihf
/// (`embedded,fair-admission`) and arm-linux-androideabi (measured with rustc 1.99.1 on upstream 6b8f12a).
inline constexpr size_t RUST_TAG_LANE_BYTES = sizeof(void*) == 8 ? 152 : 104;
#endif  // SEDSNET_QUEUE_FAIR_LANES

/// A double-ended queue with a maximum byte budget.
///
/// Policy:
/// - Byte budget is enforced by evicting from the front until the new item fits.
/// - `max_elems` is a hard cap. Fixed queues keep their initial allocation;
///   dynamic queues grow fallibly and reuse a slot if growth is refused.
/// - When the ring is full, we evict one item from the front before pushing.
/// - `cur_bytes` is kept consistent for *all* removal paths.
template <class T>
class BoundedDeque {
public:
    /// Create new bounded deque with byte budget and element cap
    /// (`BoundedDeque::new`). `starting_bytes` controls the initial
    /// allocation but will be clamped to `max_elems`. Aborts where upstream
    /// panics (`starting_bytes > max_bytes`, `max_bytes == 0`,
    /// `grow_mult < 1.0`).
    static BoundedDeque make(size_t max_bytes, size_t starting_bytes, double grow_mult);

    BoundedDeque(const BoundedDeque& other);
    BoundedDeque& operator=(const BoundedDeque& other) {
        if (this != &other) {
            BoundedDeque copy(other);
            *this = std::move(copy);
        }
        return *this;
    }
    BoundedDeque(BoundedDeque&&) noexcept = default;
    BoundedDeque& operator=(BoundedDeque&&) noexcept = default;

    /// Current length.
    size_t len() const { return q_.len(); }
    /// Check if empty.
    bool is_empty() const { return q_.is_empty(); }
    /// Items in queue order (`iter()`).
    const VecDeque<T>& iter() const { return q_; }
    /// The ring itself (upstream tests read the private `q` field).
    const VecDeque<T>& ring() const { return q_; }
    /// Check if item is contained in the queue.
    bool contains(const T& v) const {
        for (const T& item : q_) {
            if (item == v) return true;
        }
        return false;
    }
    /// Clear all items.
    void clear() {
        q_.clear();
        lane_cleared();
        cur_bytes_ = 0;
        fair_priority_cursor_ = UINT8_MAX;
        // Invalidate the debt, but keep an active owner reserved until its
        // callback returns; a reentrant clear cannot create a stale completion.
        fair_owed_flags_ &= PRIORITY_TURN_ACTIVE;
    }
    /// Current used bytes (according to `ByteCost`).
    size_t bytes_used() const { return cur_bytes_; }
    /// Maximum allowed bytes.
    size_t max_bytes() const { return max_bytes_; }
    /// Maximum allowed elements (hard cap).
    size_t max_elems() const { return max_elems_; }
    /// Underlying `VecDeque` capacity, bounded by `max_elems`.
    size_t capacity() const { return q_.capacity(); }

    /// `contains` for an ID window (`impl BoundedDeque<u64>`).
    bool contains_id(uint64_t id) const
        requires std::is_same_v<T, uint64_t>
    {
        auto [front, back] = q_.as_slices();
        for (auto ids : {front, back}) {
            size_t i = 0;
            for (; i + 4 <= ids.size(); i += 4) {
                if ((static_cast<int>(ids[i] == id) | static_cast<int>(ids[i + 1] == id) | static_cast<int>(ids[i + 2] == id) |
                     static_cast<int>(ids[i + 3] == id)) != 0) {
                    return true;
                }
            }
            for (; i < ids.size(); ++i) {
                if (ids[i] == id) return true;
            }
        }
        return false;
    }

    // ---- push.rs ----
#if SEDSNET_FEATURE_STD
    bool fits_prepared_batch(std::span<const size_t> costs) const;
    template <class F>
    void push_prepared_batch_item(T value, size_t cost, uint8_t priority, F priority_of);
#endif
    bool fits_replacement_group(size_t index, std::span<const size_t> costs) const;
    void replace_prepared_item(size_t index, T item, size_t cost);
    template <class F>
    void replace_prepared_group(size_t index, std::vector<std::pair<T, size_t>> values, F priority_of);
    Result<void> push_back(T v);
    template <class F>
    Result<void> push_back_prioritized(T v, F priority_of) {
        return push_back_prioritized_observed(std::move(v), std::move(priority_of), [](T&&) {});
    }
    template <class F, class E>
    Result<void> push_back_prioritized_observed(T v, F priority_of, E evicted);
    template <class F, class V, class E>
    Result<void> push_back_prioritized_select(T v, F priority_of, V victim, E evicted);

    // ---- pop.rs ----
    std::optional<T> pop_front();
    template <class F>
    std::optional<T> pop_front_fair(uint8_t& priority_burst, uint8_t max_priority_burst, F priority_of) {
        return pop_front_fair_if(priority_burst, max_priority_burst, std::move(priority_of),
                                 [](const T&) { return true; });
    }
    template <class F>
    std::optional<T> pop_front_bulk_fair(uint8_t& priority_burst, uint8_t max_priority_burst, F priority_of);
    template <class F, class G>
    std::optional<T> pop_front_fair_if(uint8_t& priority_burst, uint8_t max_priority_burst, F priority_of,
                                       G eligible) {
        return pop_front_fair_with_context(priority_burst, max_priority_burst, std::move(priority_of),
                                           [&](const VecDeque<T>&, const T& item) { return eligible(item); });
    }
    template <class F>
    void update_metadata(size_t index, F update);
    template <class F, class G>
    std::optional<T> pop_front_fair_with_context(uint8_t& priority_burst, uint8_t max_priority_burst, F priority_of,
                                                 G eligible);
    template <class F, class G>
    std::optional<std::pair<size_t, bool>> select_front_fair_deferred(uint8_t& priority_burst,
                                                                      uint8_t max_priority_burst, F priority_of,
                                                                      G eligible);
    /// The fairness rotation state (cursor, owed band, owed flags).
    std::tuple<uint8_t, uint8_t, uint8_t> fair_state() const {
        return {fair_priority_cursor_, fair_owed_priority_, fair_owed_flags_};
    }
    void restore_fair_state(std::tuple<uint8_t, uint8_t, uint8_t> state) {
        fair_priority_cursor_ = std::get<0>(state);
        fair_owed_priority_ = std::get<1>(state);
        fair_owed_flags_ = std::get<2>(state);
    }
    void cancel_deferred_turn() { fair_owed_flags_ &= PRIORITY_TURN_ACTIVE; }
    void finish_deferred_turn(uint8_t priority, bool owns, bool admitted, bool retained, uint8_t& priority_burst);
    uint8_t priority_fair_cursor() const { return fair_priority_cursor_; }
    template <class F, class G>
    std::optional<size_t> select_front_fair_with_context(uint8_t& priority_burst, uint8_t max_priority_burst,
                                                         F&& priority_of, G&& eligible);
    template <class F>
    Result<void> update_admitted(size_t index, size_t new_cost, F update);
    const T* get(size_t index) const { return q_.get(index); }
    std::optional<T> pop_back();
    std::optional<T> pop_lowest_priority() { return pop_back(); }
    template <class F>
    std::optional<uint8_t> lowest_priority(F priority_of) const {
        const T* tail = q_.back();
        if (tail == nullptr) return std::nullopt;
        return priority_of(*tail);
    }
    std::optional<T> remove_pos(size_t idx);
    void remove_value(const T& needle) {
        for (size_t i = 0; i < q_.len(); ++i) {
            if (q_[i] == needle) {
                (void)remove_pos(i);
                return;
            }
        }
    }
    template <class F>
    void retain(F keep) {
        retain_observed(std::move(keep), [](T&&) {});
    }
    template <class F, class E>
    void retain_observed(F keep, E evicted);

    // ---- lanes.rs ----
    bool needs_victim_for(size_t cost) const {
        return sat_add(cur_bytes_, cost) > max_bytes_ || q_.len() >= max_elems_ ||
               (fixed_capacity_ && q_.len() >= q_.capacity());
    }
#if SEDSNET_QUEUE_FAIR_LANES
    using TagRuns = std::pair<std::span<const ItemTag>, std::span<const ItemTag>>;
    std::optional<TagRuns> current_tags(uint32_t generation) const;
    bool tagging() const { return lane_ != nullptr; }
    void set_tag_hint(uint32_t generation, ItemTag tag);
    void clear_tag_hint() {
        if (lane_) lane_->hint.reset();
    }
    template <class C>
    bool tag_items(uint32_t generation, bool allocate, C classify);
    std::optional<std::pair<BulkSummary, std::optional<std::pair<size_t, uint8_t>>>> summary(uint8_t threshold);
    void set_summary(std::optional<BulkSummary> summary) {
        if (lane_) lane_->summary = summary;
    }
    TagRuns tags() const {
        // "tag_items succeeded"
        if (!lane_) SEDSNET_PANIC("tag_items succeeded");
        return lane_->tags.as_slices();
    }
#endif

private:
    BoundedDeque() = default;

    static size_t sat_add(size_t a, size_t b) { return b > SIZE_MAX - a ? SIZE_MAX : a + b; }
    static size_t sat_sub(size_t a, size_t b) { return a > b ? a - b : 0; }

    Result<void> prepare_push_fifo(size_t cost);
    bool ensure_room_for_one();
    template <class F>
    void insert_prioritized_prepared(T v, size_t cost, uint8_t new_priority, F& priority_of);

    void lane_added(size_t index);
    void lane_removed(size_t index);
    void lane_changed(size_t index);
    void lane_cleared();

    // Field order reproduces the Rust layout's size (11 words with fair
    // lanes, 10 without; asserted by the queue tests).
    VecDeque<T> q_;
    size_t max_bytes_ = 0;
    size_t cur_bytes_ = 0;
    size_t max_elems_ = 0;
    size_t grow_num_ = 0;
    size_t grow_den_ = 0;
    bool fixed_capacity_ = false;
    // Rotate bounded service opportunities through waiting lower bands.
    uint8_t fair_priority_cursor_ = UINT8_MAX;
    // Deferred router fairness lives in existing queue padding, not entries.
    uint8_t fair_owed_priority_ = 0;
    uint8_t fair_owed_flags_ = 0;
#if SEDSNET_QUEUE_FAIR_LANES
    // Arbitration tags, allocated only while a full queue needs a victim.
    std::unique_ptr<TagLane> lane_;
#endif
};

template <class T>
BoundedDeque<T> BoundedDeque<T>::make(size_t max_bytes, size_t starting_bytes, double grow_mult) {
    if (starting_bytes > max_bytes) SEDSNET_PANIC("starting_bytes must be less than max_bytes");  // "starting_bytes must be less than max_bytes"
    if (max_bytes == 0) SEDSNET_PANIC("max_bytes must be greater than 0");              // "max_bytes must be greater than 0"
    if (grow_mult < 1.0) SEDSNET_PANIC("grow_mult must be at least 1.0");             // "grow_mult must be at least 1.0"
    const size_t min_cost = RustSizeOf<T>::value > 0 ? RustSizeOf<T>::value : 1;
    const size_t max_elems = std::max<size_t>(max_bytes / min_cost, 1);
    const size_t starting_elems = starting_bytes / min_cost;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    constexpr bool compact = true;
#else
    constexpr bool compact = false;
#endif
    const size_t start_cap =
        (compact && grow_mult > 1.0) ? max_elems : std::min(std::max<size_t>(starting_elems, 1), max_elems);
    const auto [grow_num, grow_den] = float_to_ratio(grow_mult);

    BoundedDeque out;
    out.q_ = allocate_initial_ring<T>(start_cap, min_cost);
    out.max_bytes_ = max_bytes;
    out.cur_bytes_ = 0;
    out.max_elems_ = max_elems;
    out.grow_num_ = grow_num;
    out.grow_den_ = grow_den;
    out.fixed_capacity_ = grow_mult == 1.0 || compact;
    out.fair_priority_cursor_ = UINT8_MAX;
    out.fair_owed_priority_ = 0;
    out.fair_owed_flags_ = 0;
    return out;
}

template <class T>
BoundedDeque<T>::BoundedDeque(const BoundedDeque& other)
    : max_bytes_(other.max_bytes_),
      cur_bytes_(other.cur_bytes_),
      max_elems_(other.max_elems_),
      grow_num_(other.grow_num_),
      grow_den_(other.grow_den_),
      fixed_capacity_(other.fixed_capacity_),
      fair_priority_cursor_(other.fair_priority_cursor_),
      fair_owed_priority_(other.fair_owed_priority_),
      fair_owed_flags_(other.fair_owed_flags_) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    // A fixed queue's clone keeps its capacity (upstream's manual `Clone`).
    q_ = VecDeque<T>::with_capacity(other.q_.capacity());
    for (const T& item : other.q_) q_.push_back(item);
#else
    // Derived `Clone`: `VecDeque::clone` allocates exactly `len`.
    q_ = other.q_;
#endif
#if SEDSNET_QUEUE_FAIR_LANES
    if (other.lane_) lane_ = std::make_unique<TagLane>(*other.lane_);
#endif
}

}  // namespace sedsnet::queue

#include "queue/lanes.hpp"
#include "queue/pop.hpp"
#include "queue/push.hpp"
