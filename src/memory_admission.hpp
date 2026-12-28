// Port of src/memory_admission.rs: optional allocator-headroom admission.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "config/ids.hpp"
#include "error.hpp"
#include "message_meta.hpp"

namespace sedsnet::memory_admission {

/// `MemoryAdmissionProbe` (C ABI `SedsMemoryAdmissionProbe`).
using MemoryAdmissionProbe = bool (*)(size_t, size_t);
/// `MemoryAdmissionProbeV2` (C ABI `SedsMemoryAdmissionProbeV2`).
using MemoryAdmissionProbeV2 = bool (*)(size_t, size_t, uint32_t);

inline constexpr uint32_t WORK_GENERAL = 0;
inline constexpr uint32_t WORK_CACHED_TRANSIT = 1;
inline constexpr uint32_t WORK_SMALL_PROTECTED = 2;

/// `set_probe` (`nullptr` disables).
void set_probe(MemoryAdmissionProbe probe);
/// `set_probe_v2` (replaces the legacy probe).
void set_probe_v2(MemoryAdmissionProbeV2 probe);
bool supports_work_kinds();
bool has_probe();
/// `rejected_operations`.
size_t rejected_operations();

Result<void> check(size_t additional_bytes, size_t largest_allocation);
Result<void> check_cached_transit(size_t len);
Result<void> check_receive(std::span<const uint8_t> bytes);
Result<void> check_receive_with_role(std::span<const uint8_t> bytes, bool managed);
bool protected_discovery_request_shape(DataType ty, bool empty, bool discovery_only, size_t owners,
                                       std::optional<MessageElement> shape);
bool protected_control_shape(DataType ty, size_t endpoints, size_t owners, std::optional<MessageElement> shape,
                             bool reliable, bool managed);
Result<void> check_small_protected_decode(size_t len);
Result<void> check_compact_reconstruction(size_t len, bool ack);
Result<void> check_retained_fragment(std::span<const uint8_t> bytes, std::optional<size_t> retained);
Result<void> check_frame(size_t len, bool ack);

/// `allow_drain`: a refused background operation (`Io("memory pressure")`)
/// becomes `Ok(T::default())`.
template <class T>
Result<T> allow_drain(Result<T> result) {
    if (result.is_err() && result.error().is(TelemetryError::Kind::Io, "memory pressure")) return T{};
    return result;
}
inline Result<void> allow_drain(Result<void> result) {
    if (result.is_err() && result.error().is(TelemetryError::Kind::Io, "memory pressure")) return Ok();
    return result;
}

}  // namespace sedsnet::memory_admission
