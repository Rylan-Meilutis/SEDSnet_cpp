// Port of src/lock.rs: the `RouterMutex` abstraction and reentry gates.
//
// std builds wrap `std::mutex` (C++ mutexes are never poisoned, so the
// upstream "RouterMutex poisoned" panic has no equivalent). Embedded builds
// delegate to the application's `telemetry_lock` / `telemetry_unlock`.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#if SEDSNET_FEATURE_STD
#include <mutex>
#endif

#if !SEDSNET_FEATURE_STD
extern "C" {
void telemetry_lock(void);
void telemetry_unlock(void);
}
#endif

namespace sedsnet::lock {

/// `ReentryGate`.
class ReentryGate {
public:
    constexpr ReentryGate() = default;

#if !SEDSNET_FEATURE_STD
    /// `ReentryGuard`: releases the gate when destroyed.
    class Guard {
    public:
        explicit Guard(std::atomic<bool>* busy) : busy_(busy) {}
        Guard(Guard&& o) noexcept : busy_(std::exchange(o.busy_, nullptr)) {}
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard& operator=(Guard&&) = delete;
        ~Guard() {
            if (busy_ != nullptr) busy_->store(false, std::memory_order_release);
        }

    private:
        std::atomic<bool>* busy_;
    };

    /// `try_enter`.
    std::optional<Guard> try_enter() {
        bool expected = false;
        if (!busy_.compare_exchange_strong(expected, true, std::memory_order_acquire, std::memory_order_relaxed)) {
            return std::nullopt;
        }
        return std::optional<Guard>(std::in_place, &busy_);
    }
#endif

    bool is_active() const { return busy_.load(std::memory_order_acquire); }

    std::atomic<bool>& busy_flag() { return busy_; }

private:
    std::atomic<bool> busy_{false};
};

#if SEDSNET_FEATURE_STD
/// `ActiveSideTxGuard`.
class ActiveSideTxGuard {
public:
    ActiveSideTxGuard(std::shared_ptr<ReentryGate> gate, std::atomic<size_t>* activity)
        : gate_(std::move(gate)), activity_(activity) {}
    ActiveSideTxGuard(ActiveSideTxGuard&& o) noexcept
        : gate_(std::move(o.gate_)), activity_(std::exchange(o.activity_, nullptr)) {}
    ActiveSideTxGuard(const ActiveSideTxGuard&) = delete;
    ActiveSideTxGuard& operator=(const ActiveSideTxGuard&) = delete;
    ActiveSideTxGuard& operator=(ActiveSideTxGuard&&) = delete;
    ~ActiveSideTxGuard() {
        if (activity_ != nullptr) {
            gate_->busy_flag().store(false, std::memory_order_release);
            activity_->fetch_sub(1, std::memory_order_acq_rel);
        }
    }

private:
    std::shared_ptr<ReentryGate> gate_;
    std::atomic<size_t>* activity_;
};

/// `SideTxActivity`.
class SideTxActivity {
public:
    std::optional<ActiveSideTxGuard> try_enter(std::shared_ptr<ReentryGate> gate) {
        bool expected = false;
        if (!gate->busy_flag().compare_exchange_strong(expected, true, std::memory_order_acquire,
                                                       std::memory_order_relaxed)) {
            return std::nullopt;
        }
        count_.fetch_add(1, std::memory_order_acq_rel);
        return std::optional<ActiveSideTxGuard>(std::in_place, std::move(gate), &count_);
    }
    bool is_active() const { return count_.load(std::memory_order_acquire) != 0; }

private:
    std::atomic<size_t> count_{0};
};
#endif

/// `RouterMutex<T>`.
template <class T>
class RouterMutex {
public:
    /// `RouterMutexGuard`: dereferences to the protected value.
    class Guard {
    public:
        Guard(Guard&& o) noexcept : m_(std::exchange(o.m_, nullptr)) {
#if SEDSNET_FEATURE_STD
            lk_ = std::move(o.lk_);
#endif
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard& operator=(Guard&&) = delete;
        ~Guard() {
#if !SEDSNET_FEATURE_STD
            if (m_ != nullptr) telemetry_unlock();
#endif
        }
        T& operator*() const { return m_->value_; }
        T* operator->() const { return &m_->value_; }
        T& get() const { return m_->value_; }

    private:
        friend class RouterMutex;
#if SEDSNET_FEATURE_STD
        Guard(RouterMutex* m, std::unique_lock<std::mutex> lk) : m_(m), lk_(std::move(lk)) {}
        RouterMutex* m_;
        std::unique_lock<std::mutex> lk_;
#else
        explicit Guard(RouterMutex* m) : m_(m) {}
        RouterMutex* m_;
#endif
    };

    RouterMutex() = default;
    explicit RouterMutex(T v) : value_(std::move(v)) {}
    /// Builds the protected value in place (no move of a large `T`).
    template <class... A>
    explicit RouterMutex(std::in_place_t, A&&... args) : value_(std::forward<A>(args)...) {}
    /// `Mutex::get_mut`: exclusive access through `&mut self`, no lock.
    T& get_mut() { return value_; }
    /// `RouterMutex::constant`.
    static RouterMutex constant(T v) { return RouterMutex(std::move(v)); }

    RouterMutex(const RouterMutex& other) : value_(other.lock().get()) {}  // `Clone`
    RouterMutex& operator=(const RouterMutex&) = delete;

    /// `lock`.
    Guard lock() const {
        auto* self = const_cast<RouterMutex*>(this);
#if SEDSNET_FEATURE_STD
        return Guard(self, std::unique_lock<std::mutex>(self->mutex_));
#else
        telemetry_lock();
        return Guard(self);
#endif
    }

#if SEDSNET_FEATURE_STD
    /// `try_lock` (std only).
    std::optional<Guard> try_lock() const {
        auto* self = const_cast<RouterMutex*>(this);
        std::unique_lock<std::mutex> lk(self->mutex_, std::try_to_lock);
        if (!lk.owns_lock()) return std::nullopt;
        return std::optional<Guard>(Guard(self, std::move(lk)));
    }
#endif

private:
#if SEDSNET_FEATURE_STD
    std::mutex mutex_;
#endif
    T value_{};
};

}  // namespace sedsnet::lock
