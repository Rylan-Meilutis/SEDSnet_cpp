// Replacement global allocator for the tests/alloc executables.
//
// Upstream's allocation tests each install a `#[global_allocator]` that sees
// every `alloc`/`dealloc` with its `Layout` (size and alignment). The C++
// equivalent is replacing every form of `operator new`/`operator delete`
// (plain, array, nothrow, sized, aligned). This header defines all of them
// once and forwards to two hooks that each test file defines, reproducing
// its upstream allocator:
//
//   bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t align);
//       Called before every allocation. Return false to refuse it (the
//       upstream allocator returning null): nothrow forms then return
//       nullptr and the throwing forms throw std::bad_alloc.
//   void sedsnet_alloc_test::on_dealloc(std::size_t size, std::size_t align);
//       Called for every release, with the size and alignment the block was
//       allocated with (as Rust's `dealloc` receives its `Layout`, even
//       through the unsized `operator delete` forms).
//
// Include this header from exactly one translation unit per executable.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

namespace sedsnet_alloc_test {

bool on_alloc(std::size_t size, std::size_t align);
void on_dealloc(std::size_t size, std::size_t align);

namespace detail {

// Each block is prefixed by a header holding the requested size and the
// offset back to the start of the underlying allocation, so every release
// path can report the original layout.
struct Header {
    std::size_t size;
    std::size_t align;
    std::size_t offset;
};

constexpr std::size_t kMinAlign = alignof(std::max_align_t) > 16 ? alignof(std::max_align_t) : 16;

inline std::size_t header_room(std::size_t align) {
    std::size_t a = align < kMinAlign ? kMinAlign : align;
    std::size_t room = a;
    while (room < sizeof(Header)) room += a;
    return room;
}

inline void* allocate(std::size_t size, std::size_t align) noexcept {
    if (!on_alloc(size, align)) return nullptr;
    std::size_t a = align < kMinAlign ? kMinAlign : align;
    std::size_t room = header_room(align);
    void* raw = nullptr;
    if (posix_memalign(&raw, a < sizeof(void*) ? sizeof(void*) : a, room + (size == 0 ? 1 : size)) != 0) return nullptr;
    auto* user = static_cast<unsigned char*>(raw) + room;
    Header h{size, align, room};
    std::memcpy(user - sizeof(Header), &h, sizeof(Header));
    return user;
}

inline void release(void* p) noexcept {
    if (p == nullptr) return;
    Header h;
    std::memcpy(&h, static_cast<unsigned char*>(p) - sizeof(Header), sizeof(Header));
    on_dealloc(h.size, h.align);
    std::free(static_cast<unsigned char*>(p) - h.offset);
}

inline void* allocate_or_throw(std::size_t size, std::size_t align) {
    void* p = allocate(size, align);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}

}  // namespace detail
}  // namespace sedsnet_alloc_test

#define SEDSNET_ALLOC_DEFAULT_ALIGN __STDCPP_DEFAULT_NEW_ALIGNMENT__

void* operator new(std::size_t n) { return sedsnet_alloc_test::detail::allocate_or_throw(n, SEDSNET_ALLOC_DEFAULT_ALIGN); }
void* operator new[](std::size_t n) { return sedsnet_alloc_test::detail::allocate_or_throw(n, SEDSNET_ALLOC_DEFAULT_ALIGN); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    return sedsnet_alloc_test::detail::allocate(n, SEDSNET_ALLOC_DEFAULT_ALIGN);
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    return sedsnet_alloc_test::detail::allocate(n, SEDSNET_ALLOC_DEFAULT_ALIGN);
}
void* operator new(std::size_t n, std::align_val_t a) {
    return sedsnet_alloc_test::detail::allocate_or_throw(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a) {
    return sedsnet_alloc_test::detail::allocate_or_throw(n, static_cast<std::size_t>(a));
}
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return sedsnet_alloc_test::detail::allocate(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return sedsnet_alloc_test::detail::allocate(n, static_cast<std::size_t>(a));
}

void operator delete(void* p) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete[](void* p) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete(void* p, std::size_t) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete[](void* p, std::size_t) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete(void* p, std::align_val_t) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete[](void* p, std::align_val_t) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { sedsnet_alloc_test::detail::release(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    sedsnet_alloc_test::detail::release(p);
}
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    sedsnet_alloc_test::detail::release(p);
}
