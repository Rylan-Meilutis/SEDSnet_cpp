// Shared helpers for the reliable-delivery router tests
// (tests/router/reliable_*.cpp): upstream's `StepClock`
// (src/tests/timeout_tests.rs), `zero_clock`, `packed_frame_type` and
// `count_packed_frames_of_type` (src/tests/mod.rs).
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "../unit/test_support.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace sedsnet::test::reliable {

using namespace sedsnet::router;

/// `StepClock`: returns the current time, then advances it by `step`.
class StepClock final : public Clock {
public:
    StepClock(uint64_t start, uint64_t step) : t_(start), step_(step) {}
    uint64_t now_ms() const override { return t_.fetch_add(step_, std::memory_order_relaxed); }

    /// `StepClock::new_box`.
    static std::unique_ptr<Clock> new_box(uint64_t start, uint64_t step) {
        return std::make_unique<StepClock>(start, step);
    }
    /// `StepClock::new_default_box`.
    static std::unique_ptr<Clock> new_default_box() { return new_box(0, 0); }

private:
    mutable std::atomic<uint64_t> t_;
    uint64_t step_;
};

/// A clock the test sets by hand (`Arc<AtomicU64>` clocks upstream).
class ManualClock final : public Clock {
public:
    explicit ManualClock(std::shared_ptr<std::atomic<uint64_t>> now) : now_(std::move(now)) {}
    uint64_t now_ms() const override { return now_->load(std::memory_order_relaxed); }

private:
    std::shared_ptr<std::atomic<uint64_t>> now_;
};

inline std::unique_ptr<Clock> zero_clock() {
    return make_fn_clock([] { return uint64_t{0}; });
}

inline std::unique_ptr<Clock> manual_clock(const std::shared_ptr<std::atomic<uint64_t>>& now) {
    return std::make_unique<ManualClock>(now);
}

/// `packed_frame_type`.
inline std::optional<DataType> packed_frame_type(std::span<const uint8_t> bytes) {
    auto env = wire_format::peek_envelope(bytes);
    if (env.is_err()) return std::nullopt;
    return env.value().ty;
}

/// `count_packed_frames_of_type`.
inline size_t count_packed_frames_of_type(const std::vector<std::vector<uint8_t>>& frames, DataType ty) {
    size_t n = 0;
    for (const auto& f : frames) {
        if (packed_frame_type(f) == std::optional<DataType>(ty)) ++n;
    }
    return n;
}

/// `Arc<[u8]>` from a byte list.
inline sedsnet::SharedSlice<uint8_t> bytes_of(std::span<const uint8_t> data) { return sedsnet::SharedSlice<uint8_t>::copy_from(data); }

/// `Arc<[u8]>` of `n` copies of `value`.
inline sedsnet::SharedSlice<uint8_t> filled(size_t n, uint8_t value) {
    std::vector<uint8_t> v(n, value);
    return sedsnet::SharedSlice<uint8_t>::from_vector(std::move(v));
}

/// The little-endian bytes of a `u64` (`to_le_bytes`).
inline sedsnet::SharedSlice<uint8_t> le_u64(uint64_t value) {
    std::vector<uint8_t> v(8);
    for (size_t i = 0; i < 8; ++i) v[i] = static_cast<uint8_t>(value >> (8 * i));
    return sedsnet::SharedSlice<uint8_t>::from_vector(std::move(v));
}

/// Upstream's `#[cfg(test)] Router::send_reliable_to_side_with_progress`.
inline Result<void> send_reliable_to_side_with_progress(const Router& router, RouterSideId side, RouterItem data,
                                                        bool relayed, bool& admitted) {
    SEDS_TRY_ASSIGN(SideTxAdmission admission, router.admit_side_tx(side));
    return router.send_reliable_to_admitted_side_with_service(admission, std::move(data), relayed, admitted,
                                                              EgressService{});
}

/// Upstream's `#[cfg(test)] Router::send_reliable_to_side`.
inline Result<void> send_reliable_to_side(const Router& router, RouterSideId side, RouterItem data, bool relayed) {
    bool admitted = false;
    return send_reliable_to_side_with_progress(router, side, std::move(data), relayed, admitted);
}

/// Upstream's `#[cfg(test)] Router::process_reliable_timeouts`.
inline Result<void> process_reliable_timeouts(const Router& router) {
    return router.process_reliable_timeouts_at(router.clock->now_ms());
}

}  // namespace sedsnet::test::reliable
