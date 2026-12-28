// PARTIAL PORT: src/fec.rs — only `FecParams` (the per-side FEC parameters
// `routing_config::SideOptions` carries, with OFF / RADIO / AUTO, `make`,
// `with_adaptive`, `with_window`, `is_auto`, `sends_repairs`) and the
// `sedsnet_fec_rx` build cfg (SEDSNET_FEC_RX) are ported here, for
// routing_config. Still missing: every other item of fec.rs (repair frames,
// encoder/decoder, adaptation, `for_link` / `resolve` / `validate`, the
// FEC_* constants).
#pragma once

#include <cstdint>

/// Upstream build cfg `sedsnet_fec_rx`: the build decodes repairs (`fec`,
/// `fec-xor` or `fec-decode-xor`; `fec-xor` implies `fec`).
#if SEDSNET_FEATURE_FEC || SEDSNET_FEATURE_FEC_DECODE_XOR
#define SEDSNET_FEC_RX 1
#else
#define SEDSNET_FEC_RX 0
#endif

namespace sedsnet::fec {

/// `FecParams`: packet-level FEC a side sends (`k` frames per block, `r`
/// repair frames after each block). The default is `AUTO`.
struct FecParams {
    /// Source frames per block (1..=32); 0 with `r > 0` chooses it for the
    /// link (`AUTO`).
    uint8_t k = 0;
    /// Repair frames per block.
    uint8_t r = 1;
    /// Close a partly filled block after this long (ms); 0 = only when full.
    uint32_t flush_ms = 0;
    /// Smallest receive window (frames); 0 = automatic.
    uint8_t window = 0;
    /// Adapt the repairs sent to the measured loss.
    bool adaptive = true;

    /// No repairs: the explicit per-side off switch.
    static const FecParams OFF;
    /// The RFD900x radio default: k = 2, r = 1, flush after 400 ms, adaptive.
    static const FecParams RADIO;
    /// The default on every side: adaptive repairs chosen per link.
    static const FecParams AUTO;

    /// `new`: `r` repairs after every `k` frames; not adaptive.
    static constexpr FecParams make(uint8_t k, uint8_t r, uint32_t flush_ms) {
        return FecParams{k, r, flush_ms, 0, false};
    }
    /// `with_adaptive`.
    constexpr FecParams with_adaptive(bool on) const {
        FecParams p = *this;
        p.adaptive = on;
        return p;
    }
    /// `with_window`.
    constexpr FecParams with_window(uint8_t w) const {
        FecParams p = *this;
        p.window = w;
        return p;
    }
    /// `is_auto`.
    constexpr bool is_auto() const { return k == 0 && r > 0; }
    /// `sends_repairs`: `r > 0` (`AUTO` included).
    constexpr bool sends_repairs() const { return r > 0; }

    friend constexpr bool operator==(const FecParams&, const FecParams&) = default;
};

inline constexpr FecParams FecParams::OFF{0, 0, 0, 0, false};
inline constexpr FecParams FecParams::RADIO{2, 1, 400, 0, true};
inline constexpr FecParams FecParams::AUTO{0, 1, 0, 0, true};

}  // namespace sedsnet::fec
