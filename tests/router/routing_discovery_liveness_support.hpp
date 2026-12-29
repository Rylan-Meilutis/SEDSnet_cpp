// Shared fixtures of the discovery liveness tests (upstream
// src/tests/discovery_liveness.rs and its two submodules).
#pragma once

#include "memory_admission.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test::liveness {
// File-local in every test that includes it (no cross-header ODR clashes).
namespace {

using router::QueuedDelivery;
using router::RouterInner;
using router::RouterItem;
using router::RouterTxItem;
using router::TxQueued;

/// Resets the memory admission probe when destroyed (`struct Reset`).
struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

inline std::unique_ptr<router::Clock> fixed(uint64_t ms) {
    return router::make_fn_clock([ms]() { return ms; });
}

inline Result<void> ok_packet(const Packet&) { return Ok(); }
inline Result<void> ok_frame(std::span<const uint8_t>) { return Ok(); }

/// `RouterItem::Packed(convert(Arc::<[u8]>::from(vec![0; len])))`.
inline RouterItem zero_packed(size_t len) {
    std::vector<uint8_t> zeros(len, 0);
    return RouterItem::from_packed(
        shared_bytes::convert<router::SharedBytes>(sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(zeros))));
}

/// A disposable untracked `ToSide` queue entry.
inline TxQueued disposable_to_side(RouterSideId side, RouterItem data, uint8_t priority) {
    TxQueued queued;
    queued.disposable = router::TX_DISPOSABLE;
    queued.item = RouterTxItem::ToSide{std::nullopt, side, std::move(data)};
    queued.ignore_local = true;
    queued.priority = priority;
    queued.delivery_state = QueuedDelivery::Untracked;
    queued.accepted_type = 0;
    queued.deferred_since_ms = 0;
    queued.retry_after_ms = 0;
    return queued;
}

/// The `AddressAdvertisement` literal of the liveness tests.
inline discovery::AddressAdvertisement address_ad(std::string_view name, uint32_t address, uint64_t owner,
                                                  std::vector<DataEndpoint> endpoints) {
    discovery::AddressAdvertisement ad;
    ad.hostname = std::string(name);
    ad.address = address;
    ad.requested_address = address;
    ad.mode = discovery::ADDRESS_MODE_REQUESTED;
    ad.state = discovery::ADDRESS_STATE_REQUEST;
    ad.birth_ms = 1;
    ad.owner_hash = owner;
    ad.reachable_endpoints = std::move(endpoints);
    ad.link_capabilities = RouterSideOptions{}.link_capabilities();
    return ad;
}

/// `st.discovery_routes[&side]` (panics upstream when absent).
inline const router::DiscoverySideState& route_of(const RouterInner& st, RouterSideId side) {
    return st.discovery_routes.get().at(side);
}

/// `route.announcers[name]`.
inline const router::DiscoverySenderState& announcer(const router::DiscoverySideState& route, std::string_view name) {
    auto it = route.announcers.find(name);
    if (it == route.announcers.end()) std::abort();
    return *it->second;
}

/// Every frame of a `SideTransportFrames` (`.collect::<Vec<_>>()`).
inline std::vector<std::vector<uint8_t>> collect_frames(side_transport::SideTransportFrames frames) {
    std::vector<std::vector<uint8_t>> out;
    while (auto frame = frames.next()) {
        const std::span<const uint8_t> bytes(*frame);
        out.emplace_back(bytes.begin(), bytes.end());
    }
    return out;
}

}  // namespace
}  // namespace sedsnet::routing_test::liveness
