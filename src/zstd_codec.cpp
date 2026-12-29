// Port of src/zstd_codec.rs.
#include "zstd_codec.hpp"

#if SEDSNET_FEATURE_ZSTD_WORKSPACE
#define ZSTD_STATIC_LINKING_ONLY
#endif
#include <zstd.h>

#include <atomic>
#include <memory>
#include <new>

#include "lock.hpp"
#include "platform.hpp"
#include "config/tuning.hpp"
#include "routing_config.hpp"

namespace sedsnet::zstd_codec {

namespace {

/// Hosts always; embedded only without zstd-workspace.
constexpr bool one_shot_available() {
#if SEDSNET_FEATURE_STD || !SEDSNET_FEATURE_ZSTD_WORKSPACE
    return true;
#else
    return false;
#endif
}

#if SEDSNET_FEATURE_ZSTD_WORKSPACE
/// `Encoder` / `Decoder`: the context's `Vec<u64>` workspace.
struct Context {
    std::unique_ptr<uint64_t[]> words;
    size_t len = 0;
};

/// `reserve`: `try_reserve_exact`, so a workspace that does not fit is an
/// error, never an allocation-failure panic.
Result<Context> reserve(size_t bytes) {
    Context c;
    c.len = bytes / 8;
    c.words.reset(new (std::nothrow) uint64_t[c.len == 0 ? 1 : c.len]());
    if (!c.words) return Err(TelemetryError::PacketTooLarge("zstd workspace does not fit"));
    return c;
}
lock::RouterMutex<std::optional<Context>> ENCODER;
lock::RouterMutex<std::optional<Context>> DECODER;
std::atomic<bool> ENCODER_READY{false};
std::atomic<bool> DECODER_READY{false};

std::optional<size_t> ok(size_t n) {
    if (ZSTD_isError(n)) return std::nullopt;
    return n;
}

Result<ZSTD_compressionParameters> params(const ZstdWorkspaceConfig& cfg) {
    if (cfg.window_log < 10 || cfg.window_log > 17 || cfg.level < 1 || cfg.level > 19) {
        return Err(TelemetryError::BadArg());
    }
    uint32_t hash_log;
    if (cfg.hash_log == 0) {
        hash_log = cfg.window_log - 1;
    } else if (cfg.hash_log >= 6 && cfg.hash_log <= cfg.window_log + 1) {
        hash_log = cfg.hash_log;
    } else {
        return Err(TelemetryError::BadArg());
    }
    unsigned long long src = 1ull << cfg.window_log;
    ZSTD_compressionParameters p = ZSTD_getCParams(cfg.level, src, 0);
    if (p.windowLog > cfg.window_log) p.windowLog = cfg.window_log;
    if (p.hashLog > hash_log) p.hashLog = hash_log;
    if (p.chainLog > cfg.window_log) p.chainLog = cfg.window_log;
    return ZSTD_adjustCParams(p, src, 0);
}

size_t align8(size_t n) { return (n + 7) & ~static_cast<size_t>(7); }

std::optional<std::optional<size_t>> compress_static(std::span<const uint8_t> input, std::span<uint8_t> out) {
    if (!ENCODER_READY.load(std::memory_order_acquire)) return std::nullopt;
    auto guard = ENCODER.lock();
    if (!guard->has_value()) return std::nullopt;
    auto* cctx = reinterpret_cast<ZSTD_CCtx*>((*guard)->words.get());
    return ok(ZSTD_compress2(cctx, out.data(), out.size(), input.data(), input.size()));
}

std::optional<std::optional<size_t>> decompress_static(std::span<const uint8_t> input, std::span<uint8_t> out) {
    if (!DECODER_READY.load(std::memory_order_acquire)) return std::nullopt;
    auto guard = DECODER.lock();
    if (!guard->has_value()) return std::nullopt;
    auto* dctx = reinterpret_cast<ZSTD_DCtx*>((*guard)->words.get());
    return ok(ZSTD_decompressDCtx(dctx, out.data(), out.size(), input.data(), input.size()));
}
#endif

}  // namespace

std::optional<size_t> compress(std::span<const uint8_t> input, std::span<uint8_t> out, int level) {
#if SEDSNET_FEATURE_ZSTD_WORKSPACE
    if (auto n = compress_static(input, out)) return *n;
#endif
    if (!one_shot_available()) return std::nullopt;
    size_t n = ZSTD_compress(out.data(), out.size(), input.data(), input.size(), level);
    if (ZSTD_isError(n)) return std::nullopt;
    return n;
}

std::optional<size_t> decompress(std::span<const uint8_t> input, std::span<uint8_t> out) {
#if SEDSNET_FEATURE_ZSTD_WORKSPACE
    if (auto n = decompress_static(input, out)) return *n;
#endif
    if (!one_shot_available()) return std::nullopt;
    size_t n = ZSTD_decompress(out.data(), out.size(), input.data(), input.size());
    if (ZSTD_isError(n)) return std::nullopt;
    return n;
}

bool zstd_encode_capable() {
#if SEDSNET_FEATURE_ZSTD_WORKSPACE
    if (ENCODER_READY.load(std::memory_order_acquire)) return true;
#endif
    return one_shot_available();
}

#if SEDSNET_FEATURE_ZSTD_WORKSPACE
Result<ZstdWorkspaceSizes> zstd_workspace_sizes(const ZstdWorkspaceConfig& cfg) {
    ZstdWorkspaceSizes out;
    if (cfg.encode) {
        SEDS_TRY_ASSIGN(auto p, params(cfg));
        auto n = ok(ZSTD_estimateCCtxSize_usingCParams(p));
        if (!n) return Err(TelemetryError::BadArg());
        out.encoder_bytes = align8(*n);
    }
    if (cfg.decode) {
        auto n = ok(ZSTD_estimateDCtxSize());
        if (!n) return Err(TelemetryError::BadArg());
        out.decoder_bytes = align8(*n);
    }
    return out;
}

Result<ZstdWorkspaceSizes> init_zstd_workspace(const ZstdWorkspaceConfig& cfg) {
    release_zstd_workspace();
    SEDS_TRY_ASSIGN(ZstdWorkspaceSizes sizes, zstd_workspace_sizes(cfg));
    std::optional<Context> enc;
    if (cfg.encode) {
        SEDS_TRY_ASSIGN(Context c, reserve(sizes.encoder_bytes));
        ZSTD_CCtx* cctx = ZSTD_initStaticCCtx(c.words.get(), sizes.encoder_bytes);
        if (cctx == nullptr) return Err(TelemetryError::PacketTooLarge("zstd encoder workspace"));
        SEDS_TRY_ASSIGN(auto p, params(cfg));
        if (!ok(ZSTD_CCtx_setCParams(cctx, p))) return Err(TelemetryError::BadArg());
        enc = std::move(c);
    }
    std::optional<Context> dec;
    if (cfg.decode) {
        SEDS_TRY_ASSIGN(Context c, reserve(sizes.decoder_bytes));
        ZSTD_DCtx* dctx = ZSTD_initStaticDCtx(c.words.get(), sizes.decoder_bytes);
        if (dctx == nullptr) return Err(TelemetryError::PacketTooLarge("zstd decoder workspace"));
        dec = std::move(c);
    }
    bool has_dec = dec.has_value();
    bool has_enc = enc.has_value();
    *ENCODER.lock() = std::move(enc);
    ENCODER_READY.store(has_enc, std::memory_order_release);
    *DECODER.lock() = std::move(dec);
    DECODER_READY.store(has_dec, std::memory_order_release);
    routing_config::set_zstd_decode_capable(has_dec || config::tuning_detail::kStd);
    return sizes;
}

void release_zstd_workspace() {
    ENCODER_READY.store(false, std::memory_order_release);
    DECODER_READY.store(false, std::memory_order_release);
    *ENCODER.lock() = std::nullopt;
    *DECODER.lock() = std::nullopt;
    routing_config::set_zstd_decode_capable(config::tuning_detail::kStd);
}

ZstdWorkspaceSizes zstd_workspace_reserved() {
    ZstdWorkspaceSizes out;
    {
        auto d = DECODER.lock();
        out.decoder_bytes = d->has_value() ? (*d)->len * 8 : 0;
    }
    {
        auto e = ENCODER.lock();
        out.encoder_bytes = e->has_value() ? (*e)->len * 8 : 0;
    }
    return out;
}
#endif

}  // namespace sedsnet::zstd_codec

#if SEDSNET_FEATURE_ZSTD_LEAN
// src/zstd_lean.c: `excluded()`, upstream's panic for a zstd state the lean
// build cannot provide.
extern "C" [[noreturn]] SEDSNET_EXPORT void sedsnet_zstd_lean_excluded(void) {
    SEDSNET_PANIC("zstd long-distance matching/target block size excluded by zstd-lean");
}
#endif
