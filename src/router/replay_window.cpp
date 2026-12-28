// Port of src/router/replay_window.rs: per-source anti-replay windows over
// every application frame.
//
// Every application frame, best-effort or reliable, carries its originating
// router's `ReliableOrigin`: a boot epoch and a sequence number from one
// counter per router. A receiver keeps, per source address, the highest
// sequence it has accepted and a bitmap of the `RX_REPLAY_WINDOW` sequences
// at and below it (as in IPsec/DTLS anti-replay). A copy whose bit is set is
// a duplicate; a frame below the window floor, or from the source's previous
// epoch, is stale and dropped without a receipt. A new epoch means the source
// restarted: its window starts again. A source that restarts with its
// previous epoch is recognised by time (see `ReplayTable::check_inner`).
#include "router.hpp"

#include <cstdint>
#if SEDSNET_FEATURE_STD
#include <chrono>
#include <random>
#endif

namespace sedsnet::router {

std::optional<RemoteOrigin> RemoteOrigin::of_frame(const wire_format::RoutingFrameInfo& info) {
    std::optional<wire_format::ReliableOrigin> origin = info.origin({});
    if (!origin) return std::nullopt;
    RemoteOrigin out;
    out.origin = *origin;
    out.source = info.envelope.source_address;
    out.timestamp_ms = info.envelope.timestamp_ms;
    return out;
}

// A sequence's 64-frame block; blocks wrap with the sequence (65536 is a
// multiple of 64).
uint16_t block(uint16_t seq) { return static_cast<uint16_t>(seq >> 6); }

ReplayPeer ReplayPeer::start(uint32_t source, wire_format::ReliableOrigin origin, uint64_t ts, uint16_t prev_epoch,
                             uint64_t now_ms) {
    ReplayPeer peer;
    peer.source = source;
    peer.epoch = origin.epoch;
    peer.prev_epoch = prev_epoch;
    peer.hwm = origin.seq;
    peer.last_ms = now_ms;
    peer.max_ts = ts;
    peer.old_run_ts = 0;
    peer.bits.fill(0);
    peer.mark(origin.seq);
    return peer;
}

std::pair<size_t, uint64_t> ReplayPeer::slot(uint16_t seq) {
    return {static_cast<size_t>(block(seq)) % WORDS, uint64_t{1} << (seq % 64)};
}

void ReplayPeer::mark(uint16_t seq) {
    auto [word, bit] = slot(seq);
    bits[word] |= bit;
}

ReplayVerdict ReplayPeer::check(uint16_t seq) {
    // Serial-number arithmetic (RFC 1982): sequences wrap at 2^16 (0 is never
    // sent, which only shortens one step of the wrap).
    if (static_cast<int16_t>(static_cast<uint16_t>(seq - hwm)) > 0) {
        // Clear the blocks the window moves into (at most all of them).
        size_t entered = static_cast<size_t>(static_cast<uint16_t>(block(seq) - block(hwm)) & 0x3FF);
        uint16_t b = block(hwm);
        size_t n = entered < WORDS ? entered : WORDS;
        for (size_t i = 0; i < n; ++i) {
            b = static_cast<uint16_t>(b + 1);
            bits[static_cast<size_t>(b & 0x3FF) % WORDS] = 0;
        }
        hwm = seq;
        mark(seq);
        return ReplayVerdict::New;
    }
    size_t behind = static_cast<size_t>(static_cast<uint16_t>(block(hwm) - block(seq)) & 0x3FF);
    if (behind >= WORDS) return ReplayVerdict::Stale;
    auto [word, bit] = slot(seq);
    if ((bits[word] & bit) != 0) return ReplayVerdict::Duplicate;
    bits[word] |= bit;
    return ReplayVerdict::New;
}

void ReplayPeer::forget(uint16_t seq) {
    size_t behind = static_cast<size_t>(static_cast<uint16_t>(block(hwm) - block(seq)) & 0x3FF);
    if (static_cast<int16_t>(static_cast<uint16_t>(seq - hwm)) <= 0 && behind < WORDS) {
        auto [word, bit] = slot(seq);
        bits[word] &= ~bit;
    }
}

ReplayVerdict ReplayTable::check(RemoteOrigin remote, uint64_t now_ms) {
    ReplayVerdict verdict = check_inner(remote, now_ms);
    switch (verdict) {
        case ReplayVerdict::New:
            break;
        case ReplayVerdict::Duplicate:
            stats.duplicates += 1;
            break;
        case ReplayVerdict::Stale:
            stats.stale += 1;
            break;
        case ReplayVerdict::Deferred:
            stats.deferred += 1;
            break;
    }
    return verdict;
}

ReplayVerdict ReplayTable::check_inner(RemoteOrigin remote, uint64_t now_ms) {
    const uint32_t source = remote.source;
    const wire_format::ReliableOrigin origin = remote.origin;
    const uint64_t ts = remote.timestamp_ms;
    for (ReplayPeer& peer : peers) {
        if (peer.source != source) continue;
        peer.last_ms = now_ms;
        if (origin.epoch == peer.epoch) {
            if (peer.old_run_ts != 0 && ts <= peer.old_run_ts) return ReplayVerdict::Stale;
            ReplayVerdict verdict = peer.check(origin.seq);
            if (verdict == ReplayVerdict::New) {
                peer.max_ts = peer.max_ts > ts ? peer.max_ts : ts;
                return verdict;
            }
            if (ts <= peer.max_ts) return verdict;
            // Newer than anything accepted from the source, so not a copy: it
            // restarted with the same epoch.
            uint64_t old_run_ts = peer.max_ts;
            peer = ReplayPeer::start(source, origin, ts, peer.prev_epoch, now_ms);
            peer.old_run_ts = old_run_ts;
            stats.restarts += 1;
            stats.epoch_reuses += 1;
            return ReplayVerdict::New;
        }
        if (origin.epoch == peer.prev_epoch) return ReplayVerdict::Stale;
        // The source restarted (a new boot epoch).
        peer = ReplayPeer::start(source, origin, ts, peer.epoch, now_ms);
        stats.restarts += 1;
        return ReplayVerdict::New;
    }
    ReplayPeer fresh = ReplayPeer::start(source, origin, ts, 0, now_ms);
    if (peers.size() < config::RX_REPLAY_PEERS) {
        // Exact growth: each window is a few hundred bytes on embedded.
        peers.reserve(peers.size() + 1);
        peers.push_back(fresh);
        stats.sources = peers.size();
        return ReplayVerdict::New;
    }
    // Forget the longest-idle source, but only one idle long enough that no
    // copy of its frames can still arrive (`min_by_key`: first minimum).
    const uint64_t idle = config::RX_REPLAY_IDLE_MS;
    ReplayPeer* slot = nullptr;
    for (ReplayPeer& p : peers) {
        if (sat_sub_u64(now_ms, p.last_ms) < idle) continue;
        if (slot == nullptr || p.last_ms < slot->last_ms) slot = &p;
    }
    if (slot != nullptr) {
        *slot = fresh;
        stats.forgotten += 1;
        return ReplayVerdict::New;
    }
    return ReplayVerdict::Deferred;
}

void ReplayTable::forget(uint32_t source, wire_format::ReliableOrigin origin) {
    for (ReplayPeer& peer : peers) {
        if (peer.source == source && peer.epoch == origin.epoch) {
            peer.forget(origin.seq);
            return;
        }
    }
}

void set_boot_entropy(uint32_t entropy) {
    uint32_t folded = (entropy ^ (entropy >> 16)) & 0xFFFF;
    // A fixed epoch (`set_boot_epoch`) is kept as given.
    uint32_t seed = BOOT_ENTROPY.load(std::memory_order_relaxed);
    while ((seed & BOOT_EPOCH_FIXED) == 0) {
        if (BOOT_ENTROPY.compare_exchange_weak(seed, seed ^ folded, std::memory_order_relaxed,
                                               std::memory_order_relaxed)) {
            break;
        }
    }
}

void set_boot_epoch(uint16_t epoch) {
    // 0 also forgets entropy given before; give it again after if wanted.
    uint32_t seed = epoch == 0 ? 0 : (BOOT_EPOCH_FIXED | static_cast<uint32_t>(epoch));
    BOOT_ENTROPY.store(seed, std::memory_order_relaxed);
}

namespace {

uint64_t boot_mix(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

}  // namespace

uint16_t boot_epoch(uint64_t now_ms, uint64_t instance_seq) {
    uint32_t entropy = BOOT_ENTROPY.load(std::memory_order_relaxed);
    if ((entropy & BOOT_EPOCH_FIXED) != 0) return static_cast<uint16_t>(entropy);
    volatile uint8_t local = 0;
    uint64_t seed = static_cast<uint64_t>(entropy) ^ boot_mix(now_ms ^ (instance_seq << 40)) ^
                    boot_mix(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&local)));
#if SEDSNET_FEATURE_STD
    // Upstream hashes the seed and the wall clock with a randomly seeded
    // `RandomState` hasher; any process-random 64-bit value serves the same
    // purpose (the epoch is only required to differ between boots).
    {
        std::random_device rd;
        uint64_t r = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
        auto t = std::chrono::system_clock::now().time_since_epoch();
        uint64_t nanos = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t).count());
        seed ^= boot_mix(r ^ boot_mix(seed ^ nanos));
    }
#endif
    uint16_t epoch = static_cast<uint16_t>(boot_mix(seed) >> 48);
    return epoch == 0 ? 1 : epoch;
}

}  // namespace sedsnet::router
