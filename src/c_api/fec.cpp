// Port of src/c_api/fec.rs: packet FEC side parameters and counters, and the
// standalone codec for application writers (radio bundle writers). Module
// gate `sedsnet_fec_rx` (fec, fec-xor or fec-decode-xor); sending needs fec.
#include "../c_api.hpp"
#include "platform.hpp"

#include "../fec.hpp"

#if SEDSNET_FEC_RX

#include <algorithm>
#include <new>

using namespace sedsnet;
using namespace sedsnet::c_api;
using fec::FecDecoder;
using fec::FecParams;
using fec::FecStats;
#if SEDSNET_FEATURE_FEC
using fec::FecEncoder;
#endif

#if SEDSNET_FEATURE_FEC
/// Opaque standalone encoder.
struct SedsFecEncoder {
    FecEncoder inner;
};
#endif

/// Opaque standalone decoder.
struct SedsFecDecoder {
    FecDecoder inner;
};

namespace {

#if SEDSNET_FEATURE_FEC
/// `From<SedsFecParams> for FecParams`.
FecParams params_from_ffi(const SedsFecParams& p) {
    FecParams out;
    out.k = p.k;
    out.r = p.r;
    out.flush_ms = p.flush_ms;
    out.window = p.window;
    out.adaptive = p.adaptive;
    return out;
}
#endif

/// `From<FecParams> for SedsFecParams`.
SedsFecParams params_to_ffi(const FecParams& p) {
    SedsFecParams out{};
    out.k = p.k;
    out.r = p.r;
    out.window = p.window;
    out.adaptive = p.adaptive;
    out.flush_ms = p.flush_ms;
    return out;
}

/// `From<FecStats> for SedsFecStats`.
SedsFecStats stats_to_ffi(const FecStats& s) {
    SedsFecStats out{};
    out.protected_frames = s.protected_frames;
    out.repair_frames_sent = s.repair_frames_sent;
    out.repair_bytes_sent = s.repair_bytes_sent;
    out.repair_frames_received = s.repair_frames_received;
    out.recovered_frames = s.recovered_frames;
    out.unrecoverable_blocks = s.unrecoverable_blocks;
    out.loss_permille = s.loss_permille;
    out.active_repairs = s.active_repairs;
    return out;
}

/// `emitter`: the repair sink handed to the library.
struct Emitter {
    CTransmit emit;
    void* user;
    Result<void> operator()(std::span<const uint8_t> bytes) const {
        if (emit == nullptr) return Err(TelemetryError::BadArg());
        return side_callback_result(callback_code(emit(bytes.data(), bytes.size(), user)), "fec repair refused");
    }
};

/// `bytes_arg`: NULL or empty is `nullopt`.
std::optional<std::span<const uint8_t>> bytes_arg(const uint8_t* ptr, size_t len) {
    if (ptr == nullptr || len == 0) return std::nullopt;
    return std::span<const uint8_t>(ptr, len);
}

int32_t write_stats(SedsFecStats* out, const Result<FecStats>& stats) {
    if (out == nullptr) return status_from_err(TelemetryError::BadArg());
    if (stats.is_err()) return status_from_err(stats.error());
    *out = stats_to_ffi(stats.value());
    return status_from_result_code(SedsResultCode::SedsOk);
}

std::optional<uint16_t> loss_hint(int32_t loss_permille) {
    if (loss_permille < 0) return std::nullopt;
    return static_cast<uint16_t>(std::min<int32_t>(loss_permille, 1000));
}

// The router and relay entry points share their bodies (the relay is the
// same engine upstream).
#if SEDSNET_FEATURE_FEC
template <class Node>
int32_t set_side_fec_on(const Node& node, uint32_t side_id, const SedsFecParams* params) {
    const FecParams p = params == nullptr ? FecParams::OFF : params_from_ffi(*params);
    return ok_or_status(node.set_side_fec(static_cast<size_t>(side_id), p));
}

template <class Node>
int32_t side_fec_of(const Node& node, uint32_t side_id, SedsFecParams* out) {
    auto p = node.side_fec(static_cast<size_t>(side_id));
    if (p.is_err()) return status_from_err(p.error());
    *out = params_to_ffi(p.value());
    return status_from_result_code(SedsResultCode::SedsOk);
}
#endif

}  // namespace

