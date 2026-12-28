// Port of the items of src/router/bound_control.rs: schema-bound network
// control receipt constants and `is_bound_network_control`. The `impl
// Router` methods are declared in router.hpp and implemented in
// router/bound_control.cpp.
#pragma once

#include <cstddef>

#include "../config.hpp"
#include "router/rust_sizes.hpp"

namespace sedsnet::router {

/// `CONTROL_RX_TAG_LOGICAL_BYTES`: `size_of::<u64>() +
/// size_of::<ControlRxMode>() + align_of::<u64>() - 1` (u64 alignment is 8
/// on every supported target, including ARM EABI).
inline constexpr size_t CONTROL_RX_TAG_LOGICAL_BYTES = 8 + rust_size::CONTROL_RX_MODE + 8 - 1;
/// `CONTROL_RX_ROW_LOGICAL_BYTES`: `size_of::<ReliableRxState>() +
/// size_of::<(RouterSideId, u32)>() + 2 * size_of::<usize>()`.
inline constexpr size_t CONTROL_RX_ROW_LOGICAL_BYTES =
    rust_size::RELIABLE_RX_STATE + rust_size::SIDE_U32 + 2 * rust_size::USIZE;

/// `is_bound_network_control` (a `const fn` predicate).
inline bool is_bound_network_control(DataType ty) {
    return ty == DataType::DISCOVERY_SCHEMA || ty == DataType::MANAGED_VARIABLE_REQUEST;
}

}  // namespace sedsnet::router
