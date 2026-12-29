// Port of src/c_api/compact_bundle.rs: compact bundle links, frame helpers
// and the node table (module gate: compact-bundle).
#include "../c_api.hpp"
#include "platform.hpp"

#if SEDSNET_FEATURE_COMPACT_BUNDLE

#include <cstring>
#include <limits>
#include <new>

#include "../wire_bundle.hpp"

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace {
constexpr size_t I32_MAX = static_cast<size_t>(std::numeric_limits<int32_t>::max());
}  // namespace

/// Switch a side to (1) or from (0) compact bundles.
extern "C" SEDSNET_EXPORT int32_t seds_router_set_side_compact_bundle(SedsRouter* r, uint32_t side_id, bool enabled) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return ok_or_status(r->inner->set_side_compact_bundle(static_cast<size_t>(side_id), enabled));
}

/// 1 when the side uses compact bundles, 0 when not, negative status for a bad router.
extern "C" SEDSNET_EXPORT int32_t seds_router_side_compact_bundle_active(SedsRouter* r, uint32_t side_id) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return r->inner->side_compact_bundle_active(static_cast<size_t>(side_id)) ? 1 : 0;
}

/// 1 when `frame` may join a bundle (canonical, CRC-valid, unsealed), else 0.
extern "C" SEDSNET_EXPORT int32_t seds_compact_bundle_frame_ok(const uint8_t* frame, size_t len) {
    if (frame == nullptr || len == 0) return 0;
    return wire_bundle::frame_bundleable(byte_span(frame, len)) ? 1 : 0;
}

/// Pack `count` frames (frame i at `base + offsets[i]`, `lengths[i]` bytes),
/// in order, into one bundle written to `out` (capacity `cap`; may overlap
/// the input). Returns the bundle length or a negative status.
extern "C" SEDSNET_EXPORT int32_t seds_compact_bundle_pack(const uint8_t* base, const uint16_t* offsets, const uint16_t* lengths,
                                            size_t count, uint8_t* out, size_t cap) {
    if (base == nullptr || offsets == nullptr || lengths == nullptr || out == nullptr || count == 0 ||
        count > wire_bundle::MAX_BUNDLE_RECORDS) {
        return status_from_err(TelemetryError::BadArg());
    }
    auto frame = [&](size_t i) -> std::span<const uint8_t> {
        return std::span<const uint8_t>(base + offsets[i], static_cast<size_t>(lengths[i]));
    };
    auto bundle = wire_bundle::pack_bundle_with(count, frame);
    if (bundle.is_err()) return status_from_err(TelemetryError::BadArg());
    const auto& b = bundle.value();
    if (b.size() > cap || b.size() > I32_MAX) return status_from_err(TelemetryError::SizeMismatch(cap, b.size()));
    // The input is no longer read: `out` may alias it.
    std::memmove(out, b.data(), b.size());
    return static_cast<int32_t>(b.size());
}

/// Pack frames in order into one bundle of at most `budget` bytes, stopping
/// at the first frame that does not fit; `*packed` receives how many frames
/// the bundle holds. Returns the bundle length, 0 when not even the first
/// frame fits, or a negative status.
extern "C" SEDSNET_EXPORT int32_t seds_compact_bundle_pack_budget(const uint8_t* base, const uint16_t* offsets,
                                                   const uint16_t* lengths, size_t count, size_t budget,
                                                   bool record_crc, uint8_t* out, size_t cap, size_t* packed) {
    if (base == nullptr || offsets == nullptr || lengths == nullptr || out == nullptr || packed == nullptr) {
        return status_from_err(TelemetryError::BadArg());
    }
    auto writer = wire_bundle::BundleWriter::make(budget < cap ? budget : cap, record_crc);
    for (size_t i = 0; i < count; ++i) {
        const std::span<const uint8_t> frame(base + offsets[i], static_cast<size_t>(lengths[i]));
        auto pushed = writer.try_push(frame);
        if (pushed.is_err()) return status_from_err(pushed.error());
        if (!pushed.value()) break;
    }
    *packed = writer.count();
    auto bundle = std::move(writer).finish();
    if (!bundle) return 0;
    if (bundle->size() > I32_MAX) return status_from_err(TelemetryError::SizeMismatch(cap, bundle->size()));
    // The input is no longer read: `out` may alias it.
    std::memmove(out, bundle->data(), bundle->size());
    return static_cast<int32_t>(bundle->size());
}

/// Verify a bundle and hand each rebuilt canonical frame to `each`, in order
/// (a non-SEDS_OK return refuses that frame only). Returns how many frames
/// `each` accepted, or a negative status for a malformed bundle.
extern "C" SEDSNET_EXPORT int32_t seds_compact_bundle_unpack(const uint8_t* bundle, size_t len, SedsTransmitFn each, void* user) {
    if (each == nullptr) return status_from_err(TelemetryError::BadArg());
    if (bundle == nullptr || len == 0) return status_from_err(TelemetryError::BadArg());
    auto deliver = [&](std::span<const uint8_t> frame) -> Result<void> {
        const int32_t code = callback_code(each(frame.data(), frame.size(), user));
        return side_callback_result(code, "bundle frame refused");
    };
    auto res = wire_bundle::unpack_bundle(byte_span(bundle, len), deliver);
    if (res.is_err()) return status_from_err(res.error());
    return static_cast<int32_t>(std::min(res.value(), I32_MAX));
}

/// Transport priority of a canonical frame (0..=255, higher is more urgent);
/// negative when the frame is not a canonical frame of a known type.
extern "C" SEDSNET_EXPORT int32_t seds_frame_priority(const uint8_t* frame, size_t len) {
    if (frame == nullptr || len == 0) return status_from_err(TelemetryError::BadArg());
    auto priority = wire_bundle::frame_priority(byte_span(frame, len));
    if (!priority) return status_from_err(TelemetryError::InvalidType());
    return static_cast<int32_t>(*priority);
}

/// Set the shared ordered node-name table for compact bundles. `names` and
/// every string must stay valid for the program's lifetime. Call once.
extern "C" SEDSNET_EXPORT int32_t seds_set_node_table(const char* const* names, size_t count) {
    if (names == nullptr || count == 0 || count > 64) return status_from_err(TelemetryError::BadArg());
    std::vector<std::string_view> table;
    table.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const char* name = names[i];
        if (name == nullptr) return status_from_err(TelemetryError::BadArg());
        // The caller passes NUL-terminated strings that live forever.
        const std::string_view view(name);
        if (!utf8_arg(view.data(), view.size())) return status_from_err(TelemetryError::BadArg());
        table.push_back(view);
    }
    // `Box::leak`: the table lives for the rest of the program.
    auto* leaked = new (std::nothrow) std::string_view[count];
    if (leaked == nullptr) return status_from_err(TelemetryError::Io("node table allocation"));
    std::copy(table.begin(), table.end(), leaked);
    wire_bundle::set_node_table(std::span<const std::string_view>(leaked, count));
    return 0;
}

#endif  // SEDSNET_FEATURE_COMPACT_BUNDLE
