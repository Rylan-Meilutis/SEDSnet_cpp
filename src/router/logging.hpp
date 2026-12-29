// Port of the items of src/router/logging.rs: little-endian value encoding
// for typed logging, error payloads and trace switches. Bodies are in
// router/logging.cpp (`encode_slice_le` and `log_raw_with_origin` are
// generic over `LeBytes`: define them here or explicitly instantiate them
// in router/logging.cpp).
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "i128_ops.hpp"
#include "macros.hpp"
#include "packet.hpp"
#include "router/common.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

/// `trait LeBytes` (`impl_letype_num!` for u8..u128, i8..i128, f32, f64): a
/// type trait giving `WIDTH`; encoding is `write_le` / `read_le` from
/// macros.hpp's little-endian helpers.
template <class T>
struct LeBytes {
    static constexpr size_t WIDTH = le_width_v<T>;
};

#if SEDSNET_TEST_HOOKS
/// Test-only `LeBytes` impls of upstream src/tests/queued_schema_identity_tests.rs
/// (`BadWidth`: `WIDTH = 0`; `HugeWidth`: `WIDTH = usize::MAX`). Their
/// `write_le` is `unreachable!()`; `log_raw_with_origin` is instantiated
/// for them in router/logging.cpp.
struct TestLeBytesBadWidth {};
struct TestLeBytesHugeWidth {};
template <>
struct LeBytes<TestLeBytesBadWidth> {
    static constexpr size_t WIDTH = 0;
};
template <>
struct LeBytes<TestLeBytesHugeWidth> {
    static constexpr size_t WIDTH = SIZE_MAX;
};
#endif

/// `encode_slice_le` (`pub(crate)`).
template <class T>
sedsnet::SharedSlice<uint8_t> encode_slice_le(std::span<const T> data);

/// `make_error_payload`.
SharedBytes make_error_payload(std::string_view msg);

/// `log_raw_with_origin`: build a packet of `data` and hand it to
/// `tx_function`.
template <class T>
Result<void> log_raw_with_origin(SharedStr sender, DataType ty, std::span<const T> data, uint64_t timestamp,
                                 DynFnMut<std::optional<wire_format::ReliableOrigin>()> origin,
                                 DynFnMut<Result<void>(Packet)> tx_function);

#if SEDSNET_FEATURE_STD
/// `reliable_trace_enabled` (reads `SEDSNET_TRACE_RELIABLE` once).
bool reliable_trace_enabled();
#endif

/// `fallback_stdout`.
void fallback_stdout(std::string_view msg);

}  // namespace sedsnet::router
