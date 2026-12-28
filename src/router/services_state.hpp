// Port of src/router/services_state.rs: managed types, local services and
// forwarded-receipt caches. Out-of-line bodies are in
// router/services_state.cpp.
//
// Included by router/state.hpp after the managed-variable cache types of
// state.rs (`ManagedVariableCacheEntry`, `NetworkVariableUpdateHandler`,
// `NetworkVariablePermissions`) that `LocalServicesState` holds.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "router/common.hpp"
#include "router/p2p_types.hpp"

namespace sedsnet::router {

/// The managed-variable type registry, published as a 32-bit membership
/// filter that `Router::is_managed_variable_type` reads without the core
/// lock (`ManagedTypes`). A clear bit proves the type is not managed; a set
/// bit falls back to the locked lookup. Every change republishes the filter.
class ManagedTypes {
public:
    // ---- router/services_state.rs ----
    /// `filter_bit`.
    static uint32_t filter_bit(uint32_t ty) { return uint32_t{1} << ((ty * 0x9E37'79B9u) >> 27); }
    /// `ManagedTypes::new`: clears and adopts the published filter.
    static ManagedTypes make(std::shared_ptr<std::atomic<uint32_t>> filter);

    /// `Clone`: a copy is a snapshot; it must never publish over the live
    /// filter, so it gets a fresh one.
    ManagedTypes(const ManagedTypes& other);
    ManagedTypes& operator=(const ManagedTypes& other);
    ManagedTypes(ManagedTypes&&) noexcept = default;
    ManagedTypes& operator=(ManagedTypes&&) noexcept = default;

    void publish() const;
    bool insert(uint32_t ty);
    bool remove(uint32_t ty);
    bool contains(uint32_t ty) const { return set_.count(ty) != 0; }
    size_t len() const { return set_.size(); }
    /// `iter`: the registered types in ascending order.
    const std::set<uint32_t>& iter() const { return set_; }
    /// `clear` (`#[cfg(test)]` upstream; always available here).
    void clear();
#if SEDSNET_FEATURE_STD
    std::set<uint32_t> snapshot() const { return set_; }
    void swap_set(std::set<uint32_t>& other);
#endif

private:
    ManagedTypes() = default;
    std::set<uint32_t> set_;
    std::shared_ptr<std::atomic<uint32_t>> filter_;
};

/// Application services, allocated only for participating router roles
/// (`LocalServicesState`, `#[derive(Clone)]`).
struct LocalServicesState {
#if SEDSNET_FEATURE_STD
    uint64_t managed_registration_epoch = 0;
    uint64_t managed_cache_epoch = 0;
    bool managed_registration_dirty = false;
#endif
    ManagedTypes managed_variable_types;
    std::map<uint32_t, NetworkVariablePermissions> managed_variable_permissions;
    std::map<uint32_t, Box<ManagedVariableCacheEntry>> managed_variable_latest;
    std::map<uint32_t, std::vector<NetworkVariableUpdateHandler>> network_variable_update_handlers;
    std::map<P2pPort, std::vector<P2pPortHandler>> p2p_port_handlers;
    std::map<P2pPort, std::vector<P2pStreamHandler>> p2p_stream_handlers;
    std::map<P2pStreamId, P2pStreamSession> p2p_stream_sessions;
    P2pStreamId next_p2p_stream_id = 0;

    explicit LocalServicesState(ManagedTypes types) : managed_variable_types(std::move(types)) {}

    /// `note_managed_registration`.
    void note_managed_registration() {
#if SEDSNET_FEATURE_STD
        managed_registration_epoch = sat_add_u64(managed_registration_epoch, 1);
#endif
    }
    /// `note_managed_cache`.
    void note_managed_cache() {
#if SEDSNET_FEATURE_STD
        managed_cache_epoch = sat_add_u64(managed_cache_epoch, 1);
#endif
    }
};

/// `ForwardedReceiptCache` (`#[derive(Default)]`).
struct ForwardedReceiptCache {
    std::map<uint64_t, std::set<uint64_t>> destinations;
    VecDeque<uint64_t> order;
    /// Receipt replays answered for a satisfied duplicate: (last ms, count).
    std::map<uint64_t, std::pair<uint64_t, uint8_t>> replays;
};

/// A relay answers a duplicate whose every owner already acknowledged at most
/// this many times per packet, once per reliable retransmit interval, with at
/// most `FORWARDED_RECEIPT_REPLAY_OWNERS` cached receipts each time.
inline constexpr uint8_t FORWARDED_RECEIPT_REPLAY_MAX = 4;
inline constexpr size_t FORWARDED_RECEIPT_REPLAY_OWNERS = 4;

}  // namespace sedsnet::router
