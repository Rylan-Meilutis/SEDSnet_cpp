// Port of the crate-root items of src/lib.rs: schema-derived global
// constants, `RouteSelectionMode` and the enum conversion helpers.
#pragma once

#include <cstdint>
#include <optional>

#include "config.hpp"

namespace sedsnet {

/// `MAX_VALUE_DATA_ENDPOINT`.
inline constexpr uint32_t MAX_VALUE_DATA_ENDPOINT = 255;
/// `MAX_VALUE_DATA_TYPE`.
inline constexpr uint32_t MAX_VALUE_DATA_TYPE = 4095;
/// `MAX_VALUE_ROUTE_SELECTION_MODE`.
inline constexpr int32_t MAX_VALUE_ROUTE_SELECTION_MODE = 2;

/// `current_max_endpoint_id`.
inline uint32_t current_max_endpoint_id() { return config::max_endpoint_id(); }
/// `current_max_data_type_id`.
inline uint32_t current_max_data_type_id() { return config::max_data_type_id(); }

/// `RouteSelectionMode` (`#[repr(i32)]`).
enum class RouteSelectionMode : int32_t {
    Fanout = 0,
    Weighted = 1,
    Failover = 2,
};

/// `try_enum_from_i32::<RouteSelectionMode>`.
inline std::optional<RouteSelectionMode> route_selection_mode_from_i32(int32_t x) {
    if (x < 0 || x > 2) return std::nullopt;
    return static_cast<RouteSelectionMode>(x);
}
/// `try_enum_from_u32::<DataType>` (`DataType::try_from_u32`).
inline std::optional<DataType> data_type_from_u32(uint32_t x) { return DataType::try_from_u32(x); }
/// `try_enum_from_u32::<DataEndpoint>`.
inline std::optional<DataEndpoint> data_endpoint_from_u32(uint32_t x) { return DataEndpoint::try_from_u32(x); }

}  // namespace sedsnet
