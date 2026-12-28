// Port of src/router/timesync_v2.rs: interleaved (v2) time sync exchange
// bookkeeping, transport stamps and the network time-base epoch.
//
// The wire format is unchanged: see the v2 notes in timesync/protocol.hpp.
// Everything here is local bookkeeping keyed by the exchange words (seq, t1)
// and, for transmit-complete reports, by the transport frame's length and
// hash. The `impl Router` methods of the submodules are in
// router/timesync_v2/{epoch_status,exchange,follow,stamps}.cpp.
#include "router.hpp"

#if SEDSNET_FEATURE_TIMESYNC

namespace sedsnet::router {

// ---------------------------------------------------------------------------
// EpochState
// ---------------------------------------------------------------------------

EpochState::EpochState(std::shared_ptr<std::atomic<uint16_t>> shared_epoch)
    : epoch(shared_epoch->load(std::memory_order_acquire)), shared(std::move(shared_epoch)) {}

/// Epoch this node's requests carry: its own, or a newer one a follower
/// carried (so the leader learns of it through relays).
uint16_t EpochState::request_epoch() const { return std::max(epoch, subtree); }

/// Notes an epoch heard from the network (`true` when it is newer than every
/// epoch heard before).
bool EpochState::see(uint16_t heard, uint64_t now_ns) {
    if (heard > epoch && !newer_since_ns.has_value()) newer_since_ns = now_ns;
    const bool newer = heard > newest_seen;
    newest_seen = std::max(newest_seen, heard);
    return newer;
}

/// Milliseconds since this node first heard of an epoch newer than its own.
uint64_t EpochState::newer_since_ms(uint64_t now_ns) const {
    return newer_since_ns ? sat_sub_u64(now_ns, *newer_since_ns) / 1'000'000 : 0;
}

void EpochState::record(uint16_t to, int64_t delta_ns, timesync::TimeSyncStepReason reason, uint64_t now_ns) {
    const uint16_t from = epoch;
    if (to != from) {
        announce_burst = EPOCH_ANNOUNCE_BURST;
        const size_t head = links_head;
        links[head] = EpochLink{from, to, delta_ns};
        links_head = static_cast<uint8_t>((head + 1) % EPOCH_LINKS);
        epoch = to;
        followed = false;
        newest_seen = std::max(newest_seen, to);
        shared->store(to, std::memory_order_release);
        if (newest_seen <= to) newer_since_ns.reset();
    }
    steps = steps == UINT32_MAX ? UINT32_MAX : steps + 1;
    last_step = StepRecord{delta_ns, reason, from, to, now_ns};
}

/// Next epoch for a step of this node's own clock: newer than every epoch it
/// has seen, so no other time base can already carry the number.
uint16_t EpochState::next_epoch() const {
    const uint16_t top = std::max(std::max(epoch, newest_seen), subtree);
    const uint16_t next = top == UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(top + 1);
    return std::min(next, packet::MAX_TIME_EPOCH);
}

/// Translates a stamp taken in `epoch` into this node's current time base:
/// the sum of remembered step deltas from that epoch to now.
std::optional<int64_t> EpochState::translate(uint16_t from_epoch) const {
    uint16_t at = from_epoch;
    int64_t total = 0;
    for (size_t i = 0; i <= EPOCH_LINKS; ++i) {
        if (at == epoch) return total;
        const EpochLink* link = nullptr;
        for (const auto& l : links) {
            if (l.from == at && l.to != l.from && l.to > at) {
                link = &l;
                break;
            }
        }
        if (link == nullptr) return std::nullopt;
        total = ts_arith::sat_add_i64(total, link->delta_ns);
        at = link->to;
    }
    return std::nullopt;
}

std::optional<timesync::TimeSyncLastStep> EpochState::last_step_value(uint64_t now_ns) const {
    if (!last_step) return std::nullopt;
    const StepRecord& r = *last_step;
    return timesync::TimeSyncLastStep{
        r.delta_ns, r.reason, r.from_epoch, r.to_epoch, sat_sub_u64(now_ns, r.at_mono_ns) / 1'000'000,
    };
}

// ---------------------------------------------------------------------------
// HeardStamp
// ---------------------------------------------------------------------------

std::optional<std::pair<uint16_t, uint64_t>> HeardStamp::read(uint64_t now_mono_ms) const {
    auto heard = inner.lock();
    if (!heard->has_value()) return std::nullopt;
    const auto [e, ms, at] = **heard;
    return std::make_pair(e, sat_add_u64(ms, sat_sub_u64(now_mono_ms, at)));
}

void HeardStamp::note(uint16_t epoch, uint64_t ms, uint64_t now_mono_ms) const {
    if (ms < timesync::TIMESYNC_UTC_FLOOR_MS) return;
    auto heard = inner.lock();
    std::optional<std::pair<uint16_t, uint64_t>> current;
    if (heard->has_value()) {
        const auto [e, m, at] = **heard;
        current = std::make_pair(e, sat_add_u64(m, sat_sub_u64(now_mono_ms, at)));
    }
    if (!current || std::make_pair(epoch, ms) > *current) {
        *heard = std::make_tuple(epoch, ms, now_mono_ms);
    }
}

// ---------------------------------------------------------------------------
// Nonces
// ---------------------------------------------------------------------------

uint16_t next_timesync_nonce() {
    return static_cast<uint16_t>(TIMESYNC_NONCE.fetch_add(1, std::memory_order_relaxed) % 16'256 + 128);
}

// ---------------------------------------------------------------------------
// TimeSyncV2
// ---------------------------------------------------------------------------

/// Clears everything except configured link asymmetries.
void TimeSyncV2::reset() {
    const auto kept_asymmetry = asymmetry;
    const uint8_t kept_asymmetry_len = asymmetry_len;
    const auto kept_min_delay = min_delay;
    const uint8_t kept_min_delay_len = min_delay_len;
    const uint32_t kept_rejects = sub_minimum_rejects;
    *this = TimeSyncV2{};
    asymmetry = kept_asymmetry;
    asymmetry_len = kept_asymmetry_len;
    min_delay = kept_min_delay;
    min_delay_len = kept_min_delay_len;
    sub_minimum_rejects = kept_rejects;
}

/// Exchanges rejected for a round trip below the physical minimum.
uint32_t TimeSyncV2::sub_minimum_rejects_value() const { return sub_minimum_rejects; }

std::optional<std::pair<uint32_t, uint32_t>> TimeSyncV2::path_entry(std::optional<RouterSideId> side) const {
    if (!side) return std::nullopt;
    for (size_t i = 0; i < min_delay_len; ++i) {
        const auto& [s, min, stamp] = min_delay[i];
        if (s == *side) return std::make_pair(min, stamp);
    }
    return std::nullopt;
}

/// Mutable (min delay, stamp uncertainty) entry of a side, added when absent
/// (null when every slot is taken).
std::tuple<RouterSideId, uint32_t, uint32_t>* TimeSyncV2::path_entry_mut(RouterSideId side) {
    const size_t len = min_delay_len;
    for (size_t i = 0; i < len; ++i) {
        if (std::get<0>(min_delay[i]) == side) return &min_delay[i];
    }
    if (len >= ASYMMETRY_SIDES) return nullptr;
    min_delay[len] = std::make_tuple(side, uint32_t{0}, uint32_t{0});
    min_delay_len += 1;
    return &min_delay[len];
}

bool TimeSyncV2::has_samples_from(std::string_view sender) const {
    return !discipline.is_empty() && source.has_value() && *source == sender;
}

/// Receive instant of the frame being processed synchronously: the
/// transport's stamp when given, else `now`.
uint64_t TimeSyncV2::rx_instant(uint64_t now_mono_ns) const { return rx_override != 0 ? rx_override : now_mono_ns; }

bool TimeSyncV2::discipline_is_empty() const { return discipline.is_empty(); }

bool TimeSyncV2::is_locked() const { return locked; }

/// Error bound of the discipline at `now_mono_ns` (no pending slew).
std::optional<uint64_t> TimeSyncV2::bound_ns(uint64_t now_mono_ns) const {
    return discipline.error_bound_ns(now_mono_ns);
}

/// Round trip of the newest answered request, ms.
uint64_t TimeSyncV2::last_round_trip_ms_value() const { return last_round_trip_ms; }

/// Physical minimum round trip of one exchange (both one-way minima at their
/// frame sizes), ns; 0 when the side's minimum is not described.
uint64_t TimeSyncV2::min_round_trip_ns(std::optional<RouterSideId> side, const Exchange& ex) const {
    const auto entry = path_entry(side);
    if (!entry || entry->first == 0) return 0;
    const uint64_t fixed = entry->first;
    uint64_t byte_ns = 0;
    for (size_t i = 0; i < asymmetry_len; ++i) {
        const auto& [s, b, _] = asymmetry[i];
        if (side.has_value() && s == *side) {
            byte_ns = b;
            break;
        }
    }
    return 2 * fixed + byte_ns * (uint64_t{ex.request_len} + uint64_t{ex.response_len});
}

/// (response one-way delay - request one-way delay) / 2 for one exchange.
int64_t TimeSyncV2::asymmetry_ns(std::optional<RouterSideId> side, const Exchange& ex) const {
    if (!side) return 0;
    for (size_t i = 0; i < asymmetry_len; ++i) {
        const auto& [s, byte_ns, fixed] = asymmetry[i];
        if (s != *side) continue;
        const int64_t bytes = int64_t{ex.response_len} - int64_t{ex.request_len};
        const int64_t sized = (ex.request_len == 0 || ex.response_len == 0) ? 0 : bytes * int64_t{byte_ns} / 2;
        return sized + int64_t{fixed};
    }
    return 0;
}

void TimeSyncV2::push_tx_mark(TxMark mark) {
    size_t slot = TX_MARKS;
    for (size_t i = 0; i < TX_MARKS; ++i) {
        if (tx_marks[i].state == MarkState::Empty) {
            slot = i;
            break;
        }
    }
    if (slot == TX_MARKS) {
        slot = tx_head;
        tx_head = static_cast<uint8_t>((slot + 1) % TX_MARKS);
    }
    tx_marks[slot] = mark;
}

#if !SEDSNET_FEATURE_STD
std::optional<std::pair<uint64_t, uint16_t>> TimeSyncV2::take_rx(uint32_t, bool, uint64_t, uint64_t) {
    return std::nullopt;
}
#else
std::optional<std::pair<uint64_t, uint16_t>> TimeSyncV2::take_rx(uint32_t tag, bool response, uint64_t word0,
                                                                 uint64_t word1) {
    for (auto& m : rx_marks) {
        if (m.used && m.response == response && m.tag == tag && m.word0 == word0 && m.word1 == word1) {
            m.used = false;
            return std::make_pair(m.rx_ns, m.len);
        }
    }
    return std::nullopt;
}
#endif

const Served* TimeSyncV2::served_for(uint32_t tag) const {
    for (const auto& s : served) {
        if (s.used && s.tag == tag) return &s;
    }
    return nullptr;
}

void TimeSyncV2::note_served(uint32_t tag, uint8_t counter, uint64_t t3_net_us) {
    size_t slot = SERVED;
    for (size_t i = 0; i < SERVED; ++i) {
        if (served[i].used && served[i].tag == tag) {
            slot = i;
            break;
        }
    }
    if (slot == SERVED) {
        for (size_t i = 0; i < SERVED; ++i) {
            if (!served[i].used) {
                slot = i;
                break;
            }
        }
    }
    if (slot == SERVED) {
        slot = served_head;
        served_head = static_cast<uint8_t>((slot + 1) % SERVED);
    }
    served[slot] = Served{true, counter, tag, t3_net_us};
}

/// Forgets every exchange and transmit stamp: they were taken in a time base
/// that just changed (a step or a new epoch on either end).
void TimeSyncV2::clear_exchanges() {
    exchanges = {};
    served = {};
    tx_marks = {};
#if SEDSNET_FEATURE_STD
    rx_marks = {};
#endif
}

/// Restarts acquisition after this node's time base changed: the samples
/// describe the old base and lock must be proven again.
void TimeSyncV2::restart_acquisition() {
    discipline.restart_keep_frequency();
    clear_exchanges();
    locked = false;
    ever_locked = false;
}

void TimeSyncV2::push_exchange(Exchange exchange) {
    const size_t head = exchange_head;
    exchanges[head] = exchange;
    exchange_head = static_cast<uint8_t>((head + 1) % EXCHANGES);
}

// ---------------------------------------------------------------------------
// Free functions
// ---------------------------------------------------------------------------

uint32_t frame_hash(std::span<const uint8_t> bytes) {
    uint32_t hash = 0x811c'9dc5u;
    for (uint8_t b : bytes) hash = (hash ^ uint32_t{b}) * 0x0100'0193u;
    return hash;
}

std::optional<std::tuple<DataType, uint32_t, uint64_t, uint64_t>> exchange_words(const RouterItem& data) {
#if SEDSNET_FEATURE_STD
    std::optional<Packet> owned;
#endif
    const Packet* pkt = data.as_packet();
    if (pkt == nullptr) {
#if SEDSNET_FEATURE_STD
        // Hosts queue received frames as packed bytes; decode only time sync
        // frames. Embedded receive paths process synchronously and take the
        // receive instant from the override instead (no decode, less flash).
        const SharedBytes& bytes = *data.as_packed();
        auto peeked = shared_bytes::with_slice(
            bytes, [](std::span<const uint8_t> raw) { return wire_format::scheduling_type(raw); });
        if (peeked.is_err() || !peeked.value().has_value()) return std::nullopt;
        const DataType peek_ty = *peeked.value();
        if (!(peek_ty == DataType::TIME_SYNC_REQUEST || peek_ty == DataType::TIME_SYNC_RESPONSE)) return std::nullopt;
        auto decoded = shared_bytes::with_slice(bytes, [](std::span<const uint8_t> raw) {
            return wire_format::unpack_packet_with_role_unchecked(raw, false);
        });
        if (decoded.is_err() || decoded.value().is_err()) return std::nullopt;
        owned = std::move(decoded.value()).value();
        pkt = &*owned;
#else
        return std::nullopt;
#endif
    }
    const DataType ty = pkt->data_type();
    if (!(ty == DataType::TIME_SYNC_REQUEST || ty == DataType::TIME_SYNC_RESPONSE)) return std::nullopt;
    const auto payload = pkt->payload();
    if (payload.size() < 16) return std::nullopt;
    const uint64_t w0 = read_le<uint64_t>(payload.data());
    const uint64_t w1 = read_le<uint64_t>(payload.data() + 8);
    return std::make_tuple(ty, timesync::timesync_sender_tag(pkt->sender()), w0, w1);
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_TIMESYNC
