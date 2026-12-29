// Type-independent storage of SmallMap / SmallSet (see small_map.hpp).
#include "small_map.hpp"

#include <cstring>

namespace sedsnet {

namespace {
// Rust's `RawVec::MIN_NON_ZERO_CAP`.
size_t min_non_zero_cap(size_t elem) {
    if (elem == 1) return 8;
    if (elem <= 1024) return 4;
    return 1;
}

// Moves `n` elements from `src` to `dst` (ranges may overlap).
void move_elems(char* dst, char* src, size_t n, size_t elem, small_map_detail::RelocFn reloc) {
    if (n == 0 || dst == src) return;
    if (reloc == nullptr) {
        std::memmove(dst, src, n * elem);
    } else if (dst < src) {
        for (size_t i = 0; i < n; ++i) reloc(dst + i * elem, src + i * elem);
    } else {
        for (size_t i = n; i-- > 0;) reloc(dst + i * elem, src + i * elem);
    }
}
}  // namespace

void* SortedVecBase::open_gap(size_t index, size_t elem, small_map_detail::RelocFn reloc) {
    char* data = static_cast<char*>(data_);
    const size_t len = len_;
    if (len == cap_) {
        // `Vec::insert` -> `grow_amortized(len, 1)`.
        size_t cap = cap_ * 2;
        if (cap < len + 1) cap = len + 1;
        if (cap < min_non_zero_cap(elem)) cap = min_non_zero_cap(elem);
        char* fresh = static_cast<char*>(::operator new(cap * elem));
        move_elems(fresh, data, index, elem, reloc);
        move_elems(fresh + (index + 1) * elem, data + index * elem, len - index, elem, reloc);
        if (data != nullptr) ::operator delete(data);
        data_ = fresh;
        cap_ = static_cast<uint32_t>(cap);
        data = fresh;
    } else {
        move_elems(data + (index + 1) * elem, data + index * elem, len - index, elem, reloc);
    }
    len_ = static_cast<uint32_t>(len + 1);
    return data + index * elem;
}

void SortedVecBase::close_gaps(size_t index, size_t count, size_t elem, small_map_detail::RelocFn reloc) {
    char* data = static_cast<char*>(data_);
    move_elems(data + index * elem, data + (index + count) * elem, len_ - index - count, elem, reloc);
    len_ = static_cast<uint32_t>(len_ - count);
    // Upstream clears (and so frees) a table that becomes empty.
    if (len_ == 0) release();
}

void SortedVecBase::close_gap(size_t index, size_t elem, small_map_detail::RelocFn reloc) {
    close_gaps(index, 1, elem, reloc);
}

void SortedVecBase::truncate_destroyed(size_t len) {
    len_ = static_cast<uint32_t>(len);
    if (len_ == 0) release();
}

void SortedVecBase::allocate_exact(size_t cap, size_t elem) {
    data_ = ::operator new(cap * elem);
    cap_ = static_cast<uint32_t>(cap);
}

void SortedVecBase::release() {
    if (data_ != nullptr) ::operator delete(data_);
    data_ = nullptr;
    len_ = 0;
    cap_ = 0;
}

}  // namespace sedsnet
