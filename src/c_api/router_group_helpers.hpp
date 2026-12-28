// The shared C API helpers under the names the router group of the C ABI
// (src/c_api/{router,sides,queues,timesync,timesync_sources,managed,p2p}.cpp)
// uses. Every item is the shared helper of src/c_api.hpp (ports of
// src/c_api/{types,util,runtime,identity}.rs); only `str_arg` keeps its
// pair-shaped return here.
#pragma once

#include <optional>
#include <string_view>
#include <utility>

#include "../c_api.hpp"

namespace sedsnet::c_api::router_group {

/// `SedsResult::SedsOk` through `status_from_result_code`.
inline constexpr int32_t SEDS_OK_CODE = 0;

using c_api::dtype_from_u32;
using c_api::ok_or_status;
using c_api::route_selection_mode_from_i32;
using c_api::runtime_memory_from_ffi;
using c_api::side_callback_result;
using c_api::side_transport_profile_from_code;
using c_api::status_from_err;
using c_api::utf8_arg;
using c_api::view_to_packet;
#if SEDSNET_FEATURE_TIMESYNC
using c_api::write_network_time;
#endif
using c_api::CNowMs;
using c_api::FfiClock;

/// `int32_t` status -> the header's `SedsResult` return type.
inline SedsResult as_result(int32_t code) { return c_api::as_seds_result(code); }

/// identity.rs `str_arg`: `{""; OK}` for `len == 0`; `{nullopt; BadArg
/// status}` for NULL or invalid UTF-8.
inline std::pair<std::optional<std::string_view>, int32_t> str_arg(const char* ptr_in, size_t len) {
    auto r = c_api::str_arg(ptr_in, len);
    if (r.is_err()) return {std::nullopt, r.error()};
    return {r.value(), SEDS_OK_CODE};
}

}  // namespace sedsnet::c_api::router_group
