// Port of the types of src/router/fec_side.rs: per-side packet FEC state and
// flags. `SEDSNET_FEC_RX` (fec.hpp) is upstream's `sedsnet_fec_rx` cfg: the
// build decodes repairs (`fec`, `fec-xor` or `fec-decode-xor`); sending stays
// `SEDSNET_FEATURE_FEC`. Bodies are in router/fec_side.cpp.
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "fec.hpp"
#include "router/common.hpp"

namespace sedsnet::router {

class DiscoveryRoutes;

#if !SEDSNET_FEATURE_FEC
/// Without the `fec` feature: nothing to clear (`FecReplayGuard`).
struct FecReplayGuard {};
#endif

#if SEDSNET_FEC_RX
/// Which sides send or receive repairs, one bit per side id below 31; bit 31
/// stands for every side id from 31 up (`FecSideFlags`).
struct FecSideFlags {
#if SEDSNET_FEATURE_FEC
    std::atomic<uint32_t> tx{0};
#endif
    std::atomic<uint32_t> rx{0};
#if SEDSNET_FEATURE_FEC
    /// The router-wide off switch (`Router::set_fec_enabled`).
    std::atomic<bool> tx_off{false};
    /// Sides with an open block whose repairs wait for its flush deadline.
    std::atomic<uint32_t> flush{0};
#endif
};

/// `side_bit`.
uint32_t side_bit(RouterSideId side);
/// `rx_window`.
uint8_t rx_window(const RouterSideOptions& opts);

/// Repairs collected under the router lock and sent after it is released
/// (`Repairs`).
using Repairs = std::vector<std::vector<uint8_t>>;
#endif

#if SEDSNET_FEATURE_FEC
/// How a side sends, from its options (`FecTx`).
struct FecTx {
    /// The parameters in use (`FecParams::resolve`).
    fec::FecParams params;
    /// `auto`: `FecParams::AUTO` on a side that is not a radio.
    bool auto_ = false;
    size_t max_frame = 0;

    // ---- router/fec_side.rs ----
    static FecTx of(const RouterSideOptions& opts);
    bool sends() const;
};

/// `auto_peer_heard`.
bool auto_peer_heard(const DiscoveryRoutes& routes, RouterSideId side);
/// `auto_peer_decodes`.
bool auto_peer_decodes(const DiscoveryRoutes& routes, RouterSideId side, uint64_t now);
#endif

#if SEDSNET_FEC_RX
/// `FecSideState`.
struct FecSideState {
#if SEDSNET_FEATURE_FEC
    std::optional<fec::FecEncoder> enc;
#endif
    std::optional<fec::FecDecoder> dec;
#if SEDSNET_FEATURE_FEC
    std::optional<uint16_t> loss_hint;
    bool replaying = false;
#endif

    // ---- router/fec_side.rs ----
    fec::FecDecoder& decoder(uint8_t window);
#if SEDSNET_FEATURE_FEC
    void protect(FecTx tx, DynFnMut<bool()> peer_ready, std::span<const uint8_t> frame, uint64_t now, Repairs& out);
    void flush(uint64_t now, bool force, size_t max_frame, Repairs& out);
#endif
    fec::FecStats stats() const;
};
#endif

#if SEDSNET_FEATURE_FEC
/// Clears the side's "hop-reliable replay in progress" mark when destroyed
/// (`FecReplayGuard<'a>`). Moving it disarms the source.
struct FecReplayGuard {
    const Router* router = nullptr;
    RouterSideId side = 0;

    FecReplayGuard(const Router* r, RouterSideId s) : router(r), side(s) {}
    FecReplayGuard(FecReplayGuard&& o) noexcept : router(std::exchange(o.router, nullptr)), side(o.side) {}
    FecReplayGuard(const FecReplayGuard&) = delete;
    FecReplayGuard& operator=(const FecReplayGuard&) = delete;
    FecReplayGuard& operator=(FecReplayGuard&&) = delete;
    /// `Drop` (router/fec_side.cpp).
    ~FecReplayGuard();
};
#endif

}  // namespace sedsnet::router
