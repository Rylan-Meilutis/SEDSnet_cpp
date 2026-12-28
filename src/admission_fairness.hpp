// Port of src/admission_fairness.rs: cold-path pressure arbitration. No
// retained state, payload copies or heap scratch. Built where upstream
// builds it: `#[cfg(any(feature = "std", feature = "fair-admission"))]`.
//
// `compact_incoming` takes upstream's `side_transport::SideHeaderTemplate`;
// it is a template here over any type with that struct's `data_type()`,
// `has_target_contract()` and `source_address()` accessors, so this module
// does not depend on the side-transport port.
#pragma once

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

#include "config.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "queue.hpp"

namespace sedsnet::admission_fairness {

/// `eligible` (private upstream; used by the `compact_incoming` template).
bool eligible(DataType ty, uint8_t priority, bool reliable, bool frozen);

std::optional<uint32_t> packet_owner(const Packet& packet, uint8_t priority);
std::optional<uint32_t> packed_owner(std::span<const uint8_t> bytes, uint8_t priority);
std::optional<std::pair<uint32_t, uint8_t>> incoming(std::span<const uint8_t> bytes);

/// The full retained header has already been validated.
/// Classify before reconstruction allocates, using no new retained state.
template <class SideHeaderTemplate>
std::optional<std::pair<uint32_t, uint8_t>> compact_incoming(const SideHeaderTemplate& template_) {
    std::optional<DataType> ty = template_.data_type();
    if (!ty) return std::nullopt;
    auto meta = config::try_get_message_meta(*ty);
    if (!meta) return std::nullopt;
    const uint8_t priority = scheduler_priority(*ty);
    if (!eligible(*ty, priority, meta->reliable != ReliableMode::None, template_.has_target_contract())) {
        return std::nullopt;
    }
    std::optional<uint32_t> source = template_.source_address();
    if (!source) return std::nullopt;
    return std::make_pair(*source, priority);
}

/// `Load` (private upstream).
struct Load {
    uint32_t sender = 0;
    size_t bytes = 0;
    size_t count = 0;
    bool operator==(const Load&) const = default;
};

/// Senders (or streams) one scan tracks. A scan sees the senders whose bulk
/// is queued on this node; beyond the table it refuses to pick a victim
/// (`overflow`). 16 on embedded keeps a scan's tables small on small task
/// stacks (they live on the stack of the publishing thread).
#if SEDSNET_FEATURE_STD
inline constexpr size_t LOAD_SLOTS = 32;
#else
inline constexpr size_t LOAD_SLOTS = 16;
#endif

class Loads {
public:
    Loads() = default;
    static Loads make() { return Loads(); }

    void record(uint32_t sender, size_t bytes) { record_run(sender, bytes, 1); }
    /// `count` consecutive `record(sender, _)` calls totalling `bytes`.
    void record_run(uint32_t sender, size_t bytes, size_t count) { (void)record_slot(sender, bytes, count); }
    /// [`Self::record_run`], returning the sender's slot (`None` once the
    /// bounded catalog overflowed for a new sender).
    std::optional<size_t> record_slot(uint32_t sender, size_t bytes, size_t count);
    std::optional<size_t> slot_of(uint32_t sender) const;
    /// Queue limits must shed the dominant sender even when that sender is
    /// the producer of the new frame. Otherwise its newest frame repeatedly
    /// evicts the only report retained for a slower peer.
    std::optional<uint32_t> queue_victim(std::optional<uint32_t> incoming) const;
    std::optional<uint32_t> dominant_other(uint32_t incoming) const;