/// Largest number of repairs per block this build sends and solves.
extern "C" SEDSNET_EXPORT int32_t seds_fec_max_repairs(void) { return static_cast<int32_t>(fec::FEC_MAX_R); }

/// 1 when `bytes` is a repair frame or piece (0x68 / 0x69), else 0.
extern "C" SEDSNET_EXPORT int32_t seds_fec_is_repair(const uint8_t* bytes, size_t len) {
    auto b = bytes_arg(bytes, len);
    return (b && fec::is_repair(*b)) ? 1 : 0;
}

/// The repairs an adaptive sender uses next; `loss_permille < 0` means unknown.
extern "C" SEDSNET_EXPORT int32_t seds_fec_adapt_repairs(uint8_t base, uint8_t current, int32_t loss_permille) {
    return static_cast<int32_t>(fec::adapt_repairs(base, current, loss_hint(loss_permille)));
}

/// The `FecParams::AUTO` parameters of a link.
extern "C" SEDSNET_EXPORT int32_t seds_fec_params_for_link(size_t max_frame_bytes, bool compact_bundle, SedsFecParams* out) {
    if (out == nullptr) return status_from_err(TelemetryError::BadArg());
    *out = params_to_ffi(FecParams::for_link(max_frame_bytes, compact_bundle));
    return status_from_result_code(SedsResultCode::SedsOk);
}

// ---------------------------------------------------------------- router

#if SEDSNET_FEATURE_FEC
/// Turn sending repairs on (default) or off for every side of the router.
extern "C" SEDSNET_EXPORT int32_t seds_router_set_fec_enabled(SedsRouter* r, bool enabled) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    r->inner->set_fec_enabled(enabled);
    return status_from_result_code(SedsResultCode::SedsOk);
}

/// 1 when the router sends repairs, 0 when not, negative status.
extern "C" SEDSNET_EXPORT int32_t seds_router_fec_enabled(const SedsRouter* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return r->inner->fec_enabled() ? 1 : 0;
}

/// Set the FEC repairs a router side sends (`params == NULL` turns them off).
extern "C" SEDSNET_EXPORT int32_t seds_router_set_side_fec(SedsRouter* r, uint32_t side_id, const SedsFecParams* params) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return set_side_fec_on(*r->inner, side_id, params);
}

/// The FEC repairs a router side sends.
extern "C" SEDSNET_EXPORT int32_t seds_router_side_fec(SedsRouter* r, uint32_t side_id, SedsFecParams* out) {
    if (r == nullptr || out == nullptr) return status_from_err(TelemetryError::BadArg());
    return side_fec_of(*r->inner, side_id, out);
}
#endif

/// FEC counters of a router side.
extern "C" SEDSNET_EXPORT int32_t seds_router_fec_side_stats(SedsRouter* r, uint32_t side_id, SedsFecStats* out) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return write_stats(out, r->inner->fec_side_stats(static_cast<size_t>(side_id)));
}

#if SEDSNET_FEATURE_FEC
/// Give an adaptive side a measured loss (per mille); negative clears it.
extern "C" SEDSNET_EXPORT int32_t seds_router_set_side_fec_loss_hint(SedsRouter* r, uint32_t side_id, int32_t loss_permille) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return ok_or_status(r->inner->set_side_fec_loss_hint(static_cast<size_t>(side_id), loss_hint(loss_permille)));
}

/// Protect a frame the application wrote to the side itself (a compact
/// bundle); repairs due now go to `emit`.
extern "C" SEDSNET_EXPORT int32_t seds_router_fec_protect_frame(SedsRouter* r, uint32_t side_id, const uint8_t* frame, size_t len,
                                                 SedsTransmitFn emit, void* user) {
    auto f = bytes_arg(frame, len);
    if (!f) return status_from_err(TelemetryError::BadArg());
    if (r == nullptr || emit == nullptr) return status_from_err(TelemetryError::BadArg());
    Emitter e{emit, user};
    return ok_or_status(r->inner->fec_protect_frame(static_cast<size_t>(side_id), *f, e));
}

