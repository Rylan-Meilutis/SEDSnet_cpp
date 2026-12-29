// Port of upstream tests/memory_pressure.rs: the `CountingAllocator`
// `#[global_allocator]` state. counting_allocator.cpp replaces every
// `operator new` / `operator delete` of this executable with it.
//
// Every counter is thread-local, as upstream: a counter reading `nullopt`
// is off; a test switches one on (`ALLOCATION_COUNT = 0`, upstream
// `count.set(Some(0))`) around the code it measures and takes it back
// (`take(ALLOCATION_COUNT)`, upstream `count.replace(None).unwrap()`).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#if SEDSNET_FEATURE_STD
namespace memory_pressure {

/// Bytes allocated minus bytes freed while on.
inline constinit thread_local std::optional<std::ptrdiff_t> LIVE_ALLOCATION_DELTA = std::nullopt;
/// Highest value `LIVE_ALLOCATION_DELTA` reached (only rises while it is on).
inline constinit thread_local std::ptrdiff_t PEAK_ALLOCATION_DELTA = 0;
/// Largest single allocation while on.
inline constinit thread_local std::optional<size_t> MAX_ALLOCATION = std::nullopt;
/// Number of allocations while on.
inline constinit thread_local std::optional<size_t> ALLOCATION_COUNT = std::nullopt;
/// While set, every allocation of at least this many bytes is refused
/// (a fragmented pool: small objects fit, a large contiguous ring does not).
inline constinit thread_local std::optional<size_t> REFUSE_CONTIGUOUS = std::nullopt;
/// Allocations refused by `REFUSE_CONTIGUOUS`.
inline constinit thread_local size_t CONTIGUOUS_REFUSALS = 0;

/// `cell.replace(None).unwrap()`.
template <class T>
T take(std::optional<T>& cell) {
    std::optional<T> old = std::exchange(cell, std::nullopt);
    if (!old) __builtin_trap();
    return *old;
}

}  // namespace memory_pressure
#endif
