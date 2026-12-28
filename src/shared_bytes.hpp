// Port of src/shared_bytes.rs plus the C++ homes of Rust's shared
// immutable containers: `Arc<[T]>` (SharedSlice<T>), `Arc<[u8]>`
// (SharedBytes) and `Arc<str>` (SharedStr).
//
// TODO(compact-packet-store): upstream's `SharedBytes` becomes
// `SmallPayload<0>` (arena-parked bytes) with that feature; the arena
// (`packet_store::PacketStore`, `ParkedPayload`) is not ported yet, so the
// feature builds keep the default `Arc<[u8]>` representation.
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
        std::shared_ptr<T[]> owned(new T[items.size()]);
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
        std::shared_ptr<T[]> owned(new T[len]);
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

    /// `Arc::ptr_eq`: same allocation (two empty slices compare equal, as
    /// Rust's empty `Arc<[T]>` share one dangling pointer).
    bool ptr_eq(const SharedSlice& other) const {
        return ptr_.get() == other.ptr_.get() && len_ == other.len_;
    }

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
    std::shared_ptr<const T> ptr_;
    size_t len_ = 0;
};

/// `Arc<[u8]>`.
using SharedBytes = SharedSlice<uint8_t>;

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

    friend bool operator==(const SharedStr& a, const SharedStr& b) { return a.view() == b.view(); }
    friend bool operator==(const SharedStr& a, std::string_view b) { return a.view() == b; }
    friend bool operator==(const SharedStr& a, const char* b) { return a.view() == std::string_view(b); }
    friend auto operator<=>(const SharedStr& a, const SharedStr& b) { return a.view() <=> b.view(); }

private:
    SharedSlice<char> bytes_;
};

// ---------------------------------------------------------------------------
// shared_bytes.rs helpers
// ---------------------------------------------------------------------------

template <class T>
class Result;

/// `shared_bytes::same_owner`: immutable storage-owner identity.
inline bool same_owner(const SharedBytes& left, const SharedBytes& right) { return left.ptr_eq(right); }

/// `shared_bytes::equal_bytes`: bounded sequential comparison.
Result<bool> equal_bytes(const SharedBytes& left, const SharedBytes& right);

/// `shared_bytes::with_slice`: queue inspection without retaining a pin.
template <class F>
auto with_slice(const SharedBytes& bytes, F&& read) -> Result<decltype(read(std::span<const uint8_t>()))> {
    return read(bytes.span());
}

}  // namespace sedsnet
