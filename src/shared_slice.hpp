// C++ homes of Rust's shared immutable containers: `Arc<[T]>`
// (SharedSlice<T>, so `Arc<[u8]>` is `SharedSlice<uint8_t>`) and `Arc<str>`
// (SharedStr). C++-only header (split out of shared_bytes.hpp so error.hpp
// can use SharedStr without depending on the packet arena).
//
// Upstream's `crate::SharedBytes` (`pub use shared_bytes::SharedBytes`,
// which becomes `SmallPayload<0>` under `compact-packet-store`) is
// `sedsnet::SharedBytes`, declared in shared_bytes.hpp.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sedsnet {

/// Immutable, reference-counted slice (`Arc<[T]>`). A default-constructed
/// slice is empty and owns nothing. `from_static` views data with static
/// lifetime without allocating (embedded `&'static [T]` metadata).
template <class T>
class SharedSlice {
public:
    SharedSlice() = default;

    /// `Arc::from(&[T])`: one allocation, elements copied.
    static SharedSlice copy_from(std::span<const T> items) {
        SharedSlice out;
        if (items.empty()) return out;
        std::shared_ptr<T[]> owned = allocate(items.size());
        std::copy(items.begin(), items.end(), owned.get());
        out.ptr_ = std::shared_ptr<const T>(owned, owned.get());
        out.len_ = items.size();
        return out;
    }
    static SharedSlice copy_from(std::initializer_list<T> items) {
        return copy_from(std::span<const T>(items.begin(), items.size()));
    }
    /// `Arc::from(Vec<T>)`.
    static SharedSlice from_vector(std::vector<T> items) {
        return copy_from(std::span<const T>(items.data(), items.size()));
    }
    /// A view of data with static storage duration (no ownership).
    static SharedSlice from_static(const T* data, size_t len) {
        SharedSlice out;
        if (len == 0) return out;
        out.ptr_ = std::shared_ptr<const T>(std::shared_ptr<const T>(), data);
        out.len_ = len;
        return out;
    }
    /// `Arc::<[T]>::new_uninit_slice(len)` followed by initialization through
    /// `fill(T* dst)`; the slice is exclusively owned until returned.
    template <class F>
    static SharedSlice build(size_t len, F&& fill) {
        SharedSlice out;
        if (len == 0) {
            return out;
        }
        std::shared_ptr<T[]> owned = allocate(len);
        fill(owned.get());
        out.ptr_ = std::shared_ptr<const T>(owned, owned.get());
        out.len_ = len;
        return out;
    }

    const T* data() const { return ptr_.get(); }
    size_t size() const { return len_; }
    size_t len() const { return len_; }
    bool empty() const { return len_ == 0; }
    bool is_empty() const { return len_ == 0; }
    const T& operator[](size_t i) const { return ptr_.get()[i]; }
    const T* begin() const { return ptr_.get(); }
    const T* end() const { return ptr_.get() + len_; }
    std::span<const T> span() const { return std::span<const T>(ptr_.get(), len_); }
    operator std::span<const T>() const { return span(); }  // NOLINT(google-explicit-constructor)
    std::vector<T> to_vec() const { return std::vector<T>(begin(), end()); }

#if SEDSNET_TEST_HOOKS
    /// `Arc::downgrade` (test-only: upstream tests hold a `Weak` to observe
    /// when the last owner drops).
    std::weak_ptr<const T> downgrade() const { return ptr_; }
#endif

    /// `Arc::ptr_eq`: same allocation (two empty slices compare equal, as
    /// Rust's empty `Arc<[T]>` share one dangling pointer).
    bool ptr_eq(const SharedSlice& other) const {
        return ptr_.get() == other.ptr_.get() && len_ == other.len_;
    }
    /// `Arc::strong_count` (0 for an empty slice, which owns nothing).
    long use_count() const { return ptr_.use_count(); }

    friend bool operator==(const SharedSlice& a, const SharedSlice& b) {
        return a.len_ == b.len_ && std::equal(a.begin(), a.end(), b.begin());
    }
    friend bool operator!=(const SharedSlice& a, const SharedSlice& b) { return !(a == b); }
    friend bool operator==(const SharedSlice& a, std::span<const T> b) {
        return a.len_ == b.size() && std::equal(a.begin(), a.end(), b.begin());
    }
    friend auto operator<=>(const SharedSlice& a, const SharedSlice& b) {
        return std::lexicographical_compare_three_way(a.begin(), a.end(), b.begin(), b.end());
    }

private:
    /// The elements and the reference counts in one allocation, as Rust's
    /// `Arc<[T]>` (`shared_ptr<T[]>(new T[n])` would take two).
    static std::shared_ptr<T[]> allocate(size_t len) {
#if defined(__cpp_lib_smart_ptr_for_overwrite) && __cpp_lib_smart_ptr_for_overwrite >= 202002L
        return std::make_shared_for_overwrite<T[]>(len);
#elif defined(__cpp_lib_shared_ptr_arrays) && __cpp_lib_shared_ptr_arrays >= 201707L
        return std::make_shared<T[]>(len);
#else
        return std::shared_ptr<T[]>(new T[len]);
#endif
    }

    std::shared_ptr<const T> ptr_;
    size_t len_ = 0;
};

/// `Arc<str>`: immutable shared UTF-8 text.
class SharedStr {
public:
    SharedStr() = default;
    SharedStr(std::string_view text) : bytes_(SharedSlice<char>::copy_from(std::span<const char>(text.data(), text.size()))) {}  // NOLINT
    SharedStr(const char* text) : SharedStr(std::string_view(text)) {}  // NOLINT
    SharedStr(const std::string& text) : SharedStr(std::string_view(text)) {}  // NOLINT
    /// A view of a string literal / static storage (no allocation).
    static SharedStr from_static(std::string_view text) {
        SharedStr out;
        out.bytes_ = SharedSlice<char>::from_static(text.data(), text.size());
        return out;
    }

    std::string_view view() const { return std::string_view(bytes_.data(), bytes_.size()); }
    operator std::string_view() const { return view(); }  // NOLINT(google-explicit-constructor)
    std::string to_string() const { return std::string(view()); }
    const char* data() const { return bytes_.data(); }
    size_t size() const { return bytes_.size(); }
    size_t len() const { return bytes_.size(); }
    bool empty() const { return bytes_.empty(); }
    bool ptr_eq(const SharedStr& other) const { return bytes_.ptr_eq(other.bytes_); }
    /// `Arc::strong_count`.
    long use_count() const { return bytes_.use_count(); }

    friend bool operator==(const SharedStr& a, const SharedStr& b) { return a.view() == b.view(); }
    friend bool operator==(const SharedStr& a, std::string_view b) { return a.view() == b; }
    friend bool operator==(const SharedStr& a, const char* b) { return a.view() == std::string_view(b); }
    friend auto operator<=>(const SharedStr& a, const SharedStr& b) { return a.view() <=> b.view(); }

private:
    SharedSlice<char> bytes_;
};

}  // namespace sedsnet
