// Test-only instrumentation points that upstream compiles into the router
// under `#[cfg(all(test, feature = "std"))]`. The shipped library never has
// them (SEDSNET_TEST_HOOKS is only set for the test-hook build).
#pragma once

#include "router.hpp"

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD

#include <atomic>
#include <cstddef>

namespace sedsnet::router {

/// `reliable_state.rs`: `LOCAL_ADMISSION_CHECKS`, bumped by every
/// `ReliableLocalAdmissionGuard::check_locked` on this thread.
inline thread_local size_t LOCAL_ADMISSION_CHECKS = 0;

/// The calls upstream's router makes into the test module
/// `src/tests/managed_order_side_gate_causal.rs`. Each slot is empty until a
/// test installs its implementation; an empty slot is a no-op, as upstream's
/// functions are when no audit (or pause) targets the router.
namespace managed_order_side_gate_causal {

/// `observe(r, phase, value)`: the library passes the phase only; the lazy
/// detail value of upstream is trace-only and never asserted.
using ObserveFn = void (*)(const Router& r, const char* phase);
/// `after_tail_guard(r, data, from_queue, ignore_local)`.
using AfterTailGuardFn = void (*)(const Router& r, const RouterItem& data, bool from_queue, bool ignore_local);
/// `before_local_expiry` / `before_local_child_dispatch` /
/// `before_local_group_accounting(r, claim)`.
using ClaimFn = void (*)(const Router& r, TxClaim claim);

inline std::atomic<ObserveFn> OBSERVE{nullptr};
inline std::atomic<AfterTailGuardFn> AFTER_TAIL_GUARD{nullptr};
inline std::atomic<ClaimFn> BEFORE_LOCAL_EXPIRY{nullptr};
inline std::atomic<ClaimFn> BEFORE_LOCAL_CHILD_DISPATCH{nullptr};
inline std::atomic<ClaimFn> BEFORE_LOCAL_GROUP_ACCOUNTING{nullptr};

inline void observe(const Router& r, const char* phase) {
    if (ObserveFn f = OBSERVE.load(std::memory_order_acquire)) f(r, phase);
}
inline void after_tail_guard(const Router& r, const RouterItem& data, bool from_queue, bool ignore_local) {
    if (AfterTailGuardFn f = AFTER_TAIL_GUARD.load(std::memory_order_acquire)) f(r, data, from_queue, ignore_local);
}
inline void before_local_expiry(const Router& r, TxClaim claim) {
    if (ClaimFn f = BEFORE_LOCAL_EXPIRY.load(std::memory_order_acquire)) f(r, claim);
}
inline void before_local_child_dispatch(const Router& r, TxClaim claim) {
    if (ClaimFn f = BEFORE_LOCAL_CHILD_DISPATCH.load(std::memory_order_acquire)) f(r, claim);
}
inline void before_local_group_accounting(const Router& r, TxClaim claim) {
    if (ClaimFn f = BEFORE_LOCAL_GROUP_ACCOUNTING.load(std::memory_order_acquire)) f(r, claim);
}

}  // namespace managed_order_side_gate_causal
}  // namespace sedsnet::router

#endif
