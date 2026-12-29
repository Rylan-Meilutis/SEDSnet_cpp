// C++ home of Rust's `alloc::collections::VecDeque<T>` for the ports whose
// behaviour depends on its exact capacity (queue.rs: fixed rings, growth by
// `try_reserve_exact`, fallible lane growth). C++-only helper; no upstream
// file.
//
// Mirrors the Rust 1.9x implementation: a ring buffer `buf[cap]` with a head
// index and length; `try_reserve_exact` grows to exactly `len + additional`,
// amortized growth doubles with Rust's `MIN_NON_ZERO_CAP` floor, growth
// relocates the wrapped part like `handle_capacity_increase`, and
// `insert`/`remove` shift the shorter side like upstream (so `as_slices`
// splits where Rust's would). Allocation is fallible (`std::nothrow`);
// the infallible growth paths (`push_*` / `insert` on a full ring) abort on
// allocation failure as Rust's `handle_alloc_error` does.
#pragma once

#include <cstddef>
#include "platform.hpp"
#include <cstdint>
#include <cstdlib>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

namespace sedsnet {

template <class T>
class VecDeque {
public:
    VecDeque() = default;
    ~VecDeque() {
        clear();
        deallocate(buf_);
    }

    /// `VecDeque::with_capacity` (exact; aborts on allocation failure).
    static VecDeque with_capacity(size_t cap) {
        VecDeque out;
        if (cap != 0 && !out.try_reserve_exact(cap)) SEDSNET_PANIC("memory allocation failed");
        return out;
    }

    /// `Clone`: a new deque with capacity `len` holding copies.
    VecDeque(const VecDeque& other) {
        if (other.len_ != 0) {
            if (!try_reserve_exact(other.len_)) SEDSNET_PANIC("memory allocation failed");
            for (size_t i = 0; i < other.len_; ++i) push_back(other[i]);
        }
    }
    VecDeque& operator=(const VecDeque& other) {
        if (this != &other) {
            VecDeque copy(other);
            swap(copy);
        }
        return *this;
    }
    VecDeque(VecDeque&& other) noexcept
        : buf_(std::exchange(other.buf_, nullptr)),
          cap_(std::exchange(other.cap_, 0)),
          head_(std::exchange(other.head_, 0)),
          len_(std::exchange(other.len_, 0)) {}
    VecDeque& operator=(VecDeque&& other) noexcept {
        if (this != &other) {
            VecDeque tmp(std::move(other));
            swap(tmp);
        }
        return *this;
    }
    void swap(VecDeque& other) noexcept {
        std::swap(buf_, other.buf_);
        std::swap(cap_, other.cap_);
        std::swap(head_, other.head_);
        std::swap(len_, other.len_);
    }

    size_t capacity() const { return cap_; }
    size_t len() const { return len_; }
    size_t size() const { return len_; }
    bool is_empty() const { return len_ == 0; }
    bool empty() const { return len_ == 0; }

    /// `try_reserve_exact`: capacity becomes exactly `len + additional` when
    /// it is smaller. `false` on overflow or allocation failure.
    bool try_reserve_exact(size_t additional) {
        if (additional > SIZE_MAX - len_) return false;
        size_t new_cap = len_ + additional;
        if (cap_ >= new_cap) return true;
        return grow_to(new_cap);
    }

    /// `try_reserve`: amortized growth (`max(2 * cap, len + additional)`,
    /// at least `MIN_NON_ZERO_CAP`).
    bool try_reserve(size_t additional) {
        if (cap_ - len_ >= additional) return true;
        if (additional > SIZE_MAX - len_) return false;
        return grow_to(amortized(len_ + additional));
    }

    T* front() { return len_ == 0 ? nullptr : &buf_[head_]; }
    const T* front() const { return len_ == 0 ? nullptr : &buf_[head_]; }
    T* back() { return len_ == 0 ? nullptr : &buf_[phys(len_ - 1)]; }
    const T* back() const { return len_ == 0 ? nullptr : &buf_[phys(len_ - 1)]; }
    T* get(size_t i) { return i < len_ ? &buf_[phys(i)] : nullptr; }
    const T* get(size_t i) const { return i < len_ ? &buf_[phys(i)] : nullptr; }
    T& operator[](size_t i) { return buf_[phys(i)]; }
    const T& operator[](size_t i) const { return buf_[phys(i)]; }