/// Close the side's open block when past `flush_ms` (or always with `force`)
/// and hand its repairs to `emit`.
extern "C" SEDSNET_EXPORT int32_t seds_router_fec_flush_side(SedsRouter* r, uint32_t side_id, bool force, SedsTransmitFn emit,
                                              void* user) {
    if (r == nullptr || emit == nullptr) return status_from_err(TelemetryError::BadArg());
    Emitter e{emit, user};
    return ok_or_status(r->inner->fec_flush_side(static_cast<size_t>(side_id), force, e));
}
#endif

// ---------------------------------------------------------------- relay

#if SEDSNET_C_API_HAS_RELAY
#if SEDSNET_FEATURE_FEC
extern "C" SEDSNET_EXPORT int32_t seds_relay_set_fec_enabled(SedsRelay* r, bool enabled) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    r->inner->set_fec_enabled(enabled);
    return status_from_result_code(SedsResultCode::SedsOk);
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_fec_enabled(const SedsRelay* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return r->inner->fec_enabled() ? 1 : 0;
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_set_side_fec(SedsRelay* r, uint32_t side_id, const SedsFecParams* params) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return set_side_fec_on(*r->inner, side_id, params);
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_side_fec(SedsRelay* r, uint32_t side_id, SedsFecParams* out) {
    if (r == nullptr || out == nullptr) return status_from_err(TelemetryError::BadArg());
    return side_fec_of(*r->inner, side_id, out);
}
#endif

extern "C" SEDSNET_EXPORT int32_t seds_relay_fec_side_stats(SedsRelay* r, uint32_t side_id, SedsFecStats* out) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return write_stats(out, r->inner->fec_side_stats(static_cast<size_t>(side_id)));
}

