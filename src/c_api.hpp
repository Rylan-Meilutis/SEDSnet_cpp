// Port of src/c_api.rs and the shared items of src/c_api/{types,util,
// runtime,identity,json}.rs: the helpers every C ABI file uses, and the
// definitions of the opaque handles `sedsnet.h` declares.
//
// Include this header FIRST in every src/c_api/*.cpp: it defines the
// `SEDS_ENABLE_*` macros from the library's own feature set before it
// includes sedsnet.h, so the header declares exactly the functions this
// build defines (the CMake interface defines them only for consumers, and
// sedsnet.h has an include guard: a later include cannot add declarations).
#pragma once

// ---- sedsnet.h gates from the Cargo-equivalent features --------------------
// Upstream compiles each C entry point under its Cargo feature, whatever the
// header gate says (host builds have compact-bundle and fec by default).
#if defined(SEDSNET_FEATURE_COMPACT_BUNDLE) && SEDSNET_FEATURE_COMPACT_BUNDLE && !defined(SEDS_ENABLE_COMPACT_BUNDLE)
#define SEDS_ENABLE_COMPACT_BUNDLE 1
#endif
#if defined(SEDSNET_FEATURE_BATCH_DELTA) && SEDSNET_FEATURE_BATCH_DELTA && !defined(SEDS_ENABLE_BATCH_DELTA)
#define SEDS_ENABLE_BATCH_DELTA 1
#endif
#if defined(SEDSNET_FEATURE_ZSTD_WORKSPACE) && SEDSNET_FEATURE_ZSTD_WORKSPACE && !defined(SEDS_ENABLE_ZSTD_WORKSPACE)
#define SEDS_ENABLE_ZSTD_WORKSPACE 1
#endif
#if defined(SEDSNET_FEATURE_LATEST_VALUE_EGRESS) && SEDSNET_FEATURE_LATEST_VALUE_EGRESS && \
    !defined(SEDS_ENABLE_LATEST_VALUE_EGRESS)
#define SEDS_ENABLE_LATEST_VALUE_EGRESS 1
#endif
#if defined(SEDSNET_FEATURE_COMPACT_PACKET_STORE) && SEDSNET_FEATURE_COMPACT_PACKET_STORE && \
    !defined(SEDS_ENABLE_COMPACT_PACKET_STORE)
#define SEDS_ENABLE_COMPACT_PACKET_STORE 1
#endif
#if defined(SEDSNET_FEATURE_FEC) && SEDSNET_FEATURE_FEC
#ifndef SEDS_ENABLE_FEC
#define SEDS_ENABLE_FEC 1
#endif
#ifndef SEDS_ENABLE_FEC_DECODE
#define SEDS_ENABLE_FEC_DECODE 1
#endif
#elif defined(SEDSNET_FEATURE_FEC_DECODE_XOR) && SEDSNET_FEATURE_FEC_DECODE_XOR && !defined(SEDS_ENABLE_FEC_DECODE)
#define SEDS_ENABLE_FEC_DECODE 1
#endif

#include "sedsnet.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config.hpp"
#include "diagnostics.hpp"
#include "discovery.hpp"
#include "error.hpp"
#include "lib.hpp"
#include "packet.hpp"
#include "router.hpp"
#if SEDSNET_FEATURE_TIMESYNC
#include "timesync/network_time.hpp"
#endif

// The relay (src/relay.rs) is ported after the router. Its C entry points
// compile as soon as src/relay.hpp exists with upstream's `Relay` API.
#if defined(__has_include)
#if __has_include("relay.hpp")
#include "relay.hpp"
#define SEDSNET_C_API_HAS_RELAY 1
#endif
#endif
#ifndef SEDSNET_C_API_HAS_RELAY
#define SEDSNET_C_API_HAS_RELAY 0
#endif

// ---- Opaque handles (types.rs) ----------------------------------------------
// Defined in the global namespace: sedsnet.h declares them as
// `typedef struct X X;`.

/// Opaque router handle exposed to C (`SedsRouter { inner: Arc<Router> }`).
struct SedsRouter {
    std::shared_ptr<sedsnet::router::Router> inner;
};

#if SEDSNET_C_API_HAS_RELAY
/// Opaque relay handle exposed to C (`SedsRelay { inner: Arc<Relay> }`).
struct SedsRelay {
    std::shared_ptr<sedsnet::relay::Relay> inner;
};
#endif