    void push_back(T value) {
        if (len_ == cap_) grow_one();
        ::new (static_cast<void*>(&buf_[phys(len_)])) T(std::move(value));
        ++len_;
    }
    void push_front(T value) {
        if (len_ == cap_) grow_one();
        head_ = wrap_sub(head_, 1);
        ::new (static_cast<void*>(&buf_[head_])) T(std::move(value));
        ++len_;
    }
    std::optional<T> pop_front() {
        if (len_ == 0) return std::nullopt;
        T* slot = &buf_[head_];
        std::optional<T> out(std::move(*slot));
        slot->~T();
        head_ = phys(1);
        --len_;
        return out;
    }
    std::optional<T> pop_back() {
        if (len_ == 0) return std::nullopt;
        --len_;
        T* slot = &buf_[phys(len_)];
        std::optional<T> out(std::move(*slot));
        slot->~T();
        return out;
    }

    /// `insert`: `index <= len` (Rust panics otherwise; here it aborts).
    void insert(size_t index, T value) {
        if (index > len_) SEDSNET_PANIC("index out of bounds");
        if (len_ == cap_) grow_one();
        size_t k = len_ - index;
        if (k < index) {
            // Shift the back part right by one.
            for (size_t i = len_; i > index; --i) relocate(phys(i - 1), phys(i));
            ::new (static_cast<void*>(&buf_[phys(index)])) T(std::move(value));
        } else {
            // Shift the front part left by one (the head moves back).
            head_ = wrap_sub(head_, 1);
            for (size_t i = 0; i < index; ++i) relocate(phys(i + 1), phys(i));
            ::new (static_cast<void*>(&buf_[phys(index)])) T(std::move(value));
        }
        ++len_;
    }

    /// `remove`: `None` when `index >= len`.
    std::optional<T> remove(size_t index) {
        if (index >= len_) return std::nullopt;
        T* slot = &buf_[phys(index)];
        std::optional<T> out(std::move(*slot));
        slot->~T();
        size_t k = len_ - index - 1;
        if (k < index) {
            for (size_t i = index; i + 1 < len_; ++i) relocate(phys(i + 1), phys(i));
        } else {
            for (size_t i = index; i > 0; --i) relocate(phys(i - 1), phys(i));
            head_ = phys(1);
        }
        --len_;
        return out;
    }

    void clear() {
        for (size_t i = 0; i < len_; ++i) buf_[phys(i)].~T();
        len_ = 0;
        head_ = 0;
    }

    /// `resize(new_len, value)` (grows with `push_back`).
    void resize(size_t new_len, const T& value) {
        while (len_ > new_len) (void)pop_back();
        while (len_ < new_len) push_back(value);
    }

    /// `as_slices`: the two contiguous runs in queue order.
    std::pair<std::span<T>, std::span<T>> as_slices() {
        if (len_ == 0) return {std::span<T>(), std::span<T>()};
        size_t first = std::min(len_, cap_ - head_);
        return {std::span<T>(buf_ + head_, first), std::span<T>(buf_, len_ - first)};
    }
    std::pair<std::span<const T>, std::span<const T>> as_slices() const {
        if (len_ == 0) return {std::span<const T>(), std::span<const T>()};
        size_t first = std::min(len_, cap_ - head_);
        return {std::span<const T>(buf_ + head_, first), std::span<const T>(buf_, len_ - first)};
    }

    /// `partition_point` with Rust's exact probe sequence: the back run when
    /// its first element satisfies `pred`, else the front run, each by
    /// `slice::binary_search_by`.
    template <class P>
    size_t partition_point(P&& pred) const {
        auto [front_run, back_run] = as_slices();
        if (!back_run.empty() && pred(back_run[0])) return slice_partition_point(back_run, pred) + front_run.size();
        return slice_partition_point(front_run, pred);
    }

    template <class Self, class Ref>
    class Iter {
    public:
        using difference_type = std::ptrdiff_t;
        using value_type = std::remove_cv_t<std::remove_reference_t<Ref>>;
        Iter() = default;
        Iter(Self* d, size_t i) : d_(d), i_(i) {}
        Ref operator*() const { return (*d_)[i_]; }
        auto* operator->() const { return &(*d_)[i_]; }
        Iter& operator++() {
            ++i_;
            return *this;
        }
        Iter operator++(int) {
            Iter t = *this;
            ++i_;
            return t;
        }
        Iter& operator--() {
            --i_;
            return *this;
        }
        bool operator==(const Iter& o) const { return i_ == o.i_; }
        size_t index() const { return i_; }

