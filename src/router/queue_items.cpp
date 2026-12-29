// Port of src/router/queue_items.rs: queue item byte costs and parking,
// replay markers, the per-pass busy-side record and the queued-TX activity
// guard. (`impl ByteCost for u64` is queue.hpp's built-in `uint64_t` cost.)
#include <bit>
#include "platform.hpp"
#include <cstdlib>

#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
Result<void> RouterItem::park_for_queue() {
    if (Packet* packet = as_packet()) {
        SEDS_TRY(packet->park_for_queue());
    } else {
        SEDS_TRY(as_packed()->park_for_queue());
    }
    return Ok();
}

Result<void> RouterTxItem::park_for_queue() {
    if (RouterItem* item = data()) return item->park_for_queue();
    if (ReliableReplay* replay = as_reliable_replay()) return replay->bytes.park_for_queue();
    return Ok();
}
#endif

size_t RouterTxItem::byte_cost() const {
    if (const RouterItem* item = data()) return router_item_byte_cost(*item);
    if (as_end_to_end_replay() != nullptr) return sizeof(uint64_t);
    const ReliableReplay* replay = as_reliable_replay();
    return rust_size::SHARED_BYTES + replay->bytes.len();
}

std::optional<ReplayMarkerKey> RouterTxItem::replay_marker_key() const {
    if (const EndToEndReplay* e2e = as_end_to_end_replay()) return ReplayMarkerKey::EndToEnd(e2e->packet_id);
    if (const ReliableReplay* hop = as_reliable_replay()) return ReplayMarkerKey::Hop(hop->dst, hop->ty, hop->seq);
    return std::nullopt;
}

void PassBusySides::take_failures(RouterInner& st, uint64_t now_ms) {
    uint64_t failed = std::exchange(st.tx_failed_sides, 0);
    if (!last_priority) return;
    const uint8_t priority = *last_priority;
    last_priority.reset();
    const bool was_passed_over = std::exchange(passed_over, false);
    if (failed == 0) {
        // The other sides had their turn: the refusing sides go again.
        if (was_passed_over) clear();
        return;
    }
    if (len == 0) since_ms = now_ms;
    while (failed != 0) {
        const auto side = static_cast<uint16_t>(std::countr_zero(failed));
        failed &= failed - 1;
        const size_t n = len;
        bool found = false;
        for (size_t i = 0; i < n; ++i) {
            if (entries[i].first == side) {
                entries[i].second = entries[i].second > priority ? entries[i].second : priority;
                found = true;
                break;
            }
        }
        if (!found && n < PASS_BUSY_SIDES) {
            entries[n] = {side, priority};
            len += 1;
        }
    }
}

bool PassBusySides::passes_over(const TxQueued& item) const {
    if (len == 0) return false;
    RouterSideId dst = 0;
    if (const auto* to_side = item.item.as_to_side()) {
        dst = to_side->dst;
    } else if (const auto* replay = item.item.as_reliable_replay()) {
        dst = replay->dst;
    } else {
        return false;
    }
    if (dst > UINT16_MAX) return false;
    for (size_t i = 0; i < len; ++i) {
        if (entries[i].first == static_cast<uint16_t>(dst) && item.priority <= entries[i].second) return true;
    }
    return false;
}

#if SEDSNET_FEATURE_STD
QueuedTxActivityGuard::~QueuedTxActivityGuard() {
    if (router == nullptr) return;  // moved from
    auto state = router->state.lock();
    if (key) {
        auto& slot = state->active_queued_types[static_cast<size_t>(key->slot - 1)];
        if (slot.first != key->kind) SEDSNET_PANIC("active queued type guard changed owner");  // "active queued type guard changed owner"
        if (slot.second == 0) SEDSNET_PANIC("active queued type underflow");         // "active queued type underflow"
        slot.second -= 1;
        if (slot.second == 0) slot.first = 0;
    }
    const size_t total = router->active_queued_tx.load(std::memory_order_acquire);
    if (total == 0) SEDSNET_PANIC("active queued TX underflow");  // "active queued TX underflow"
    router->active_queued_tx.store(total - 1, std::memory_order_release);
}
#endif

}  // namespace sedsnet::router