    /// Equal recorded peers, in order (upstream test-only `PartialEq`).
    friend bool operator==(const Loads& a, const Loads& b) {
        if (a.overflow_ != b.overflow_ || a.len_ != b.len_) return false;
        for (size_t i = 0; i < a.len_; ++i) {
            if (!(a.peers_[i] == b.peers_[i])) return false;
        }
        return true;
    }

private:
    std::array<Load, LOAD_SLOTS> peers_{};
    size_t len_ = 0;
    bool overflow_ = false;
};

namespace detail {

template <class Item, class Items, class O, class P, class S, class C>
std::optional<size_t> victim_in(size_t len, Items&& items, const Item& incoming, O&& owner, P&& priority,
                                S&& stream, C&& cost, std::optional<uint32_t>& selected) {
    std::optional<uint32_t> incoming_owner = owner(incoming);
    if (!incoming_owner) {
        if (len == 0) return std::nullopt;
        return len - 1;
    }
    const uint8_t incoming_priority = priority(incoming);
    uint32_t victim = 0;
    if (selected) {
        victim = *selected;
    } else {
        Loads loads;
        items([&](size_t, const Item& item) {
            if (priority(item) <= incoming_priority) {
                if (auto source = owner(item)) loads.record(*source, cost(item));
            }
        });
        auto chosen = loads.queue_victim(incoming_owner);
        if (!chosen) return std::nullopt;
        selected = *chosen;
        victim = *chosen;
    }
    // One pass over the victim owner's items: the byte load per stream, and
    // the first lowest-priority item overall and per stream (the candidate
    // whichever stream the selector below picks).
    Loads streams;
    std::optional<std::pair<uint8_t, size_t>> best_any;
    std::array<std::pair<uint8_t, size_t>, LOAD_SLOTS> best_by_stream;
    best_by_stream.fill({UINT8_MAX, SIZE_MAX});
    items([&](size_t index, const Item& item) {
        const uint8_t item_priority = priority(item);
        if (item_priority > incoming_priority || owner(item) != std::optional<uint32_t>(victim)) return;
        if (!best_any || item_priority < best_any->first) best_any = std::make_pair(item_priority, index);
        if (auto ty = stream(item)) {
            if (auto slot = streams.record_slot(*ty, cost(item), 1)) {
                if (item_priority < best_by_stream[*slot].first || best_by_stream[*slot].second == SIZE_MAX) {
                    best_by_stream[*slot] = std::make_pair(item_priority, index);
                }
            }
        }
    });
    // Reuse the bounded selector within the selected owner: repeated message
    // types yield first, then this incoming type's previous value, then the
    // ordinary priority fallback. No per-type reservation is retained.
    std::optional<uint32_t> incoming_stream = victim == *incoming_owner ? stream(incoming) : std::nullopt;
    std::optional<uint32_t> stream_victim = streams.queue_victim(incoming_stream);
    if (!stream_victim) {
        if (!best_any) return std::nullopt;
        return best_any->second;
    }
    auto slot = streams.slot_of(*stream_victim);
    if (!slot) return std::nullopt;
    if (best_by_stream[*slot].second == SIZE_MAX) return std::nullopt;
    return best_by_stream[*slot].second;
}

}  // namespace detail

/// No classification or scratch work until the bounded queue needs a victim.
/// Internal controls retain the ordinary priority selector.
template <class T, class O, class P, class S>
std::optional<size_t> queue_victim(const queue::BoundedDeque<T>& queue, const T& incoming, O owner, P priority,
                                   S stream, std::optional<uint32_t>& selected) {
    auto items = [&](auto&& visit) {
        size_t index = 0;
        for (const T& item : queue.iter()) visit(index++, item);
    };
    return detail::victim_in(queue.len(), items, incoming, owner, priority, stream,
                             [](const T& item) { return queue::byte_cost(item); }, selected);
}

#if SEDSNET_QUEUE_FAIR_LANES
/// [`queue_victim`] over a queue's arbitration tags (`front` then `back`, in
/// queue order) and the incoming item's tag, which carry the same owner,
/// stream, priority and cost the classifiers would compute: the same choice
/// without re-parsing every queued frame for every admission.
std::optional<size_t> queue_victim_tagged(std::pair<std::span<const queue::ItemTag>, std::span<const queue::ItemTag>> runs,
                                          queue::ItemTag incoming, std::optional<uint32_t>& selected);
#endif

}  // namespace sedsnet::admission_fairness

#endif  // SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
