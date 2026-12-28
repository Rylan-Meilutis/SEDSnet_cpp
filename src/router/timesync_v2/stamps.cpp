// Port of src/router/timesync_v2/stamps.rs: receive/handoff stamps, TX stamp
// application and per-side time sync link settings.
#include "router.hpp"

#if SEDSNET_FEATURE_TIMESYNC

namespace sedsnet::router {

using timesync::TIMESYNC_SEQ_COUNTER_MASK;

#if !SEDSNET_FEATURE_STD
/// Records the receive instant of a time sync request/response at the
/// transport boundary (no-op without std: embedded receive paths process
/// synchronously and use the receive override).
void Router::timesync_note_rx(const RouterItem&, uint64_t) const {}
#else
/// Records the receive instant of a time sync request/response at the
/// transport boundary. Ordinary frames return after a type peek.
void Router::timesync_note_rx(const RouterItem& data, uint64_t rx_mono_ns) const {
    if (!timesync) return;
    const auto words = exchange_words(data);
    if (!words) return;
    const auto [ty, tag, word0, word1] = *words;
    size_t wire_len = 0;
    if (const SharedBytes* bytes = data.as_packed()) {
        wire_len = bytes->len();
    } else {
        wire_len = wire_format::packet_wire_size(*data.as_packet());
    }
    const uint16_t len = static_cast<uint16_t>(std::min<size_t>(wire_len, UINT16_MAX));
    auto st = timesync->lock();
    TimeSyncV2& v2 = st->v2;
    const uint64_t rx_ns = v2.rx_override != 0 ? v2.rx_override : rx_mono_ns;
    size_t slot = RX_MARKS;
    for (size_t i = 0; i < RX_MARKS; ++i) {
        if (!v2.rx_marks[i].used) {
            slot = i;
            break;
        }
    }
    if (slot == RX_MARKS) {
        slot = v2.rx_head;
        v2.rx_head = static_cast<uint8_t>((slot + 1) % RX_MARKS);
    }
    v2.rx_marks[slot] = RxMark{true, ty == DataType::TIME_SYNC_RESPONSE, tag, word0, word1, rx_ns, len};
}
#endif

/// Called when a time sync frame is handed to a side's transport. The handoff
/// instant is the transmit stamp unless the transport later reports the real
/// completion through `note_frame_sent`.
void Router::timesync_note_handoff(RouterSideId side, const RouterItem& data) const {
    if (!timesync) return;
    const auto words = exchange_words(data);
    if (!words) return;
    const auto [ty, tag_unused, word0, word1] = *words;
    (void)tag_unused;
    const bool response = ty == DataType::TIME_SYNC_RESPONSE;
    const uint64_t now_ns = monotonic_now_ns();
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    size_t idx = TX_MARKS;
    for (size_t i = 0; i < TX_MARKS; ++i) {
        const TxMark& m = st.v2.tx_marks[i];
        if (m.state == MarkState::Queued && m.response == response && m.word0 == word0 && m.word1 == word1) {
            idx = i;
            break;
        }
    }
    if (idx == TX_MARKS) return;
    st.v2.tx_marks[idx].state = MarkState::Handed;
    st.v2.tx_marks[idx].side = side;
    timesync_apply_tx_stamp_locked(st, idx, now_ns);
    timesync_tx_arm.store((side << 8) | (idx + 1), std::memory_order_release);
}

/// Keys the armed handoff to the exact transport frame bytes.
void Router::timesync_note_handed_frame(RouterSideId side, std::span<const uint8_t> bytes) const {
    const size_t arm = timesync_tx_arm.load(std::memory_order_acquire);
    if (arm == 0 || (arm >> 8) != side) return;
    if (!timesync) return;
    const size_t idx = (arm & 0xFF) - 1;
    const uint64_t now_ns = monotonic_now_ns();
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    if (idx < TX_MARKS && st.v2.tx_marks[idx].state == MarkState::Handed) {
        TxMark& mark = st.v2.tx_marks[idx];
        mark.len = static_cast<uint32_t>(bytes.size());
        mark.hash = frame_hash(bytes);
        timesync_apply_tx_stamp_locked(st, idx, now_ns);
    }
}

void Router::timesync_disarm() const { timesync_tx_arm.store(0, std::memory_order_release); }

void Router::timesync_apply_tx_stamp_locked(TimeSyncRuntime& st, size_t idx, uint64_t mono_ns) {
    const TxMark mark = st.v2.tx_marks[idx];
    if (mark.response) {
        const auto net_ns = st.disciplined_clock.read_unix_ns_at(mono_ns);
        if (!net_ns) return;
        const uint64_t t3_us = static_cast<uint64_t>(std::max<int64_t>(*net_ns, 0) / 1'000);
        st.v2.note_served(mark.requester_tag, static_cast<uint8_t>(mark.word0 & 0xFF), t3_us);
    } else {
        const uint32_t counter = static_cast<uint32_t>(mark.word0 & TIMESYNC_SEQ_COUNTER_MASK);
        for (Exchange& ex : st.v2.exchanges) {
            if (!(ex.used && ex.counter == counter && ex.cookie == mark.word1)) continue;
            if (!ex.answered || mono_ns <= ex.t4_ns) {
                ex.t1_ns = mono_ns;
                if (mark.len != 0) ex.request_len = static_cast<uint16_t>(std::min<uint32_t>(mark.len, UINT16_MAX));
            }
            break;
        }
    }
}

/// Reports that a transport finished sending `frame` (the exact bytes the
/// side callback was given) on `side` at router-monotonic `sent_mono_ns`.
/// Frames that are not time sync frames cost one lock and a length compare.
void Router::note_frame_sent(RouterSideId side, std::span<const uint8_t> frame, uint64_t sent_mono_ns) const {
    if (!timesync) return;
    auto guard = timesync->lock();
    TimeSyncRuntime& st = *guard;
    const uint32_t len = static_cast<uint32_t>(frame.size());
    bool any = false;
    for (const TxMark& m : st.v2.tx_marks) {
        if (m.state == MarkState::Handed && m.side == side && m.len == len) {
            any = true;
            break;
        }
    }
    if (!any) return;
    const uint32_t hash = frame_hash(frame);
    for (size_t idx = 0; idx < TX_MARKS; ++idx) {
        const TxMark& m = st.v2.tx_marks[idx];
        if (m.state == MarkState::Handed && m.side == side && m.len == len && m.hash == hash) {
            timesync_apply_tx_stamp_locked(st, idx, sent_mono_ns);
            st.v2.tx_marks[idx].state = MarkState::Empty;
            break;
        }
    }
}

/// Describes a side's physical minimum one-way delay between the transmit and
/// receive stamps, excluding the per-byte part given to
/// `set_side_timesync_path`. It must be a true lower bound.
void Router::set_side_timesync_min_delay(RouterSideId side, uint32_t min_one_way_ns) const {
    if (!timesync) return;
    auto st = timesync->lock();
    if (auto* entry = st->v2.path_entry_mut(side)) std::get<1>(*entry) = min_one_way_ns;
}

/// Describes how far each end's time sync stamp on a side may be from the
/// instant it stands for (UART/DMA/ISR latency, tick resolution), ns.
void Router::set_side_timesync_stamp_uncertainty(RouterSideId side, uint32_t stamp_ns) const {
    if (!timesync) return;
    auto st = timesync->lock();
    if (auto* entry = st->v2.path_entry_mut(side)) std::get<2>(*entry) = stamp_ns;
}

/// Describes a side's path for time sync exchanges so the requester can
/// remove the one-way delay difference between request and response frames:
/// `byte_ns` is the delay per frame byte between the transmit and receive
/// stamps, `fixed_asymmetry_ns` any constant (response - request) / 2
/// difference. Sides without a description are treated as symmetric.
void Router::set_side_timesync_path(RouterSideId side, uint32_t byte_ns, int32_t fixed_asymmetry_ns) const {
    if (!timesync) return;
    auto st = timesync->lock();
    TimeSyncV2& v2 = st->v2;
    const size_t len = v2.asymmetry_len;
    for (size_t i = 0; i < len; ++i) {
        if (std::get<0>(v2.asymmetry[i]) == side) {
            v2.asymmetry[i] = std::make_tuple(side, byte_ns, fixed_asymmetry_ns);
            return;
        }
    }
    if (len < ASYMMETRY_SIDES) {
        v2.asymmetry[len] = std::make_tuple(side, byte_ns, fixed_asymmetry_ns);
        v2.asymmetry_len += 1;
    }
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_TIMESYNC
