// Port of src/router/fec_side.rs: per-side packet-level FEC (see fec.hpp):
// repair frames after each block a side sends, and recovery of lost frames
// from received repairs.
//
// FEC is hop by hop. Each side protects the frames it sends with its own
// `RouterSideOptions::fec` parameters; a receiver rebuilds lost frames before
// side decoding, so a relay forwards the rebuilt frame (re-protected with the
// egress side's own parameters) and never forwards a repair.
//
// Sending: the TX hook adds each frame a packed side hands to its callback to
// the side's open block and sends the block's repairs once it is full;
// `periodic()` closes blocks past `flush_ms`. Hop-reliable retransmissions are
// not protected (see `fec_replay_guard`). On a compact-bundle side the writer
// calls `Router::fec_protect_frame` per written frame and
// `Router::fec_flush_side` at the end of its turn.
//
// Receiving needs no configuration: a side keeps recent frames once its peer
// sent a repair or advertised `LINK_CAPABILITY_FEC`.
#include "router.hpp"

#include <type_traits>

namespace sedsnet::router {

// Without the `fec` feature the sending hooks are no-ops.
#if !SEDSNET_FEATURE_FEC
void Router::fec_flush_due() const {}

FecReplayGuard Router::fec_replay_guard(RouterSideId) const { return FecReplayGuard{}; }

/// The link capabilities `side` advertises in discovery.
discovery::LinkCapabilities Router::side_link_capabilities(const RouterSideOptions& opts) const {
    return opts.link_capabilities();
}
#endif

// Without any FEC feature every hook is a no-op: no code, no state.
#if !SEDSNET_FEC_RX
void Router::fec_side_added(RouterInner&, RouterSideId) const {}
void Router::fec_side_removed(RouterInner&, RouterSideId) const {}
void Router::fec_note_peer_capabilities(RouterInner&, RouterSideId, uint32_t) const {}
#endif

#if SEDSNET_FEC_RX
uint32_t side_bit(RouterSideId side) { return uint32_t{1} << std::min<RouterSideId>(side, 31); }

/// Smallest receive window a side asks for (its own `fec.window`).
uint8_t rx_window(const RouterSideOptions& opts) {
#if SEDSNET_FEATURE_FEC
    return opts.fec.window;
#else
    (void)opts;
    return 0;
#endif
}

namespace {
/// `st.fec.entry(side).or_default()`.
FecSideState& fec_entry(RouterInner& st, RouterSideId side) {
    auto& slot = st.fec[side];
    if (!slot) slot = std::make_unique<FecSideState>();
    return *slot;
}

/// `st.fec.get(&side).is_some_and(|s| s.dec.is_some())`.
bool fec_receives(const RouterInner& st, RouterSideId side) {
    auto it = st.fec.find(side);
    return it != st.fec.end() && it->second->dec.has_value();
}
}  // namespace
#endif

#if SEDSNET_FEATURE_FEC
FecReplayGuard::~FecReplayGuard() {
    if (router == nullptr) return;
    auto st = router->state.lock();
    auto it = st->fec.find(side);
    if (it != st->fec.end()) {
        it->second->replaying = false;
    }
}

FecTx FecTx::of(const RouterSideOptions& opts) {
    FecTx tx;
    tx.params = opts.fec.resolve(opts.max_frame_bytes, opts.compact_bundle);
    tx.auto_ = opts.fec.is_auto() && !opts.compact_bundle;
    tx.max_frame = opts.max_frame_bytes;
    return tx;
}

bool FecTx::sends() const { return params.sends_repairs() && params.validate(); }

/// Whether discovery ever heard a peer on `side` that decodes repairs: an
/// AUTO side without one skips the per-frame hook entirely.
bool auto_peer_heard(const DiscoveryRoutes& routes, RouterSideId side) {
    const DiscoverySideState* route = routes.find(side);
    if (route == nullptr) return false;
    for (const auto& [name, peer] : route->announcers) {
        (void)name;
        if (peer->link_capabilities && (peer->link_capabilities->flags & discovery::LINK_CAPABILITY_FEC_DECODE) != 0) {
            return true;
        }
    }
    return false;
}

/// Whether an AUTO side may send: discovery shows exactly one live hop-local
/// peer on it (a shared bus cannot tell interleaved producers' blocks apart)
/// and that peer decodes repairs.
bool auto_peer_decodes(const DiscoveryRoutes& routes, RouterSideId side, uint64_t now) {
    const DiscoverySideState* route = routes.find(side);
    if (route == nullptr) return false;
    const DiscoverySenderState* first = nullptr;
    for (const auto& [name, peer] : route->announcers) {
        (void)name;
        if (!peer->has_live_hop_local_evidence(now)) continue;
        if (first != nullptr) return false;
        first = peer.get();
    }
    return first != nullptr && first->link_capabilities &&
           (first->link_capabilities->flags & discovery::LINK_CAPABILITY_FEC_DECODE) != 0;
}
#endif

#if SEDSNET_FEC_RX
fec::FecDecoder& FecSideState::decoder(uint8_t window) {
    if (!dec) dec.emplace(window);
    return *dec;
}

#if SEDSNET_FEATURE_FEC
/// Add `frame` to the open block; repairs of a full or overdue block go to
/// `out`. `peer_ready`: whether an AUTO side may send now.
void FecSideState::protect(FecTx tx, DynFnMut<bool()> peer_ready, std::span<const uint8_t> frame, uint64_t now,
                           Repairs& out) {
    const fec::FecParams params = tx.params;
    auto max = [](std::optional<uint16_t> a, std::optional<uint16_t> b) -> std::optional<uint16_t> {
        if (a && b) return std::max(*a, *b);
        return a ? a : b;
    };
    const fec::FecDecoder* d = dec ? &*dec : nullptr;
    std::optional<uint16_t> measured = d ? d->loss_permille() : std::nullopt;
    // AUTO also takes the short-term estimate: loss that appears while
    // repairs are off is seen within a few probes.
    if (tx.auto_) {
        measured = max(measured, d ? d->recent_loss_permille() : std::nullopt);
    }
    const std::optional<uint16_t> loss = loss_hint ? loss_hint : measured;
    if (!enc) {
        enc.emplace(params);
        if (tx.auto_) {
            // AUTO starts with repairs off until loss is measured.
            enc->set_active_repairs(0);
        }
    }
    fec::FecEncoder& e = *enc;
    auto emit = [&](fec::FecEncoder& encoder) {
        (void)encoder.emit_repairs_split(tx.max_frame, [&](std::span<const uint8_t> b) -> Result<void> {
            out.emplace_back(b.begin(), b.end());
            return Ok();
        });
    };
    if (e.due(now)) {
        emit(e);
    }
    if (e.pending() == 0) {
        if (params.adaptive && !(tx.auto_ && !loss.has_value())) {
            e.set_active_repairs(fec::adapt_repairs(params.r, e.active_repairs(), loss));
        }
        if (tx.auto_) {
            const bool sends = e.active_repairs() > 0 || e.probe_due(now);
            e.set_muted(sends && !peer_ready());
        }
    }
    if (e.protect(frame, now)) {
        emit(e);
    }
}

void FecSideState::flush(uint64_t now, bool force, size_t max_frame, Repairs& out) {
    if (enc && (force || enc->due(now))) {
        (void)enc->emit_repairs_split(max_frame, [&](std::span<const uint8_t> b) -> Result<void> {
            out.emplace_back(b.begin(), b.end());
            return Ok();
        });
    }
}
#endif

fec::FecStats FecSideState::stats() const {
    const fec::FecStats rx = dec ? dec->stats() : fec::FecStats{};
#if SEDSNET_FEATURE_FEC
    fec::FecStats out = enc ? enc->stats() : fec::FecStats{};
    out.repair_frames_received = rx.repair_frames_received;
    out.recovered_frames = rx.recovered_frames;
    out.unrecoverable_blocks = rx.unrecoverable_blocks;
    out.loss_permille = loss_hint.value_or(rx.loss_permille);
    return out;
#else
    return rx;
#endif
}

void Router::fec_refresh_flags(const RouterInner& st, RouterSideId side) const {
    const size_t side_count = st.sides.get().size();
    auto high = [&](auto&& pred) {
        for (RouterSideId id = 31; id < side_count; ++id) {
            if (pred(id)) return true;
        }
        return false;
    };
    auto receives = [&](RouterSideId id) { return fec_receives(st, id); };
    const uint32_t bit = side_bit(side);
    auto set = [&](std::atomic<uint32_t>& flags, bool on) {
        if (on) {
            flags.fetch_or(bit, std::memory_order_relaxed);
        } else {
            flags.fetch_and(~bit, std::memory_order_relaxed);
        }
    };
#if SEDSNET_FEATURE_FEC
    {
        const bool off = fec_flags.tx_off.load(std::memory_order_relaxed);
        auto sends = [&](RouterSideId id) {
            if (off) return false;
            const auto& sides = st.sides.get();
            if (id >= sides.size() || !sides[id].has_value()) return false;
            const FecTx tx = FecTx::of(sides[id]->opts);
            return tx.sends() && (!tx.auto_ || auto_peer_heard(st.discovery_routes, id));
        };
        set(fec_flags.tx, side >= 31 ? high(sends) : sends(side));
    }
#endif
    set(fec_flags.rx, side >= 31 ? high(receives) : receives(side));
}

/// A side was registered (its id may be reused): fresh FEC state.
void Router::fec_side_added(RouterInner& st, RouterSideId side) const {
    st.fec.erase(side);
    fec_refresh_flags(st, side);
}

/// A side was removed: drop its FEC state.
void Router::fec_side_removed(RouterInner& st, RouterSideId side) const {
    st.fec.erase(side);
    fec_refresh_flags(st, side);
}

/// Discovery heard a peer on `side`: arm the receiver before the first
/// repair when the peer sends repairs.
void Router::fec_note_peer_capabilities(RouterInner& st, RouterSideId side, uint32_t flags) const {
    if ((flags & discovery::LINK_CAPABILITY_FEC) != 0) {
        fec_arm_rx(st, side);
    }
    // An AUTO side starts calling the TX hook once a decoding peer shows.
#if SEDSNET_FEATURE_FEC
    if ((flags & discovery::LINK_CAPABILITY_FEC_DECODE) != 0) {
        fec_refresh_flags(st, side);
    }
#endif
}

void Router::fec_arm_rx(RouterInner& st, RouterSideId side) const {
    if (fec_receives(st, side)) {
        return;
    }
    auto side_found = side_ref(st, side);
    if (side_found.is_err()) {
        return;
    }
    const uint8_t window = rx_window(side_found.value()->opts);
    fec_entry(st, side).decoder(window);
    fec_refresh_flags(st, side);
}

/// An item the ISR entry queued raw, now dequeued in task context: sides
/// whose peer sends repairs record the frame, and a repair is consumed.
/// Returns `true` when the item was a repair.
bool Router::fec_isr_rx(const RouterRxItem& item) const {
    if (item.src.has_value()) {
        if (const SharedBytes* bytes = item.data.as_packed()) {
            return fec_rx(*item.src, std::span<const uint8_t>(*bytes), true);
        }
    }
    return false;
}

/// Received side bytes before decoding. Returns `true` when `bytes` was a
/// repair (consumed); rebuilt frames re-enter RX first (`queued` picks the
/// queued RX path).
bool Router::fec_rx(RouterSideId side, std::span<const uint8_t> bytes, bool queued) const {
    if (!fec::is_repair(bytes) && (fec_flags.rx.load(std::memory_order_relaxed) & side_bit(side)) == 0) {
        return false;
    }
    return fec_rx_slow(side, bytes, queued);
}

bool Router::fec_rx_slow(RouterSideId side, std::span<const uint8_t> bytes, bool queued) const {
    const bool repair = fec::is_repair(bytes);
    Repairs recovered;
    {
        auto st = state.lock();
        auto side_found = side_ref(*st, side);
        if (side_found.is_err()) {
            return repair;
        }
        const uint8_t window = rx_window(side_found.value()->opts);
        if (repair) {
            const bool armed = fec_receives(*st, side);
            fec_entry(*st, side).decoder(window).accept_repair(
                bytes, [&](std::span<const uint8_t> f) { recovered.emplace_back(f.begin(), f.end()); });
            if (!armed) {
                fec_refresh_flags(*st, side);
            }
        } else {
            auto it = st->fec.find(side);
            if (it != st->fec.end() && it->second->dec) {
                it->second->dec->accept_source(bytes);
            }
        }
    }
    for (const auto& frame : recovered) {
        if (queued) {
            (void)rx_packed_queue_from_side_frame(frame, side, false);
        } else {
            (void)rx_packed_from_side_frame(frame, side, false);
        }
    }
    return repair;
}

template <class T>
Result<T> Router::fec_side_locked(RouterSideId side, DynFnMut<T(RouterInner&, const RouterSideOptions&)> f) const {
    auto st = state.lock();
    const auto& sides = st->sides.get();
    if (side >= sides.size() || !sides[side].has_value()) {
        return Err(TelemetryError::BadArg());
    }
    const RouterSideOptions opts = sides[side]->opts;
    if constexpr (std::is_void_v<T>) {
        f(*st, opts);
        return Ok();
    } else {
        return f(*st, opts);
    }
}

/// FEC counters of `side`: repairs sent and received, frames rebuilt and the
/// measured loss of the peer's frames.
Result<fec::FecStats> Router::fec_side_stats(RouterSideId side) const {
    return fec_side_locked<fec::FecStats>(side, [&](RouterInner& st, const RouterSideOptions& opts) {
#if SEDSNET_FEATURE_FEC
        const FecTx tx = FecTx::of(opts);
        const uint8_t idle_repairs = (tx.auto_ || !tx.sends()) ? 0 : tx.params.r;
#else
        (void)opts;
        const uint8_t idle_repairs = 0;
#endif
        auto it = st.fec.find(side);
        if (it == st.fec.end()) {
            fec::FecStats stats{};
            stats.active_repairs = idle_repairs;
            return stats;
        }
        fec::FecStats stats = it->second->stats();
#if SEDSNET_FEATURE_FEC
        if (!it->second->enc) {
            stats.active_repairs = idle_repairs;
        }
#endif
        return stats;
    });
}
#endif  // SEDSNET_FEC_RX

#if SEDSNET_FEATURE_FEC
/// The link capabilities `side` advertises in discovery: without the
/// router-wide switch (`set_fec_enabled`) no side claims to send repairs.
discovery::LinkCapabilities Router::side_link_capabilities(const RouterSideOptions& opts) const {
    discovery::LinkCapabilities caps = opts.link_capabilities();
    if (fec_flags.tx_off.load(std::memory_order_relaxed)) {
        caps.flags &= ~discovery::LINK_CAPABILITY_FEC;
    }
    return caps;
}

/// Mark the hop-reliable replay about to be sent on `side`: its frames are
/// not protected (retransmissions are not protected, see upstream).
std::optional<FecReplayGuard> Router::fec_replay_guard(RouterSideId side) const {
    if ((fec_flags.tx.load(std::memory_order_relaxed) & side_bit(side)) == 0) {
        return std::nullopt;
    }
    return fec_replay_mark(side);
}

std::optional<FecReplayGuard> Router::fec_replay_mark(RouterSideId side) const {
    {
        auto st = state.lock();
        fec_entry(*st, side).replaying = true;
    }
    return std::optional<FecReplayGuard>(std::in_place, this, side);
}

/// A frame left on `side`: add it to the side's open block and send the
/// block's repairs once it is full.
void Router::fec_after_tx(RouterSideId side, const RouterTxHandlerFn& handler, std::span<const uint8_t> bytes,
                          uint8_t priority) const {
    if ((fec_flags.tx.load(std::memory_order_relaxed) & side_bit(side)) != 0) {
        fec_after_tx_slow(side, handler, bytes, priority);
    }
}

/// Protect `frame` on `side` with the side's parameters (router lock held;
/// `skip_replay`: not while a hop-reliable replay is being sent); repairs go
/// to `out`.
void Router::fec_protect_locked(RouterInner& st, RouterSideId side, FecTx tx, std::span<const uint8_t> frame,
                                uint64_t now, bool skip_replay, Repairs& out) const {
    FecSideState& fstate = fec_entry(st, side);
    if (skip_replay && fstate.replaying) {
        return;
    }
    const DiscoveryRoutes& discovery_routes = st.discovery_routes;
    auto peer_ready = [&]() { return auto_peer_decodes(discovery_routes, side, now); };
    fstate.protect(tx, peer_ready, frame, now, out);
    // Mark (or clear, below bit 31) the side's wait for `periodic`.
    const bool waits = fstate.enc.has_value() && fstate.enc->awaits_flush();
    const uint32_t bit = side_bit(side);
    if (waits) {
        fec_flags.flush.fetch_or(bit, std::memory_order_relaxed);
    } else if (side < 31) {
        fec_flags.flush.fetch_and(~bit, std::memory_order_relaxed);
    }
}

void Router::fec_after_tx_slow(RouterSideId side, const RouterTxHandlerFn& handler, std::span<const uint8_t> bytes,
                               uint8_t priority) const {
    if (fec::is_repair(bytes)) {
        return;
    }
    const uint64_t now = clock->now_ms();
    Repairs repairs;
    {
        auto st = state.lock();
        auto side_found = side_ref(*st, side);
        if (side_found.is_err()) {
            return;
        }
        const RouterSideOptions& opts = side_found.value()->opts;
        // Bundle sides: the application's writer protects what it sends.
        const FecTx tx = FecTx::of(opts);
        if (!tx.sends() || opts.compact_bundle) {
            return;
        }
        fec_protect_locked(*st, side, tx, bytes, now, true, repairs);
    }
    for (const auto& repair : repairs) {
        if (fec_send_raw(handler, repair, priority).is_ok()) {
            fec_note_repair_sent(side, repair.size());
        }
    }
}

/// A repair left on `side`: it occupies the link like any frame, so the
/// multipath scheduler's model of the side's backlog includes it.
void Router::fec_note_repair_sent(RouterSideId side, size_t bytes) const {
    const uint64_t now = clock->now_ms();
    auto st = state.lock();
    record_side_tx_sample_locked(*st, side, bytes, now, now);
}

Result<void> Router::fec_send_raw(const RouterTxHandlerFn& handler, std::span<const uint8_t> bytes, uint8_t priority) {
    if (const auto* packed = handler.as_packed()) return (*packed)(bytes);
    if (const auto* prioritized = handler.as_packed_with_priority()) return (*prioritized)(bytes, priority);
    return Err(TelemetryError::BadArg());
}

/// Close blocks past their flush deadline (called from `periodic`).
void Router::fec_flush_due() const {
    if (fec_flags.flush.load(std::memory_order_relaxed) != 0) {
        fec_flush_due_slow();
    }
}

void Router::fec_flush_due_slow() const {
    const uint64_t now = clock->now_ms();
    struct Send {
        RouterSideId side;
        RouterTxHandlerFn handler;
        Repairs repairs;
    };
    std::vector<Send> sends;
    {
        auto guard = state.lock();
        RouterInner& st = *guard;
        uint32_t waiting = 0;
        const auto& sides = st.sides.get();
        for (auto& [side_id, fstate] : st.fec) {
            if (side_id >= sides.size() || !sides[side_id].has_value()) {
                continue;
            }
            const RouterSide& side = *sides[side_id];
            if (side.opts.compact_bundle) {
                continue;
            }
            Repairs repairs;
            fstate->flush(now, false, side.opts.max_frame_bytes, repairs);
            if (!repairs.empty()) {
                sends.push_back(Send{side_id, side.tx_handler, std::move(repairs)});
            }
            if (fstate->enc && fstate->enc->awaits_flush()) {
                waiting |= side_bit(side_id);
            }
        }
        fec_flags.flush.store(waiting, std::memory_order_relaxed);
    }
    for (const auto& send : sends) {
        for (const auto& repair : send.repairs) {
            if (fec_send_raw(send.handler, repair, 0).is_ok()) {
                fec_note_repair_sent(send.side, repair.size());
            }
        }
    }
}

/// Turn sending repairs on or off for every side of this router (the
/// router-wide off switch; on by default). Off drops every open block
/// without repairs; receiving is unaffected.
void Router::set_fec_enabled(bool enabled) const {
    auto st = state.lock();
    fec_flags.tx_off.store(!enabled, std::memory_order_relaxed);
    if (!enabled) {
        for (auto& [side, fstate] : st->fec) {
            (void)side;
            fstate->enc.reset();
        }
    }
    const size_t count = st->sides.get().size();
    for (RouterSideId side = 0; side < count; ++side) {
        fec_refresh_flags(*st, side);
    }
}

/// Whether this router sends repairs at all (`set_fec_enabled`).
bool Router::fec_enabled() const { return !fec_flags.tx_off.load(std::memory_order_relaxed); }

/// Set the FEC repairs `side` sends. The open block is dropped without
/// repairs; receiving is unaffected. `BadArg` for an unknown side or
/// parameters this build cannot send.
Result<void> Router::set_side_fec(RouterSideId side, fec::FecParams params) const {
    if (!params.validate()) {
        return Err(TelemetryError::BadArg());
    }
    auto st = state.lock();
    auto& sides = st->sides.get_mut();
    if (side >= sides.size() || !sides[side].has_value()) {
        return Err(TelemetryError::BadArg());
    }
    sides[side]->opts.fec = params;
    auto it = st->fec.find(side);
    if (it != st->fec.end()) {
        it->second->enc.reset();
    }
    fec_refresh_flags(*st, side);
    return Ok();
}

/// The FEC parameters `side` was given (`FecParams::AUTO` unless set).
Result<fec::FecParams> Router::side_fec(RouterSideId side) const {
    return fec_side_locked<fec::FecParams>(side, [](RouterInner&, const RouterSideOptions& opts) { return opts.fec; });
}

/// Give an adaptive side a loss measurement (per mille). It replaces the
/// receiver's estimate until cleared with `None`.
Result<void> Router::set_side_fec_loss_hint(RouterSideId side, std::optional<uint16_t> loss_permille) const {
    return fec_side_locked<void>(side, [&](RouterInner& st, const RouterSideOptions&) {
        fec_entry(st, side).loss_hint =
            loss_permille ? std::optional<uint16_t>(std::min<uint16_t>(*loss_permille, 1000)) : std::nullopt;
    });
}

/// Protect a frame the application wrote to `side` itself (a compact bundle,
/// or any frame that bypassed the side's TX callback) with the side's FEC
/// parameters. Repairs of a full or overdue block go to `emit`.
Result<void> Router::fec_protect_frame(RouterSideId side, std::span<const uint8_t> frame,
                                       DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const {
    const uint64_t now = clock->now_ms();
    const bool off = fec_flags.tx_off.load(std::memory_order_relaxed);
    SEDS_TRY_ASSIGN(const Repairs repairs,
                    fec_side_locked<Repairs>(side, [&](RouterInner& st, const RouterSideOptions& opts) {
                        Repairs out;
                        const FecTx tx = FecTx::of(opts);
                        if (!off && tx.sends() && !fec::is_repair(frame)) {
                            // An application write is never a hop-reliable replay.
                            fec_protect_locked(st, side, tx, frame, now, false, out);
                        }
                        return out;
                    }));
    for (const auto& r : repairs) {
        SEDS_TRY(emit(r));
    }
    return Ok();
}

/// Close `side`'s open block when it is past `flush_ms` (or always, with
/// `force`) and hand its repairs to `emit`.
Result<void> Router::fec_flush_side(RouterSideId side, bool force,
                                    DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const {
    const uint64_t now = clock->now_ms();
    SEDS_TRY_ASSIGN(const Repairs repairs,
                    fec_side_locked<Repairs>(side, [&](RouterInner& st, const RouterSideOptions& opts) {
                        Repairs out;
                        auto it = st.fec.find(side);
                        if (it != st.fec.end()) {
                            it->second->flush(now, force, opts.max_frame_bytes, out);
                        }
                        return out;
                    }));
    for (const auto& r : repairs) {
        SEDS_TRY(emit(r));
    }
    return Ok();
}
#endif  // SEDSNET_FEATURE_FEC

}  // namespace sedsnet::router
