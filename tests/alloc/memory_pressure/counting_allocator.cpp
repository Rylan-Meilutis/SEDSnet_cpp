// Port of upstream tests/memory_pressure.rs: `impl GlobalAlloc for
// CountingAllocator`, as replacements for every global `operator new` and
// `operator delete` of this executable (plain, array, nothrow, sized and
// aligned), so the library's allocations go through it as Rust's do.
//
// Rust's `dealloc` is told the layout; C++'s unsized `operator delete` is
// not, so each block carries its size in a header just before the pointer
// handed out (one alignment unit, so the result keeps its alignment).
#include "counting_allocator.hpp"

#if SEDSNET_FEATURE_STD
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>

namespace memory_pressure {
namespace {

constexpr size_t DEFAULT_ALIGN = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

/// `CountingAllocator::alloc`: counts, then refuses (null) or allocates.
void* counted_alloc(size_t size, size_t align) {
    if (LIVE_ALLOCATION_DELTA) {
        const std::ptrdiff_t current = *LIVE_ALLOCATION_DELTA + static_cast<std::ptrdiff_t>(size);
        LIVE_ALLOCATION_DELTA = current;
        PEAK_ALLOCATION_DELTA = std::max(PEAK_ALLOCATION_DELTA, current);
    }
    if (MAX_ALLOCATION) MAX_ALLOCATION = std::max(*MAX_ALLOCATION, size);
    if (ALLOCATION_COUNT) ALLOCATION_COUNT = *ALLOCATION_COUNT + 1;
    // Simulate a fragmented pool: small objects still fit, but a larger
    // contiguous queue ring does not. Return NULL instead of panicking.
    if (REFUSE_CONTIGUOUS && size >= *REFUSE_CONTIGUOUS) {
        ++CONTIGUOUS_REFUSALS;
        return nullptr;
    }
    align = std::max(align, DEFAULT_ALIGN);
    void* base = nullptr;
    if (align == DEFAULT_ALIGN) {
        base = std::malloc(align + size);
    } else if (posix_memalign(&base, align, align + size) != 0) {
        base = nullptr;
    }
    if (base == nullptr) return nullptr;
    auto* user = static_cast<unsigned char*>(base) + align;
    reinterpret_cast<size_t*>(user)[-1] = size;
    return user;
}

/// `CountingAllocator::dealloc`.
void counted_dealloc(void* ptr, size_t align) {
    if (ptr == nullptr) return;
    align = std::max(align, DEFAULT_ALIGN);
    auto* user = static_cast<unsigned char*>(ptr);
    const size_t size = reinterpret_cast<size_t*>(user)[-1];
    if (LIVE_ALLOCATION_DELTA) *LIVE_ALLOCATION_DELTA -= static_cast<std::ptrdiff_t>(size);
    std::free(user - align);
}

/// An infallible Rust allocation that gets null calls `handle_alloc_error`,
/// which aborts; the throwing `operator new` forms do the same.
void* infallible_alloc(size_t size, size_t align) {
    void* p = counted_alloc(size, align);
    if (p == nullptr) {
        std::fprintf(stderr, "memory allocation of %zu bytes failed\n", size);
        std::abort();
    }
    return p;
}

}  // namespace
}  // namespace memory_pressure

using memory_pressure::counted_alloc;
using memory_pressure::counted_dealloc;
using memory_pressure::DEFAULT_ALIGN;
using memory_pressure::infallible_alloc;

void* operator new(size_t size) { return infallible_alloc(size, DEFAULT_ALIGN); }
void* operator new[](size_t size) { return infallible_alloc(size, DEFAULT_ALIGN); }
void* operator new(size_t size, const std::nothrow_t&) noexcept { return counted_alloc(size, DEFAULT_ALIGN); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept { return counted_alloc(size, DEFAULT_ALIGN); }
void* operator new(size_t size, std::align_val_t align) { return infallible_alloc(size, static_cast<size_t>(align)); }
void* operator new[](size_t size, std::align_val_t align) {
    return infallible_alloc(size, static_cast<size_t>(align));
}
void* operator new(size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return counted_alloc(size, static_cast<size_t>(align));
}
void* operator new[](size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return counted_alloc(size, static_cast<size_t>(align));
}

void operator delete(void* p) noexcept { counted_dealloc(p, DEFAULT_ALIGN); }
void operator delete[](void* p) noexcept { counted_dealloc(p, DEFAULT_ALIGN); }
void operator delete(void* p, size_t) noexcept { counted_dealloc(p, DEFAULT_ALIGN); }
void operator delete[](void* p, size_t) noexcept { counted_dealloc(p, DEFAULT_ALIGN); }
void operator delete(void* p, const std::nothrow_t&) noexcept { counted_dealloc(p, DEFAULT_ALIGN); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { counted_dealloc(p, DEFAULT_ALIGN); }
void operator delete(void* p, std::align_val_t align) noexcept { counted_dealloc(p, static_cast<size_t>(align)); }
void operator delete[](void* p, std::align_val_t align) noexcept { counted_dealloc(p, static_cast<size_t>(align)); }
void operator delete(void* p, size_t, std::align_val_t align) noexcept {
    counted_dealloc(p, static_cast<size_t>(align));
}
void operator delete[](void* p, size_t, std::align_val_t align) noexcept {
    counted_dealloc(p, static_cast<size_t>(align));
}
void operator delete(void* p, std::align_val_t align, const std::nothrow_t&) noexcept {
    counted_dealloc(p, static_cast<size_t>(align));
}
void operator delete[](void* p, std::align_val_t align, const std::nothrow_t&) noexcept {
    counted_dealloc(p, static_cast<size_t>(align));
}
#endif