#if SEDSNET_FEATURE_FEC
extern "C" SEDSNET_EXPORT int32_t seds_relay_set_side_fec_loss_hint(SedsRelay* r, uint32_t side_id, int32_t loss_permille) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return ok_or_status(r->inner->set_side_fec_loss_hint(static_cast<size_t>(side_id), loss_hint(loss_permille)));
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_fec_protect_frame(SedsRelay* r, uint32_t side_id, const uint8_t* frame, size_t len,
                                                SedsTransmitFn emit, void* user) {
    auto f = bytes_arg(frame, len);
    if (!f) return status_from_err(TelemetryError::BadArg());
    if (r == nullptr || emit == nullptr) return status_from_err(TelemetryError::BadArg());
    Emitter e{emit, user};
    return ok_or_status(r->inner->fec_protect_frame(static_cast<size_t>(side_id), *f, e));
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_fec_flush_side(SedsRelay* r, uint32_t side_id, bool force, SedsTransmitFn emit,
                                             void* user) {
    if (r == nullptr || emit == nullptr) return status_from_err(TelemetryError::BadArg());
    Emitter e{emit, user};
    return ok_or_status(r->inner->fec_flush_side(static_cast<size_t>(side_id), force, e));
}
#endif
#endif  // SEDSNET_C_API_HAS_RELAY

// ---------------------------------------------------------------- codec

#if SEDSNET_FEATURE_FEC
/// A standalone encoder (NULL for NULL or invalid parameters).
extern "C" SEDSNET_EXPORT SedsFecEncoder* seds_fec_encoder_new(const SedsFecParams* params) {
    if (params == nullptr) return nullptr;
    const FecParams p = params_from_ffi(*params);
    if (!p.validate()) return nullptr;
    return new (std::nothrow) SedsFecEncoder{FecEncoder(p)};
}

extern "C" SEDSNET_EXPORT void seds_fec_encoder_free(SedsFecEncoder* enc) { delete enc; }

/// Add a frame just sent: 1 when its block is full, 0 when not, negative status.
extern "C" SEDSNET_EXPORT int32_t seds_fec_encoder_protect(SedsFecEncoder* enc, const uint8_t* frame, size_t len, uint64_t now_ms) {
    auto f = bytes_arg(frame, len);
    if (!f) return status_from_err(TelemetryError::BadArg());
    if (enc == nullptr) return status_from_err(TelemetryError::BadArg());
    return enc->inner.protect(*f, now_ms) ? 1 : 0;
}

/// 1 when a partly filled block is past its flush deadline, else 0.
extern "C" SEDSNET_EXPORT int32_t seds_fec_encoder_due(SedsFecEncoder* enc, uint64_t now_ms) {
    if (enc == nullptr) return status_from_err(TelemetryError::BadArg());
    return enc->inner.due(now_ms) ? 1 : 0;
}

/// Close the open block and hand each repair (split into 0x69 pieces of at
/// most `max_frame` bytes; 0 = whole) to `emit`. Returns the frames emitted.
extern "C" SEDSNET_EXPORT int32_t seds_fec_encoder_emit_repairs(SedsFecEncoder* enc, size_t max_frame, SedsTransmitFn emit,
                                                 void* user) {
    if (enc == nullptr || emit == nullptr) return status_from_err(TelemetryError::BadArg());
    const Emitter send{emit, user};
    int32_t count = 0;
    auto res = enc->inner.emit_repairs_split(max_frame, [&](std::span<const uint8_t> b) -> Result<void> {
        count += 1;
        return send(b);
    });
    if (res.is_err()) return status_from_err(res.error());
    return count;
}

/// Repairs per block from the next block on (adaptive writers).
extern "C" SEDSNET_EXPORT int32_t seds_fec_encoder_set_active_repairs(SedsFecEncoder* enc, uint8_t r) {
    if (enc == nullptr) return status_from_err(TelemetryError::BadArg());
    enc->inner.set_active_repairs(r);
    return status_from_result_code(SedsResultCode::SedsOk);
}

extern "C" SEDSNET_EXPORT int32_t seds_fec_encoder_stats(const SedsFecEncoder* enc, SedsFecStats* out) {
    if (enc == nullptr) return status_from_err(TelemetryError::BadArg());
    return write_stats(out, Result<FecStats>(enc->inner.stats()));
}
#endif

/// A standalone decoder keeping at least `window` recent frames (0 = automatic).
extern "C" SEDSNET_EXPORT SedsFecDecoder* seds_fec_decoder_new(uint8_t window) {
    return new (std::nothrow) SedsFecDecoder{FecDecoder(window)};
}

extern "C" SEDSNET_EXPORT void seds_fec_decoder_free(SedsFecDecoder* dec) { delete dec; }

/// Record a received source frame whose CRC checked.
extern "C" SEDSNET_EXPORT int32_t seds_fec_decoder_accept_source(SedsFecDecoder* dec, const uint8_t* frame, size_t len) {
    auto f = bytes_arg(frame, len);
    if (!f) return status_from_err(TelemetryError::BadArg());
    if (dec == nullptr) return status_from_err(TelemetryError::BadArg());
    dec->inner.accept_source(*f);
    return status_from_result_code(SedsResultCode::SedsOk);
}

/// Process a repair frame or piece; each rebuilt frame goes to `out`.
/// Returns the number of frames rebuilt.
extern "C" SEDSNET_EXPORT int32_t seds_fec_decoder_accept_repair(SedsFecDecoder* dec, const uint8_t* bytes, size_t len,
                                                  SedsTransmitFn out, void* user) {
    auto b = bytes_arg(bytes, len);
    if (!b) return status_from_err(TelemetryError::BadArg());
    if (dec == nullptr || out == nullptr) return status_from_err(TelemetryError::BadArg());
    const Emitter deliver{out, user};
    int32_t count = 0;
    dec->inner.accept_repair(*b, [&](std::span<const uint8_t> f) {
        count += 1;
        (void)deliver(f);
    });
    return count;
}

extern "C" SEDSNET_EXPORT int32_t seds_fec_decoder_stats(const SedsFecDecoder* dec, SedsFecStats* out) {
    if (dec == nullptr) return status_from_err(TelemetryError::BadArg());
    return write_stats(out, Result<FecStats>(dec->inner.stats()));
}

#endif  // SEDSNET_FEC_RX
