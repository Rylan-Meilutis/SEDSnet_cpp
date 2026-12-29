// Port of src/c_api/logging.rs: typed, byte and string logging entry points.
#include "../c_api.hpp"
#include "platform.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <vector>

#include "../binding_options.hpp"

using namespace sedsnet;
using namespace sedsnet::c_api;

// Upstream's `seds_router_log_typed_ex` has a little-endian fast path (native
// numeric memory is the canonical wire representation) and a big-endian path
// that reads native values and re-encodes them little-endian. Both are here,
// selected by the host's byte order like `cfg(target_endian)`.
constexpr bool kBigEndianHost = std::endian::native == std::endian::big;
static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big,
              "mixed-endian hosts are not supported");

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

/// `vectorize_data`: `count` native values of `T` from `base` (unaligned).
template <class T>
bool vectorize_data(const uint8_t* base, size_t count, size_t elem_size, std::vector<T>& tmp) {
    if (base == nullptr) return false;                   // NullBasePtr
    if (elem_size != le_width_v<T>) return false;        // ElemSizeMismatch
    if (count == 0) return false;                        // ZeroCount
    if (count > SIZE_MAX / elem_size) return false;      // Overflow
    tmp.reserve(tmp.size() + count);
    for (size_t i = 0; i < count; ++i) tmp.push_back(read_native<T>(base + i * elem_size));
    return true;
}

/// `do_vec_log_typed!`: decode `count` native values, then log them (the
/// router encodes them little-endian).
template <class T>
int32_t do_vec_log_typed(SedsRouter* r, DataType ty, std::optional<uint64_t> ts, bool queue, const void* data,
                         size_t count) {
    std::vector<T> tmp;
    if (!vectorize_data<T>(static_cast<const uint8_t*>(data), count, le_width_v<T>, tmp)) {
        return status_from_err(TelemetryError::Io("vectorize_data failed"));
    }
    return ok_or_status(call_log_or_queue<T>(r, ty, ts, std::span<const T>(tmp), queue));
}

/// `finish_with` (big-endian targets): a static type's zero-padded native
/// bytes, decoded as `required_elems` values of `T`.
template <class T>
int32_t finish_with(SedsRouter* r, DataType ty, std::optional<uint64_t> ts, bool queue,
                    std::span<const uint8_t> padded, size_t required_elems, size_t elem_size) {
    if (get_data_type(ty) == MessageDataType::NoData) {
        return ok_or_status(call_log_or_queue<T>(r, ty, ts, std::span<const T>(), queue));
    }
    std::vector<T> tmp;
    if (!vectorize_data<T>(padded.data(), required_elems, elem_size, tmp)) {
        return status_from_err(TelemetryError::Io("vectorize_data failed"));
    }
    return ok_or_status(call_log_or_queue<T>(r, ty, ts, std::span<const T>(tmp), queue));
}

/// Dispatches on the C element kind and width (validated by the caller).
template <class F>
int32_t with_elem_type(uint32_t kind, size_t elem_size, F&& f) {
    switch (kind) {
        case SEDS_EK_UNSIGNED:
            switch (elem_size) {
                case 1: return f(uint8_t{});
                case 2: return f(uint16_t{});
                case 4: return f(uint32_t{});
                case 8: return f(uint64_t{});
                case 16: return f(u128{});
            }
            break;
        case SEDS_EK_SIGNED:
            switch (elem_size) {
                case 1: return f(int8_t{});
                case 2: return f(int16_t{});
                case 4: return f(int32_t{});
                case 8: return f(int64_t{});
                case 16: return f(i128{});
            }
            break;
        case SEDS_EK_FLOAT:
            switch (elem_size) {
                case 4: return f(float{});
                case 8: return f(double{});
            }
            break;
    }
    return status_from_err(TelemetryError::BadArg());
}

