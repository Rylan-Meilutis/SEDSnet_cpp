// Port of src/router/batch_tx.rs: delta batching on side egress
// (`batch-delta`).
//
// The router, not the application, batches: a data frame bound for a side
// whose every live peer advertises `LINK_CAPABILITY_BATCH_DELTA` joins that
// side's pending batch instead of going out alone. The batch goes out when
// the next frame would not fit (`batch_max_bytes`, the side's
// `max_frame_bytes`, 64 items), when its oldest frame has waited
// `batch_max_delay_ms` (after the queued frames of the same service pass),
// or when the application calls `Router::flush_side_batches`. A batch of one
// frame goes out as that frame, through the side's usual encoding.
//
// Never batched (so never delayed): reliable types, `Error`-class and
// `ABORT` types, command types, urgent types, frames at or above
// `batch_bypass_priority`, frames carrying a reliable header, frames of a
// latest-value turn, sealed frames and frames too large for a batch. Those go
// out at once; a frame whose type already waits in the batch flushes the
// batch first, so a type's frames keep their order. A router dropped with
// batches pending drops them.
#include "router.hpp"
#include "platform.hpp"

#if SEDSNET_FEATURE_BATCH_DELTA

#include <algorithm>

#include "zstd_codec.hpp"

namespace sedsnet::router {

using wire_bundle::batch::BatchOptions;
using wire_bundle::batch::BatchWriter;
using wire_bundle::batch::MAX_BATCH_ITEMS;
using wire_bundle::batch::MAX_BATCH_RAW;
using wire_bundle::batch::OuterCodec;

/// Exempt flags by type, so a frame costs one atomic load instead of a
/// schema lookup and a name compare. Slot word: `id << 16 | generation << 1
/// | exempt` for type ids below 65536 (others are looked up each time); the
/// schema generation (low 15 bits) retires entries when the schema or the
/// urgent table changes. A cached "exempt" is trusted; a cached "not exempt"
/// is confirmed against the type's delivery fields.
std::atomic<uint32_t> EXEMPT_CACHE[32] = {
    UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
    UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
    UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
    UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
};

PendingBatch PendingBatch::make(size_t budget, uint64_t now) {
    BatchOptions opts;
    opts.codec = OuterCodec::None;
    opts.group_crc = false;
    opts.max_raw_bytes = budget;
    // The node table is not negotiated between peers.
    opts.node_table = false;
    // Reliable types never batch (`batch_exempt_type`); the writer refuses
    // any reliable frame that got this far.
    opts.refuse_reliable = true;
    PendingBatch out{BatchWriter::make(opts), now, {}, 0, budget};
    return out;
}

/// The items from `from` on, as a batch of their own.
PendingBatch PendingBatch::rest(size_t from) const {
    PendingBatch out = make(budget, first_ms);
    out.priority = priority;
    for (size_t i = from; i < frames.size(); ++i) {
        const auto& [frame, ty] = frames[i];
        // Items of a batch that fitted fit again; one that does not is still
        // sent alone from `frames`.
        (void)out.writer.try_push(std::span<const uint8_t>(frame));
        out.frames.emplace_back(frame, ty);
    }
    return out;
}

/// A type whose frames never wait in a batch, whatever the configuration.
bool batch_exempt_type_uncached(DataType ty) {
    return is_internal_control_type(ty) || ty == DataType::MANAGED_VARIABLE_REQUEST ||
           ty == DataType::MANAGED_VARIABLE_VALUE || ty == DataType::DISCOVERY_SCHEMA ||
           ty == DataType::DISCOVERY_SCHEMA_REQUEST || is_reliable_type(ty) || type_is_urgent(ty) ||
           config::message_never_batches(ty);
}

/// The schema checks a cached "not exempt" answer is confirmed with, so a
/// stale entry can only err toward sending a frame at once: reliable and
/// command types.
bool batch_exempt_by_delivery_meta(DataType ty) {
    const auto [reliable, priority] = config::message_delivery_meta(ty);
    return reliable != ReliableMode::None || priority >= config::COMMAND_SCHEMA_PRIORITY;
}

bool batch_exempt_type(DataType ty) {
    if (ty.value > UINT16_MAX) {
        return batch_exempt_type_uncached(ty);
    }
    const uint16_t id = static_cast<uint16_t>(ty.value);
    const uint32_t generation = config::schema_generation() & 0x7FFF;
    const uint32_t tag = (static_cast<uint32_t>(id) << 16) | (generation << 1);
    std::atomic<uint32_t>& slot = EXEMPT_CACHE[static_cast<size_t>(id) % 32];
    const uint32_t word = slot.load(std::memory_order_relaxed);
    if (word != UINT32_MAX && (word & ~uint32_t{1}) == tag) {
        return (word & 1) != 0 || batch_exempt_by_delivery_meta(ty);
    }
    const bool exempt = batch_exempt_type_uncached(ty);
    slot.store(tag | static_cast<uint32_t>(exempt), std::memory_order_relaxed);
    return exempt;
}

#if defined(SEDSNET_TEST_HOOKS) && SEDSNET_TEST_HOOKS
/// Store a cached "not exempt" for `ty` under the current generation, as a
/// stale entry 32768 schema changes old would look (test-only upstream).
void cache_not_exempt_for_test(DataType ty) {
    if (ty.value > UINT16_MAX) SEDSNET_PANIC("small test type id");  // "small test type id"
    const uint16_t id = static_cast<uint16_t>(ty.value);
    const uint32_t generation = config::schema_generation() & 0x7FFF;
    EXEMPT_CACHE[static_cast<size_t>(id) % 32].store((static_cast<uint32_t>(id) << 16) | (generation << 1),
                                                    std::memory_order_relaxed);
}
#endif

/// A type's bit in `Router::batch_types` (32 bits: no 64-bit atomics on
/// Cortex-M4).
uint32_t type_bit(DataType ty) { return uint32_t{1} << (ty.value % 32); }

/// Which outer codecs every live peer of a side decodes, or `None` when a
/// live peer cannot take batches (or the side has no known peer).
std::optional<std::pair<bool, bool>> batch_link_locked(const RouterInner& st, RouterSideId side, uint64_t now) {
    const DiscoverySideState* route = st.discovery_routes.find(side);
    if (route == nullptr) return std::nullopt;
    bool any = false;
    bool lz = true;
    bool zstd = true;
    for (const auto& [name, peer] : route->announcers) {
        (void)name;
        if (!peer->has_live_hop_local_evidence(now)) continue;
        if (!peer->link_capabilities) return std::nullopt;
        const uint32_t flags = peer->link_capabilities->flags;
        if ((flags & discovery::LINK_CAPABILITY_BATCH_DELTA) == 0) {
            return std::nullopt;
        }
        lz &= (flags & discovery::LINK_CAPABILITY_BATCH_LZ) != 0;
        zstd &= (flags & discovery::LINK_CAPABILITY_BATCH_ZSTD) != 0;
        any = true;
    }
    if (!any) return std::nullopt;
#if SEDSNET_FEATURE_BATCH_ZSTD
    constexpr bool kBatchZstd = true;
#else
    constexpr bool kBatchZstd = false;
#endif
    return std::make_pair(lz, zstd && kBatchZstd && zstd_codec::zstd_encode_capable());
}

/// Largest batch frame for a side.
size_t batch_budget(const RouterSideOptions& opts) {
    const size_t cap = config::runtime_batch_max_bytes();
    const size_t side = opts.max_frame_bytes;
    size_t budget;
    if (cap == 0 && side == 0) {
        // Neither limits it: the build default, not the 4 KiB maximum.
        budget = std::max(config::BATCH_MAX_BYTES, MIN_ITEM_ROOM * 8);
    } else if (cap == 0) {
        budget = side;
    } else if (side == 0) {
        budget = cap;
    } else {
        budget = std::min(cap, side);
    }
    return std::min(budget, MAX_BATCH_RAW);
}

/// Whether a frame of `priority` bound for this side may wait in its batch:
/// batching is on, neither the frame nor its type is exempt, and every live
/// peer of the side decodes batches (or a batch already waits).
bool Router::batch_wanted(const SideTxAdmission& admission, DataType ty, uint8_t priority,
                          EgressService service) const {
    if (config::runtime_batch_max_delay_ms() == 0
        // 255 and 254 (acks, discovery, time sync, boosted small controls)
        // never wait, whatever the setting.
        || static_cast<uint32_t>(priority) >= std::min<uint32_t>(config::runtime_batch_bypass_priority(), 254) ||
        batch_exempt_type(ty)) {
        return false;
    }
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (service.kind != 0) {
        return false;
    }
#endif
    (void)service;
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    if (side_compact_bundle_active(admission.side)) {
        return false;
    }
#endif
    auto st = state.lock();
    return st->batch_tx.find(admission.side) != st->batch_tx.end() ||
           batch_link_locked(*st, admission.side, clock->now_ms()).has_value();
}

/// Before a frame that does not join goes out alone: when frames of its
/// type wait in the side's batch, send the batch first, so the type's frames
/// keep their order. A batch the side refuses makes the frame wait too.
Result<void> Router::batch_before_direct(const SideTxAdmission& admission, const RouterTxHandlerFn& handler,
                                         DataType ty) const {
    // One load when no frame of this type can be waiting.
    if ((batch_types.load(std::memory_order_relaxed) & type_bit(ty)) == 0) {
        return Ok();
    }
    return batch_flush_for_type(admission, handler, ty);
}

Result<void> Router::batch_flush_for_type(const SideTxAdmission& admission, const RouterTxHandlerFn& handler,
                                          DataType ty) const {
    bool waiting = false;
    {
        auto st = state.lock();
        auto it = st->batch_tx.find(admission.side);
        if (it != st->batch_tx.end()) {
            waiting = std::any_of(it->second.frames.begin(), it->second.frames.end(),
                                  [&](const auto& item) { return item.second == ty; });
        }
    }
    if (waiting) {
        if (batch_flush_side(admission, handler).is_err()) {
            return Err(batch_busy());
        }
    }
    return Ok();
}

/// Put a canonical frame in its side's batch when it can join, else send it
/// as usual: the outcome of either.
PackedFrameOutcome Router::batch_or_offer(const SideTxAdmission& admission, const RouterTxHandlerFn& handler,
                                          SharedBytes frame, PackedFrameOffer offer, bool& admitted) const {
    const size_t len = frame.len();
    auto offered = batch_offer(admission, handler, frame, offer.ty, offer.priority);
    if (offered.is_err()) {
        return PackedFrameOutcome{Err(std::move(offered).error()), 0, 0};
    }
    if (offered.value()) {
        admitted = true;
        return PackedFrameOutcome{Ok(), 1, len};
    }
    auto frames = encode_side_transport_frames(admission.side, admission.opts, std::move(frame));
    if (frames.is_err()) {
        return PackedFrameOutcome{Err(std::move(frames).error()), 0, 0};
    }
    return offer_packed_side_frames(admission, handler, std::move(frames).value(), offer, admitted);
}

/// Offer a canonical frame to `side`'s batch. `Ok(true)`: it joined (it
/// counts as handed to the side). `Ok(false)`: send it as usual now. An
/// error is transient: the batch ahead of the frame was refused, the frame
/// was not taken and the caller retries it like any refused frame.
Result<bool> Router::batch_offer(const SideTxAdmission& admission, const RouterTxHandlerFn& handler,
                                 const SharedBytes& frame_in, DataType ty, uint8_t priority) const {
    const RouterSideId side = admission.side;
    const size_t budget = batch_budget(admission.opts);
    // Items carry the payload encoding this side negotiated, as frames sent
    // alone do (applying it again later changes nothing).
    SEDS_TRY_ASSIGN(const SharedBytes frame, payload_for_transport_side_at(side, frame_in, clock->now_ms()));
    // Two rounds at most: a full batch is flushed once, then the frame starts
    // the next one or goes out alone.
    for (int round = 0; round < 2; ++round) {
        const uint64_t now = clock->now_ms();
        // `drop(st)` releases the lock early, as upstream.
        std::optional<lock::RouterMutex<RouterInner>::Guard> st;
        st.emplace(state.lock());
        if (!batch_link_locked(**st, side, now)) {
            const bool pending = (*st)->batch_tx.find(side) != (*st)->batch_tx.end();
            st.reset();
            if (pending) {
                if (batch_flush_side(admission, handler).is_err()) return Err(batch_busy());
            }
            return false;
        }
        auto slot = (*st)->batch_tx.find(side);
        if (slot == (*st)->batch_tx.end()) {
            slot = (*st)->batch_tx.emplace(side, PendingBatch::make(budget, now)).first;
        }
        PendingBatch& pending = slot->second;
        auto pushed = pending.writer.try_push(std::span<const uint8_t>(frame));
        if (pushed.is_ok() && pushed.value()) {
            if (pending.frames.empty()) {
                pending.first_ms = now;
            }
            pending.frames.emplace_back(frame, ty);
            pending.priority = std::max(pending.priority, priority);
            batch_types.fetch_or(type_bit(ty), std::memory_order_relaxed);
            const bool full =
                pending.writer.count() >= MAX_BATCH_ITEMS || pending.writer.raw_len() + MIN_ITEM_ROOM > pending.budget;
            batch_pending.store(true, std::memory_order_relaxed);
            st.reset();
            if (full) {
                // The frame is in; a refused flush keeps the batch for the
                // next service pass.
                (void)batch_flush_side(admission, handler);
            }
            return true;
        }
        if (pushed.is_ok() && pending.writer.is_empty()) {
            // Too large for any batch on this side.
            (*st)->batch_tx.erase(slot);
            return false;
        }
        if (pushed.is_ok()) {
            st.reset();
            if (batch_flush_side(admission, handler).is_err()) return Err(batch_busy());
            continue;
        }
        // Sealed or otherwise not batchable: keep its type's order behind
        // what is already waiting.
        const bool empty = pending.writer.is_empty();
        if (empty) {
            (*st)->batch_tx.erase(slot);
        }
        st.reset();
        if (!empty) {
            if (batch_flush_side(admission, handler).is_err()) return Err(batch_busy());
        }
        return false;
    }
    return false;
}

/// Send `side`'s pending batch now. A transient refusal keeps what was not
/// sent pending; any other error drops the batch and counts a handler
/// failure per unsent item, as for frames sent alone.
Result<void> Router::batch_flush_side(const SideTxAdmission& admission, const RouterTxHandlerFn& handler) const {
    const RouterSideId side = admission.side;
    std::optional<PendingBatch> taken;
    {
        auto st = state.lock();
        auto it = st->batch_tx.find(side);
        if (it != st->batch_tx.end()) {
            taken.emplace(std::move(it->second));
            st->batch_tx.erase(it);
        }
    }
    if (!taken) {
        return Ok();
    }
    PendingBatch& pending = *taken;
    auto result = batch_send(admission, handler, pending);
    if (result.is_err()) {
        const auto& [err, sent] = result.error();
        if (is_transient_tx_error(err)) {
            auto st = state.lock();
            // A batch that formed meanwhile is newer: keep this one only when
            // the slot is free.
            if (st->batch_tx.find(side) == st->batch_tx.end()) {
                if (sent == 0) {
                    st->batch_tx.emplace(side, std::move(pending));
                } else {
                    st->batch_tx.emplace(side, pending.rest(sent));
                }
            }
        } else {
            for (size_t i = sent; i < pending.frames.size(); ++i) {
                note_side_tx_failure(side, pending.frames[i].second, 1);
            }
        }
    }
    {
        auto st = state.lock();
        batch_note_waiting_locked(*st);
    }
    if (result.is_err()) {
        return Err(std::move(result).error().first);
    }
    return Ok();
}

/// Recompute the waiting flags from the batches left (under the lock).
void Router::batch_note_waiting_locked(const RouterInner& st) const {
    uint32_t types = 0;
    for (const auto& [side, pending] : st.batch_tx) {
        (void)side;
        for (const auto& item : pending.frames) {
            types |= type_bit(item.second);
        }
    }
    batch_types.store(types, std::memory_order_relaxed);
    batch_pending.store(!st.batch_tx.empty(), std::memory_order_relaxed);
}

/// Send a batch: as one batch frame when every live peer still decodes
/// batches, else its items one by one. The error says how many items left
/// before it.
Expected<void, std::pair<TelemetryError, size_t>> Router::batch_send(const SideTxAdmission& admission,
                                                                     const RouterTxHandlerFn& handler,
                                                                     const PendingBatch& pending) const {
    using Out = Expected<void, std::pair<TelemetryError, size_t>>;
    const RouterSideId side = admission.side;
    const size_t count = pending.frames.size();
    // Peers can change while a batch waits: decide at departure.
    std::optional<std::pair<bool, bool>> link;
    {
        auto st = state.lock();
        link = batch_link_locked(*st, side, clock->now_ms());
    }
    if (!(link && count > 1 && pending.writer.count() == count)) {
        for (size_t i = 0; i < pending.frames.size(); ++i) {
            const auto& [frame, ty] = pending.frames[i];
            auto frames = encode_side_transport_frames(side, admission.opts, frame);
            if (frames.is_err()) {
                return Out::err({std::move(frames).error(), i});
            }
            bool admitted = false;
            PackedFrameOffer offer;
            offer.ty = ty;
            offer.priority = pending.priority;
            offer.service = EgressService{};
            auto outcome = offer_packed_side_frames(admission, handler, std::move(frames).value(), offer, admitted);
            if (outcome.result.is_err()) {
                return Out::err({std::move(outcome.result).error(), i});
            }
        }
        return Out::ok();
    }
    const auto [lz, zstd] = *link;
    const size_t zstd_min = config::runtime_batch_zstd_min_items();
    OuterCodec codec;
    if (zstd && zstd_min != 0 && count >= zstd_min) {
        codec = OuterCodec::Zstd;
    } else if (lz) {
        codec = OuterCodec::LzLite;
    } else {
        codec = OuterCodec::None;
    }
    const auto bytes = pending.writer.encode(codec);
    if (!bytes) {
        return Out::err({TelemetryError::BadArg(), 0});
    }
    auto sent = retry_with_attempts(config::runtime_max_handler_retries(), [&]() -> Result<void> {
        return packed_handler_call(side, handler, std::span<const uint8_t>(*bytes), pending.priority, EgressService{});
    });
    if (sent.is_err()) {
        return Out::err({std::move(sent).error().first, 0});
    }
    return Out::ok();
}

/// Send batches whose oldest frame has waited the configured delay (called
/// on every queue service pass; one load when none waits).
void Router::batch_flush_due() const {
    if (batch_pending.load(std::memory_order_relaxed)) {
        batch_flush_matching(false);
    }
}

void Router::batch_flush_matching(bool all) const {
    const uint64_t now = clock->now_ms();
    const uint64_t delay = static_cast<uint64_t>(config::runtime_batch_max_delay_ms());
    std::vector<RouterSideId> due;
    {
        auto st = state.lock();
        for (const auto& [side, pending] : st->batch_tx) {
            if (all || delay == 0 || sat_sub_u64(now, pending.first_ms) >= delay) {
                due.push_back(side);
            }
        }
    }
    for (RouterSideId side : due) {
        // A side busy in another context keeps its batch for the next pass.
        auto admission = admit_side_tx(side);
        if (admission.is_ok()) {
            const RouterTxHandlerFn handler = admission.value().handler;
            (void)batch_flush_side(admission.value(), handler);
        }
    }
}

/// Send every side's pending delta batch now, whatever its age. Batches a
/// side callback refuses stay pending.
void Router::flush_side_batches() const {
    if (batch_pending.load(std::memory_order_relaxed)) {
        batch_flush_matching(true);
    }
}

/// Frames waiting in `side`'s delta batch.
size_t Router::side_batch_pending(RouterSideId side) const {
    auto st = state.lock();
    auto it = st->batch_tx.find(side);
    return it == st->batch_tx.end() ? 0 : it->second.writer.count();
}

/// Milliseconds until the next pending batch is due (0 when one is due now),
/// or `None` when no batch waits.
std::optional<uint64_t> Router::next_batch_deadline_ms() const {
    if (!batch_pending.load(std::memory_order_relaxed)) {
        return std::nullopt;
    }
    const uint64_t now = clock->now_ms();
    const uint64_t delay = static_cast<uint64_t>(config::runtime_batch_max_delay_ms());
    auto st = state.lock();
    std::optional<uint64_t> best;
    for (const auto& [side, pending] : st->batch_tx) {
        (void)side;
        const uint64_t wait = sat_sub_u64(sat_add_u64(pending.first_ms, delay), now);
        best = best ? std::min(*best, wait) : wait;
    }
    return best;
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_BATCH_DELTA