/// Opaque owned packet for C. Keeps the packet's allocations alive across
/// calls; `endpoints_u32` caches the endpoint ids so a view can point at
/// stable memory.
struct SedsOwnedPacket {
    sedsnet::Packet inner;
    std::vector<uint32_t> endpoints_u32;
};

/// Opaque owned header/envelope for C (no payload and no size).
struct SedsOwnedHeader {
    uint32_t ty = 0;
    sedsnet::SharedStr sender;
    std::vector<uint32_t> endpoints_u32;
    uint64_t timestamp = 0;
    uint16_t time_epoch = 0;
};

namespace sedsnet::c_api {

// ---- Constants (types.rs) ---------------------------------------------------

// Element-kind tags for typed logging / extraction: sedsnet.h's
// SEDS_EK_UNSIGNED / SEDS_EK_SIGNED / SEDS_EK_FLOAT (0, 1, 2), as upstream.

/// Small stack buffer size for endpoint lists in callbacks.
inline constexpr size_t STACK_EPS = 16;

inline constexpr uint32_t SEDS_SIDE_TRANSPORT_PROFILE_CANONICAL_CODE = 0;
inline constexpr uint32_t SEDS_SIDE_TRANSPORT_PROFILE_TEMPLATE_CODE = 1;
inline constexpr uint32_t SEDS_SIDE_TRANSPORT_PROFILE_IPV6_LIKE_CODE = 2;
inline constexpr uint32_t SEDS_SIDE_TRANSPORT_PROFILE_IPV4_LIKE_CODE = 3;

/// Upstream's `enum SedsResult { SedsOk = 0, SedsErr = 1 }` (the Rust side
/// of the generic OK/ERR status; note SedsErr is +1 there, unlike the
/// header's SEDS_ERR).
enum class SedsResultCode : int32_t { SedsOk = 0, SedsErr = 1 };

// ---- Callback types (types.rs) ------------------------------------------------

using CTransmit = SedsTransmitFn;
using CPrioritizedTransmit = SedsTransmitPriorityFn;
using CEndpointHandler = SedsEndpointHandlerFn;
using CPackedHandler = SedsPackedHandlerFn;
using CP2pHandler = SedsP2pHandlerFn;
using CP2pStreamHandler = SedsP2pStreamHandlerFn;

// ---- Status helpers (types.rs) ---------------------------------------------

/// `status_from_result_code`.
inline int32_t status_from_result_code(SedsResultCode e) { return static_cast<int32_t>(e); }

/// `status_from_err`.
inline int32_t status_from_err(const TelemetryError& e) { return static_cast<int32_t>(e.to_error_code()); }

/// `ok_or_status`.
inline int32_t ok_or_status(const Result<void>& r) {
    return r.is_ok() ? status_from_result_code(SedsResultCode::SedsOk) : status_from_err(r.error());
}

/// `side_callback_result`: a side callback returning SEDS_IO has not
/// accepted the frame (backpressure: `Io("side tx busy")`); other non-OK
/// codes are `Io(error)`.
Result<void> side_callback_result(int32_t code, const char* error);

/// A C function sedsnet.h declares as returning `SedsResult` returns the
/// same `i32` status upstream does; this converts it for the declaration.
inline SedsResult as_seds_result(int32_t status) { return static_cast<SedsResult>(status); }

/// The `i32` a C callback returned (callbacks are typed `SedsResult`).
inline int32_t callback_code(SedsResult r) { return static_cast<int32_t>(r); }

/// `opt_ts`.
inline std::optional<uint64_t> opt_ts(const uint64_t* ts_ptr) {
    if (ts_ptr == nullptr) return std::nullopt;
    return *ts_ptr;
}

#if SEDSNET_FEATURE_TIMESYNC
/// `write_network_time`.
void write_network_time(SedsNetworkTime* out, const timesync::NetworkTimeReading& reading);
#endif

/// `dtype_from_u32`.
Result<DataType> dtype_from_u32(uint32_t x);

/// `route_selection_mode_from_i32` (types.rs; `Err(BadArg)` out of range).
/// Qualify it (`c_api::`) under `using namespace sedsnet`: lib.hpp has an
/// `Option`-returning namesake.
Result<RouteSelectionMode> route_selection_mode_from_i32(int32_t x);

/// `side_transport_profile_from_code`.
Result<router::SideTransportProfile> side_transport_profile_from_code(uint32_t code);

/// `From<RuntimeTuningConfig> for SedsRuntimeTuningConfig`.
SedsRuntimeTuningConfig tuning_to_ffi(const config::RuntimeTuningConfig& cfg);
/// `From<SedsRuntimeTuningConfig> for RuntimeTuningConfig`.
config::RuntimeTuningConfig tuning_from_ffi(const SedsRuntimeTuningConfig& cfg);

/// `runtime_memory_from_ffi`: NULL is the default configuration.
Result<config::RuntimeMemoryConfig> runtime_memory_from_ffi(const SedsRuntimeMemoryConfig* ptr);

// ---- util.rs ------------------------------------------------------------------

/// `view_to_packet`: an owned packet from a C view; `nullopt` (Rust
/// `Err(())`) when the type, endpoints or sender are invalid or inconsistent.
std::optional<Packet> view_to_packet(const SedsPacketView& view);

/// `write_str_to_buf`: query mode (NULL buf with 0 length) returns the
/// required size including the NUL; a too-small buffer gets a truncated,
/// NUL-terminated copy and the required size; success returns SEDS_OK (0).
/// A NULL buffer with nonzero length is SEDS_BAD_ARG.
int32_t write_str_to_buf(std::string_view s, char* buf, size_t buf_len);

/// Rust `str::from_utf8` over a C pointer/length (`nullopt` when not UTF-8).
/// `ptr` may be NULL only when `len` is 0.
std::optional<std::string_view> utf8_arg(const char* ptr, size_t len);

/// `slice::from_raw_parts(ptr, len)`: bytes `[ptr, ptr + len)`; `ptr` may be
/// NULL only when `len` is 0 (the pointer is kept, as Rust keeps it).
inline std::span<const uint8_t> byte_span(const void* ptr, size_t len) {
    return std::span<const uint8_t>(static_cast<const uint8_t*>(ptr), len);
}

/// Rust slices and empty `Vec`s never hand out a NULL pointer (an empty one
/// is a dangling, aligned, non-null address). Views handed to C keep that:
/// an empty field points at a static sentinel instead of NULL.
const void* empty_sentinel();
template <class T>
const T* nonnull(const T* p) {
    return p != nullptr ? p : static_cast<const T*>(empty_sentinel());
}

// ---- runtime.rs -----------------------------------------------------------------

/// `width_is_valid`.
constexpr bool width_is_valid(size_t width) {
    return width == 0 || width == 1 || width == 2 || width == 4 || width == 8 || width == 16;
}

/// `CNowMs`.
using CNowMs = SedsNowMsFn;

/// `clock_us`: the microsecond clock installed with `seds_set_clock_us`
/// (`None` when unset).
std::optional<uint64_t> clock_us();

/// `FfiClock`: calls back into C when present; a microsecond clock
/// installed with `seds_set_clock_us` takes precedence.
class FfiClock final : public router::Clock {
public:
    FfiClock(CNowMs cb, void* user) : cb(cb), user_addr(reinterpret_cast<uintptr_t>(user)) {}
    uint64_t now_ms() const override;
    uint64_t now_ns() const override;

    CNowMs cb;
    uintptr_t user_addr;
};

// ---- identity.rs --------------------------------------------------------------

/// `str_arg`: a counted UTF-8 argument (`""` for length 0); the error is the
/// status to return (SEDS_BAD_ARG for NULL with a length, or bad UTF-8).
router::Expected<std::string_view, int32_t> str_arg(const char* ptr, size_t len);

// ---- json.rs -------------------------------------------------------------------

std::string topology_snapshot_to_json(const discovery::TopologySnapshot& snap);
std::string client_stats_snapshot_to_json(const discovery::ClientStatsSnapshot& stats);
std::string runtime_stats_snapshot_to_json(const diagnostics::RuntimeStatsSnapshot& snap);
#if SEDSNET_FEATURE_STD
std::string destination_paths_to_json(std::span<const diagnostics::DestinationPathStats> rows);
#endif

}  // namespace sedsnet::c_api