/// The `cfg(target_endian = "big")` body of `seds_router_log_typed_ex`.
[[maybe_unused]] int32_t log_typed_big_endian(SedsRouter* r, DataType ty, const void* data, size_t count, size_t elem_size,
                             uint32_t kind, std::optional<uint64_t> ts, bool queue) {
    if (auto required_bytes = binding_options::fixed_payload_size_if_static(ty)) {
        if (*required_bytes % elem_size != 0) return status_from_err(TelemetryError::BadArg());
        if (count != 0 && elem_size > SIZE_MAX / count) return status_from_err(TelemetryError::BadArg());
        const size_t src_bytes_len = count * elem_size;
        if (src_bytes_len > ISIZE_MAX) return status_from_err(TelemetryError::BadArg());
        std::vector<uint8_t> padded(*required_bytes, 0);
        const size_t ncopy = std::min(src_bytes_len, *required_bytes);
        if (ncopy > 0) std::memcpy(padded.data(), data, ncopy);
        const size_t required_elems = *required_bytes / elem_size;
        return with_elem_type(kind, elem_size, [&](auto tag) {
            using T = decltype(tag);
            return finish_with<T>(r, ty, ts, queue, std::span<const uint8_t>(padded), required_elems, elem_size);
        });
    }
    return with_elem_type(kind, elem_size, [&](auto tag) {
        using T = decltype(tag);
        return do_vec_log_typed<T>(r, ty, ts, queue, data, count);
    });
}

}  // namespace

#if SEDSNET_TEST_HOOKS
namespace sedsnet::c_api::test_hooks {
// The big-endian path of `seds_router_log_typed_ex`, callable on any host
// (with native little-endian input it must log the same packets as the
// little-endian path).
int32_t log_typed_big_endian_path(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count, size_t elem_size,
                                  uint32_t kind, const uint64_t* ts, bool queue) {
    auto ty = dtype_from_u32(ty_u32);
    if (ty.is_err()) return status_from_err(TelemetryError::InvalidType());
    return log_typed_big_endian(r, ty.value(), data, count, elem_size, kind, opt_ts(ts), queue);
}
}  // namespace sedsnet::c_api::test_hooks
#endif

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_bytes_ex(SedsRouter* r, uint32_t ty_u32, const uint8_t* data, size_t len,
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

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_f32_ex(SedsRouter* r, uint32_t ty_u32, const float* vals, size_t n_vals,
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

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_string_ex(SedsRouter* r, uint32_t ty_u32, const char* bytes, size_t len,
                                                const uint64_t* timestamp_ms_opt, int queue_flag) {
    // sedsnet.h declares the flag `int` (upstream reads it as a Rust bool):
    // non-zero queues.
    const bool queue = queue_flag != 0;
    if (r == nullptr || (len > 0 && bytes == nullptr)) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto ty = dtype_from_u32(ty_u32);
    if (ty.is_err()) return as_seds_result(status_from_err(TelemetryError::InvalidType()));
    return as_seds_result(log_bytes_padded(r, ty.value(), opt_ts(timestamp_ms_opt), byte_span(bytes, len), queue));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_typed_ex(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count,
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

    if constexpr (kBigEndianHost) {
        return as_seds_result(
            log_typed_big_endian(r, ty.value(), data, count, elem_size, kind, opt_ts(timestamp_ms_opt), queue));
    }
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

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_bytes(SedsRouter* r, uint32_t ty_u32, const uint8_t* data, size_t len) {
    return seds_router_log_bytes_ex(r, ty_u32, data, len, nullptr, 0);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_f32(SedsRouter* r, uint32_t ty_u32, const float* vals, size_t n_vals) {
    return seds_router_log_f32_ex(r, ty_u32, vals, n_vals, nullptr, 0);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_typed(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count,
                                            size_t elem_size, SedsElemKind elem_kind) {
    return seds_router_log_typed_ex(r, ty_u32, data, count, elem_size, elem_kind, nullptr, 0);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_log_queue_typed(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count,
                                                  size_t elem_size, SedsElemKind elem_kind) {
    return seds_router_log_typed_ex(r, ty_u32, data, count, elem_size, elem_kind, nullptr, 1);
}
