// Port of src/router/completion.rs: opt-in SDK-owned bookkeeping for
// asynchronous packed transports.
#include "router.hpp"

#if SEDSNET_FEATURE_STD

#include <algorithm>
#include <cstring>

namespace sedsnet::router {

uint64_t serial() { return next_serial(SERIAL); }

uint64_t next_serial(std::atomic<uint64_t>& counter) {
    uint64_t n = counter.load(std::memory_order_seq_cst);
    for (;;) {
        if (n == UINT64_MAX) return 0;
        uint64_t next = n + 1;
        if (counter.compare_exchange_strong(n, next, std::memory_order_seq_cst, std::memory_order_seq_cst)) return n;
    }
}

bool is_retry_intent() { return INTENT.has_value() && INTENT->retry; }

IntentGuard::~IntentGuard() {
    if (armed_) INTENT = previous_;
}

Result<void> RetryTracker::invalidate_generation() const {
    auto l = inner_->ledger.lock();
    l->fence = serial();
    l->history.clear();
    return Ok();
}

PackedWriteLease RetryTracker::offer(std::span<const uint8_t> bytes) const {
    // External payload ownership is allocated outside the tracker lock.
    sedsnet::SharedSlice<uint8_t> owned_bytes = sedsnet::SharedSlice<uint8_t>::copy_from(bytes);
    auto l = inner_->ledger.lock();
    std::erase_if(l->pending, [](const std::weak_ptr<Write>& w) { return w.expired(); });
    std::optional<Intent> intent = INTENT;
    if (intent && !(intent->router == inner_->router && intent->birth != 0 && l->fence != 0 && intent->birth > l->fence)) {
        intent.reset();
    }
    size_t used = 0;
    for (const auto& weak : l->pending) {
        if (auto w = weak.lock()) used += w->bytes.len();
    }
    std::optional<Intent> tracked;
    if (intent && l->pending.size() < inner_->limits.max_pending && bytes.size() <= SIZE_MAX - used &&
        used + bytes.size() <= inner_->limits.max_pending_bytes && canonical(bytes)) {
        tracked = intent;
    }
    bool eligible = false;
    if (tracked && tracked->retry) {
        for (const History& h : l->history) {
            std::span<const uint8_t> hb = h.bytes.span();
            if (h.parent == tracked->parent && h.birth == tracked->birth && hb.size() == bytes.size() &&
                (hb.empty() || std::memcmp(hb.data(), bytes.data(), hb.size()) == 0)) {
                eligible = true;
                break;
            }
        }
    }
    auto w = std::make_shared<Write>();
    w->bytes = std::move(owned_bytes);
    w->fence = l->fence;
    w->parent = tracked ? tracked->parent : 0;
    w->birth = tracked ? tracked->birth : 0;
    w->eligible = eligible;
    if (tracked) l->pending.push_back(w);
    return PackedWriteLease(std::move(w), inner_);
}

std::span<const uint8_t> PackedWriteLease::bytes() const { return write_->bytes.span(); }

Result<void> PackedWriteLease::admit() const {
    if (tracker_) {
        auto l = tracker_->ledger.lock();
        if ((write_->flags.load(std::memory_order_acquire) & ADMITTED) == 0) {
            write_->admitted.store(serial(), std::memory_order_release);
            write_->flags.fetch_or(ADMITTED, std::memory_order_acq_rel);
        }
    } else {
        write_->flags.fetch_or(ADMITTED, std::memory_order_acq_rel);
    }
    return Ok();
}

bool PackedWriteLease::discard_if_retired() const {
    if (!tracker_) return false;
    auto l = tracker_->ledger.lock();
    uint8_t f = write_->flags.load(std::memory_order_acquire);
    if ((f & DISCARDED) != 0) return true;
    if (l->fence != 0 && l->fence == write_->fence && (f & RETIRED) != 0 && (f & STARTED) == 0) {
        write_->flags.fetch_or(DISCARDED, std::memory_order_acq_rel);
        return true;
    }
    return false;
}

WriteStart PackedWriteLease::try_start() const {
    std::optional<lock::RouterMutex<Ledger>::Guard> l;
    if (tracker_) l.emplace(tracker_->ledger.lock());
    uint8_t f = write_->flags.load(std::memory_order_acquire);
    if ((f & DISCARDED) != 0 ||
        ((f & RETIRED) != 0 && (f & STARTED) == 0 && l && (*l)->fence != 0 && (*l)->fence == write_->fence)) {
        write_->flags.fetch_or(DISCARDED, std::memory_order_acq_rel);
        return WriteStart::Retired;
    }
    if ((f & ADMITTED) == 0) return WriteStart::PendingAdmission;
    write_->flags.fetch_or(STARTED, std::memory_order_acq_rel);
    return WriteStart::Ready;
}

Result<WriteStart> PackedWriteLease::try_start_batch(std::span<const PackedWriteLease* const> leases) {
    if (leases.empty()) return WriteStart::Ready;
    const PackedWriteLease* first = leases[0];
    for (size_t index = 0; index < leases.size(); ++index) {
        const PackedWriteLease* lease = leases[index];
        for (size_t j = 0; j < index; ++j) {
            if (leases[j]->write_ == lease->write_) return Err(TelemetryError::BadArg());
        }
        const auto& a = first->tracker_;
        const auto& b = lease->tracker_;
        bool same = (a && b && a == b) || (!a && !b);
        if (!same) return Err(TelemetryError::BadArg());
    }
    std::optional<lock::RouterMutex<Ledger>::Guard> ledger;
    if (first->tracker_) ledger.emplace(first->tracker_->ledger.lock());
    for (const PackedWriteLease* lease : leases) {
        uint8_t flags = lease->write_->flags.load(std::memory_order_acquire);
        if ((flags & DISCARDED) != 0 || ((flags & RETIRED) != 0 && (flags & STARTED) == 0 && ledger &&
                                         (*ledger)->fence != 0 && (*ledger)->fence == lease->write_->fence)) {
            return WriteStart::Retired;
        }
    }
    for (const PackedWriteLease* lease : leases) {
        if ((lease->write_->flags.load(std::memory_order_acquire) & ADMITTED) == 0) return WriteStart::PendingAdmission;
    }
    for (const PackedWriteLease* lease : leases) lease->write_->flags.fetch_or(STARTED, std::memory_order_acq_rel);
    return WriteStart::Ready;
}

Result<void> PackedWriteLease::report_drained() const {
    if (!tracker_) return Ok();
    const TrackerInner& t = *tracker_;
    auto l = t.ledger.lock();
    uint8_t f = write_->flags.load(std::memory_order_acquire);
    if ((f & STARTED) == 0 || (f & DISCARDED) != 0) return Err(TelemetryError::BadArg());
    if ((f & DRAINED) != 0) return Ok();
    write_->flags.fetch_or(DRAINED, std::memory_order_acq_rel);
    if (write_->parent != 0 && l->drained.size() < 32 && t.clock) {
        l->drained.emplace_back(write_->parent, t.clock->now_ms());
    }
    if (write_->birth == 0 || l->fence == 0 || l->fence != write_->fence ||
        write_->bytes.len() > t.limits.history_bytes || t.limits.history_entries == 0) {
        return Ok();
    }
    auto history_bytes = [&]() {
        size_t sum = 0;
        for (const History& h : l->history) sum += h.bytes.len();
        return sum;
    };
    while (!l->history.empty() && (l->history.size() >= t.limits.history_entries ||
                                   sat_add(history_bytes(), write_->bytes.len()) > t.limits.history_bytes)) {
        l->history.erase(l->history.begin());
    }
    l->history.push_back(History{write_->parent, write_->birth, write_->bytes});
    return Ok();
}

bool canonical(std::span<const uint8_t> bytes) {
    if (bytes.empty() || (bytes[0] & 0x11) != 0) return false;
    auto f = wire_format::peek_routing_frame_info_unchecked(bytes);
    if (f.is_err()) return false;
    const wire_format::RoutingFrameInfo& info = f.value();
    return info.reliable.has_value() && info.reliable->flags == wire_format::RELIABLE_FLAG_UNSEQUENCED &&
           info.reliable->seq == 0 && info.reliable->ack == 0 && info.envelope.wire_shape.has_value() &&
           info.envelope.target_sender_count() != 0;
}

bool same_contract(uint64_t id, const RouterItem& data, std::span<const uint8_t> bytes) {
    auto retry_result = wire_format::unpack_packet_with_role_unchecked(bytes, false);
    if (retry_result.is_err()) return false;
    const Packet& retry = retry_result.value();
    auto same = [&](const Packet& original) {
        auto eq_bytes = [](std::span<const uint8_t> a, std::span<const uint8_t> b) {
            return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
        };
        auto eq_targets = [](std::span<const uint64_t> a, std::span<const uint64_t> b) {
            return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
        };
        if (!(original.packet_id() == id && retry.packet_id() == id && original.data_type() == retry.data_type() &&
              packet::sender_address_u32(original.sender()) == packet::sender_address_u32(retry.sender()) &&
              original.timestamp() == retry.timestamp() && original.nonce() == retry.nonce() &&
              original.data_size() == retry.data_size() && eq_bytes(original.payload(), retry.payload()) &&
              original.wire_shape().has_value() && original.wire_shape() == retry.wire_shape() &&
              !original.wire_target_senders().empty() &&
              eq_targets(original.wire_target_senders(), retry.wire_target_senders()))) {
            return false;
        }
        EndpointList a = wire_format::unique_sorted_endpoints(original.endpoints());
        EndpointList b = wire_format::unique_sorted_endpoints(retry.endpoints());
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
    };
    if (const Packet* original = data.as_packet()) return same(*original);
    auto packet = wire_format::unpack_packet_with_role_unchecked(data.as_packed()->span(), false);
    return packet.is_ok() && same(packet.value());
}

Result<std::pair<RouterSideId, RetryTracker>> Router::add_side_packed_leased_with_priority_and_options(
    std::string_view name, ArcFn<Result<void>(PackedWriteLease, uint8_t)> tx, RouterSideOptions options,
    RetryTrackerLimits limits) const {
    std::optional<RetryTracker> tracker_opt;
    {
        auto registry = retry_trackers.lock();
        std::erase_if(*registry, [](const std::weak_ptr<TrackerInner>& t) { return t.expired(); });
        std::optional<uint64_t> found;
        for (const auto& weak : *registry) {
            if (auto t = weak.lock()) {
                found = t->router;
                break;
            }
        }
        uint64_t router = found ? *found : serial();
        uint64_t fence = serial();
        auto inner = std::make_shared<TrackerInner>();
        inner->router = router;
        inner->clock = clock;
        inner->side.store(UINT64_MAX, std::memory_order_relaxed);
        inner->limits = limits;
        {
            auto ledger = inner->ledger.lock();
            ledger->drained.clear();
            ledger->fence = fence;
            ledger->pending.clear();
            ledger->history.clear();
        }
        registry->push_back(inner);
        tracker_opt.emplace(std::move(inner));
    }
    RetryTracker tracker = *tracker_opt;
    RetryTracker callback_tracker = tracker;
    RouterSideId side = add_side_packed_with_priority_and_options(
        name,
        [tx = std::move(tx), callback_tracker](std::span<const uint8_t> bytes, uint8_t priority) -> Result<void> {
            return tx(callback_tracker.offer(bytes), priority);
        },
        std::move(options));
    tracker.inner()->side.store(static_cast<uint64_t>(side), std::memory_order_release);
    // Publish a final fence after side installation. Parents born while
    // registration was in progress remain conservatively ineligible.
    SEDS_TRY(tracker.invalidate_generation());
    return std::make_pair(side, std::move(tracker));
}

uint64_t Router::retry_birth() const {
    bool any = false;
    {
        auto registry = retry_trackers.lock();
        for (const auto& w : *registry) {
            if (!w.expired()) {
                any = true;
                break;
            }
        }
    }
    return any ? serial() : 0;
}

std::pair<std::vector<std::pair<uint64_t, uint64_t>>, std::vector<uint64_t>> Router::retry_write_progress() const {
    std::vector<std::pair<uint64_t, uint64_t>> drained;
    std::vector<uint64_t> held;
    auto registry = retry_trackers.lock();
    for (const auto& weak : *registry) {
        auto t = weak.lock();
        if (!t) continue;
        auto l = t->ledger.lock();
        drained.insert(drained.end(), l->drained.begin(), l->drained.end());
        l->drained.clear();
        for (const auto& pw : l->pending) {
            auto w = pw.lock();
            if (!w) continue;
            uint8_t f = w->flags.load(std::memory_order_acquire);
            if (w->parent != 0 && (f & (DRAINED | DISCARDED | RETIRED)) == 0) held.push_back(w->parent);
        }
    }
    return {std::move(drained), std::move(held)};
}

IntentGuard Router::retry_queued_intent(std::optional<TxClaim> claim) const {
    std::optional<std::pair<uint64_t, bool>> queued;
    if (claim && claim->side_retry) {
        auto st = state.lock();
        if (std::optional<size_t> index = st->claim_index(claim->token)) {
            if (const TxQueued* q = st->transmit_queue.get(*index)) {
                queued = std::make_pair(q->deferred_since_ms, (q->disposable & TX_E2E_RETRY) != 0);
            }
        }
    }
    std::optional<uint64_t> parent;
    if (queued) parent = queued->first;
    return retry_intent(parent, queued.has_value() && queued->second);
}

IntentGuard Router::retry_intent(std::optional<uint64_t> parent, bool retry) const {
    std::optional<Intent> next;
    if (parent) {
        std::optional<uint64_t> birth;
        {
            auto st = state.lock();
            auto it = st->end_to_end_reliable_tx.find(*parent);
            if (it != st->end_to_end_reliable_tx.end()) birth = it->second->completion_epoch;
        }
        if (birth) {
            std::optional<uint64_t> router;
            {
                auto registry = retry_trackers.lock();
                for (const auto& weak : *registry) {
                    if (auto t = weak.lock()) {
                        router = t->router;
                        break;
                    }
                }
            }
            if (router) next = Intent{*router, *parent, *birth, retry};
        }
    }
    std::optional<Intent> previous = INTENT;
    INTENT = next;
    return IntentGuard(previous);
}

void Router::invalidate_retry_side(RouterSideId side) const {
    auto registry = retry_trackers.lock();
    std::erase_if(*registry, [&](const std::weak_ptr<TrackerInner>& weak) {
        auto t = weak.lock();
        if (!t) return true;
        if (t->side.load(std::memory_order_acquire) == static_cast<uint64_t>(side)) {
            (void)RetryTracker(std::move(t)).invalidate_generation();
            return true;
        }
        return false;
    });
}

void Router::retire_completed_writes(uint64_t id, const EndToEndReliableSent& completed, uint64_t cutoff) const {
    if (cutoff == 0 || completed.completion_epoch == 0) return;
    auto registry = retry_trackers.lock();
    for (const auto& weak : *registry) {
        auto t = weak.lock();
        if (!t) continue;
        auto l = t->ledger.lock();
        std::erase_if(l->pending, [](const std::weak_ptr<Write>& w) { return w.expired(); });
        for (const auto& pw : l->pending) {
            auto w = pw.lock();
            if (!w) continue;
            uint8_t f = w->flags.load(std::memory_order_acquire);
            uint64_t admission = w->admitted.load(std::memory_order_acquire);
            if (w->eligible && w->parent == id && w->birth == completed.completion_epoch && l->fence != 0 &&
                w->fence == l->fence && admission != 0 && admission < cutoff && (f & ADMITTED) != 0 &&
                (f & (STARTED | DISCARDED)) == 0 && same_contract(id, completed.data, w->bytes.span())) {
                w->flags.fetch_or(RETIRED, std::memory_order_acq_rel);
            }
        }
    }
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_STD
