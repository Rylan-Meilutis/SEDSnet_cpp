// Port of src/c_api/batch.rs: delta batching and zstd workspace controls
// (module gate: batch-delta or zstd-workspace).
#include "../c_api.hpp"
#include "platform.hpp"

#if SEDSNET_FEATURE_BATCH_DELTA || SEDSNET_FEATURE_ZSTD_WORKSPACE

#include <limits>

#if SEDSNET_FEATURE_ZSTD_WORKSPACE
#include "../zstd_codec.hpp"
#endif

using namespace sedsnet;
using namespace sedsnet::c_api;

#if SEDSNET_FEATURE_BATCH_DELTA
/// Send every side's waiting delta batch now (for example before sleeping).
extern "C" SEDSNET_EXPORT int32_t seds_router_flush_side_batches(SedsRouter* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    r->inner->flush_side_batches();
    return 0;
}

/// Frames waiting in a side's delta batch, or a negative status.
extern "C" SEDSNET_EXPORT int32_t seds_router_side_batch_pending(SedsRouter* r, uint32_t side_id) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    const size_t n = r->inner->side_batch_pending(static_cast<size_t>(side_id));
    return n > static_cast<size_t>(std::numeric_limits<int32_t>::max()) ? std::numeric_limits<int32_t>::max()
                                                                         : static_cast<int32_t>(n);
}

/// Milliseconds until the next waiting batch is due (0 when one is due now),
/// -1 when no batch waits, or another negative status.
extern "C" SEDSNET_EXPORT int64_t seds_router_next_batch_deadline_ms(SedsRouter* r) {
    if (r == nullptr) return static_cast<int64_t>(status_from_err(TelemetryError::BadArg()));
    auto ms = r->inner->next_batch_deadline_ms();
    if (!ms) return -1;
    return *ms > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ? std::numeric_limits<int64_t>::max()
                                                                            : static_cast<int64_t>(*ms);
}
#endif

#if SEDSNET_FEATURE_ZSTD_WORKSPACE
namespace {

zstd_codec::ZstdWorkspaceConfig workspace_config(bool decode, bool encode, uint32_t window_log) {
    zstd_codec::ZstdWorkspaceConfig cfg;
    cfg.decode = decode;
    cfg.encode = encode;
    cfg.window_log = window_log;
    return cfg;
}

}  // namespace

/// Bytes the zstd contexts would take (decoder, encoder) without reserving
/// them. Either out pointer may be NULL.
extern "C" SEDSNET_EXPORT int32_t seds_zstd_workspace_sizes(bool decode, bool encode, uint32_t window_log, size_t* decoder_bytes,
                                             size_t* encoder_bytes) {
    auto sizes = zstd_codec::zstd_workspace_sizes(workspace_config(decode, encode, window_log));
    if (sizes.is_err()) return status_from_err(sizes.error());
    if (decoder_bytes != nullptr) *decoder_bytes = sizes.value().decoder_bytes;
    if (encoder_bytes != nullptr) *encoder_bytes = sizes.value().encoder_bytes;
    return 0;
}

/// Reserve zstd contexts from SEDSnet's allocator (replacing earlier ones).
extern "C" SEDSNET_EXPORT int32_t seds_init_zstd_workspace(bool decode, bool encode, uint32_t window_log) {
    auto res = zstd_codec::init_zstd_workspace(workspace_config(decode, encode, window_log));
    return res.is_ok() ? 0 : status_from_err(res.error());
}

/// Free the zstd contexts; the node stops advertising zstd decoding.
extern "C" SEDSNET_EXPORT void seds_release_zstd_workspace(void) { zstd_codec::release_zstd_workspace(); }
#endif

#endif  // SEDSNET_FEATURE_BATCH_DELTA || SEDSNET_FEATURE_ZSTD_WORKSPACE