    private:
        Self* d_ = nullptr;
        size_t i_ = 0;
    };
    using iterator = Iter<VecDeque, T&>;
    using const_iterator = Iter<const VecDeque, const T&>;
    iterator begin() { return iterator(this, 0); }
    iterator end() { return iterator(this, len_); }
    const_iterator begin() const { return const_iterator(this, 0); }
    const_iterator end() const { return const_iterator(this, len_); }

private:
    static constexpr size_t MIN_NON_ZERO_CAP = sizeof(T) == 1 ? 8 : (sizeof(T) <= 1024 ? 4 : 1);

    size_t phys(size_t logical) const {
        size_t p = head_ + logical;
        return p >= cap_ ? p - cap_ : p;
    }
    size_t wrap_sub(size_t idx, size_t sub) const { return idx >= sub ? idx - sub : idx + cap_ - sub; }

    void relocate(size_t from, size_t to) {
        ::new (static_cast<void*>(&buf_[to])) T(std::move(buf_[from]));
        buf_[from].~T();
    }

    size_t amortized(size_t required) const {
        size_t cap = cap_ > SIZE_MAX / 2 ? SIZE_MAX : cap_ * 2;
        if (cap < required) cap = required;
        if (cap < MIN_NON_ZERO_CAP) cap = MIN_NON_ZERO_CAP;
        return cap;
    }
    void grow_one() {
        if (!grow_to(amortized(cap_ + 1))) SEDSNET_PANIC("memory allocation failed");
    }

    static T* allocate(size_t n) {
        if (n > SIZE_MAX / sizeof(T)) return nullptr;
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            return static_cast<T*>(::operator new(n * sizeof(T), std::align_val_t(alignof(T)), std::nothrow));
        } else {
            return static_cast<T*>(::operator new(n * sizeof(T), std::nothrow));
        }
    }
    static void deallocate(T* p) {
        if (p == nullptr) return;
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            ::operator delete(p, std::align_val_t(alignof(T)));
        } else {
            ::operator delete(p);
        }
    }

    /// Reallocate to `new_cap` and lay the ring out as Rust's
    /// `handle_capacity_increase` does after `realloc`.
    bool grow_to(size_t new_cap) {
        T* fresh = allocate(new_cap);
        if (fresh == nullptr) return false;
        const size_t old_cap = cap_;
        size_t new_head = head_;
        // Case A: contiguous (head <= old_cap - len): positions unchanged.
        // Case B: copy the short tail run after old_cap.
        // Case C: move the head run to the end of the new buffer.
        int mode = 0;
        size_t head_len = 0;
        if (old_cap != 0 && head_ > old_cap - len_) {
            head_len = old_cap - head_;
            size_t tail_len = len_ - head_len;
            if (tail_len < head_len && tail_len <= new_cap - old_cap) {
                mode = 1;
            } else {
                mode = 2;
                new_head = new_cap - head_len;
            }
        }
        for (size_t i = 0; i < len_; ++i) {
            size_t p = phys(i);
            size_t q = p;
            if (mode == 1 && p < head_) q = p + old_cap;
            if (mode == 2 && p >= head_) q = p - head_ + new_head;
            ::new (static_cast<void*>(&fresh[q])) T(std::move(buf_[p]));
            buf_[p].~T();
        }
        deallocate(buf_);
        buf_ = fresh;
        cap_ = new_cap;
        head_ = new_head;
        return true;
    }

    template <class S, class P>
    static size_t slice_partition_point(S run, P& pred) {
        // `binary_search_by(|x| if pred(x) { Less } else { Greater })
        //     .unwrap_or_else(|i| i)`.
        size_t size = run.size();
        if (size == 0) return 0;
        size_t base = 0;
        while (size > 1) {
            size_t half = size / 2;
            size_t mid = base + half;
            bool less = pred(run[mid]);
            base = less ? mid : base;
            size -= half;
        }
        bool less = pred(run[base]);
        return base + (less ? 1 : 0);
    }

    T* buf_ = nullptr;
    size_t cap_ = 0;
    size_t head_ = 0;
    size_t len_ = 0;
};

}  // namespace sedsnet
