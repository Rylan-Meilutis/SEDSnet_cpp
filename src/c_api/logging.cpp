// Port of src/c_api/logging.rs: typed, byte and string logging entry points.
#include "../c_api.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

#include "../binding_options.hpp"

using namespace sedsnet;
using namespace sedsnet::c_api;

// Upstream's `seds_router_log_typed_ex` has a little-endian fast path (native
// numeric memory is the canonical wire representation) and a big-endian path
// that decodes and re-encodes. Every target of this port is little-endian.
static_assert(std::endian::native == std::endian::little,
              "seds_router_log_typed_ex: the big-endian path of upstream is not ported");

namespace {

constexpr size_t ISIZE_MAX = static_cast<size_t>(std::numeric_limits<ptrdiff_t>::max());

template <class T>
Result<void> call_log_or_queue(SedsRouter* router, DataType ty, std::optional<uint64_t> ts, std::span<const T> data,
                               bool queue) {
    const auto& r = *router->inner;
    if (queue) {
        if (ts) return r.template log_queue_ts<T>(ty, *ts, data);
        return r.template log_queue<T>(ty, data);
    }
    if (ts) return r.template log_ts<T>(ty, *ts, data);
    return r.template log<T>(ty, data);
}

/// The static-size padding/truncation both byte loggers apply.
int32_t log_bytes_padded(SedsRouter* r, DataType ty, std::optional<uint64_t> ts, std::span<const uint8_t> src,
                         bool queue) {
    if (auto required = binding_options::fixed_payload_size_if_static(ty)) {
        if (src.size() == *required) return ok_or_status(call_log_or_queue<uint8_t>(r, ty, ts, src, queue));
        std::vector<uint8_t> tmp(*required, 0);
        const size_t ncopy = std::min(src.size(), *required);
        if (ncopy > 0) std::memcpy(tmp.data(), src.data(), ncopy);
        return ok_or_status(call_log_or_queue<uint8_t>(r, ty, ts, std::span<const uint8_t>(tmp), queue));
    }
    return ok_or_status(call_log_or_queue<uint8_t>(r, ty, ts, src, queue));
}

}  // namespace

extern "C" SedsResult seds_router_log_bytes_ex(SedsRouter* r, uint32_t ty_u32, const uint8_t* data, size_t len,
                                               const uint64_t* timestamp_ms_opt, int queue_flag) {
    // sedsnet.h declares the flag `int` (upstream reads it as a Rust bool):
    // non-zero queues.
    const bool queue = queue_flag != 0;
    if (r == nullptr || (len > 0 && data == nullptr)) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto ty = dtype_from_u32(ty_u32);
    if (ty.is_err()) return as_seds_result(status_from_err(TelemetryError::InvalidType()));
    if (len > ISIZE_MAX) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(log_bytes_padded(r, ty.value(), opt_ts(timestamp_ms_opt), byte_span(data, len), queue));
}

extern "C" SedsResult seds_router_log_f32_ex(SedsRouter* r, uint32_t ty_u32, const float* vals, size_t n_vals,
                                             const uint64_t* timestamp_ms_opt, int queue_flag) {
    // sedsnet.h declares the flag `int` (upstream reads it as a Rust bool):
    // non-zero queues.
    const bool queue = queue_flag != 0;
    if (r == nullptr || (n_vals > 0 && vals == nullptr)) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto ty = dtype_from_u32(ty_u32);
    if (ty.is_err()) return as_seds_result(status_from_err(TelemetryError::InvalidType()));
    std::span<const float> slice;
    if (n_vals != 0) slice = std::span<const float>(vals, n_vals);
    return as_seds_result(ok_or_status(call_log_or_queue<float>(r, ty.value(), opt_ts(timestamp_ms_opt), slice, queue)));
}

extern "C" SedsResult seds_router_log_string_ex(SedsRouter* r, uint32_t ty_u32, const char* bytes, size_t len,
                                                const uint64_t* timestamp_ms_opt, int queue_flag) {
    // sedsnet.h declares the flag `int` (upstream reads it as a Rust bool):
    // non-zero queues.
    const bool queue = queue_flag != 0;
    if (r == nullptr || (len > 0 && bytes == nullptr)) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto ty = dtype_from_u32(ty_u32);
    if (ty.is_err()) return as_seds_result(status_from_err(TelemetryError::InvalidType()));
    return as_seds_result(log_bytes_padded(r, ty.value(), opt_ts(timestamp_ms_opt), byte_span(bytes, len), queue));
}

extern "C" SedsResult seds_router_log_typed_ex(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count,
                                               size_t elem_size, SedsElemKind elem_kind,
                                               const uint64_t* timestamp_ms_opt, int queue_flag) {
    // sedsnet.h declares the flag `int` (upstream reads it as a Rust bool):
    // non-zero queues.
    const bool queue = queue_flag != 0;
    if (r == nullptr || (count > 0 && data == nullptr)) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    if (!width_is_valid(elem_size)) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto ty = dtype_from_u32(ty_u32);
    if (ty.is_err()) return as_seds_result(status_from_err(TelemetryError::InvalidType()));

    const uint32_t kind = static_cast<uint32_t>(elem_kind);
    const bool int_ok = (kind == SEDS_EK_UNSIGNED || kind == SEDS_EK_SIGNED) &&
                        (elem_size == 1 || elem_size == 2 || elem_size == 4 || elem_size == 8 || elem_size == 16);
    const bool float_ok = kind == SEDS_EK_FLOAT && (elem_size == 4 || elem_size == 8);
    if (!int_ok && !float_ok) return as_seds_result(status_from_err(TelemetryError::BadArg()));

    // Native numeric memory is already the canonical little-endian byte
    // representation. The bytes logger retains its static padding/truncation
    // and schema validation without decoding into a Vec and encoding again.
    if (count != 0 && elem_size > SIZE_MAX / count) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    const size_t bytes = count * elem_size;
    if (bytes > ISIZE_MAX) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    const auto required = binding_options::fixed_payload_size_if_static(ty.value());
    if (required && *required % elem_size != 0) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    if (count == 0 && !required) return as_seds_result(status_from_err(TelemetryError::Io("vectorize_data failed")));
    return seds_router_log_bytes_ex(r, ty_u32, static_cast<const uint8_t*>(data), bytes, timestamp_ms_opt,
                                    queue ? 1 : 0);
}

// ---------- Legacy logging wrappers (preserve existing ABI) ----------

extern "C" SedsResult seds_router_log_bytes(SedsRouter* r, uint32_t ty_u32, const uint8_t* data, size_t len) {
    return seds_router_log_bytes_ex(r, ty_u32, data, len, nullptr, 0);
}

extern "C" SedsResult seds_router_log_f32(SedsRouter* r, uint32_t ty_u32, const float* vals, size_t n_vals) {
    return seds_router_log_f32_ex(r, ty_u32, vals, n_vals, nullptr, 0);
}

extern "C" SedsResult seds_router_log_typed(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count,
                                            size_t elem_size, SedsElemKind elem_kind) {
    return seds_router_log_typed_ex(r, ty_u32, data, count, elem_size, elem_kind, nullptr, 0);
}

extern "C" SedsResult seds_router_log_queue_typed(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count,
                                                  size_t elem_size, SedsElemKind elem_kind) {
    return seds_router_log_typed_ex(r, ty_u32, data, count, elem_size, elem_kind, nullptr, 1);
}
