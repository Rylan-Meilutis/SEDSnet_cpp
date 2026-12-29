// Port of src/embedded_alloc.rs (global allocator and panic handler for
// bare-metal no_std builds), plus the hosted panic.
//
// Upstream's `#[global_allocator]` sends every heap allocation of the
// library to the application's `telemetryMalloc` / `telemetryFree`, keeping
// the original pointer in a header word just below the aligned block. In
// C++ the equivalent is replacing the global `operator new` / `operator
// delete` (every variant: plain, array, aligned, nothrow, sized). That
// replacement is process-wide, not limited to this library, so it is a
// CMake option (SEDSNET_EMBEDDED_ALLOCATOR, defaulting ON for bare-metal
// embedded builds) that defines SEDSNET_EMBEDDED_ALLOCATOR=1 here.
//
// The library's own code always allocates through `operator new`. zstd's
// one-shot calls use the C `malloc`, as they do upstream (see
// zstd_codec.cpp).
#include "platform.hpp"

#include <cstdlib>
#include <new>

#if !SEDSNET_TARGET_OS_NONE
#include <cstdio>
#endif

namespace sedsnet {

#if SEDSNET_TARGET_OS_NONE

// `#[panic_handler] fn panic`: the message is always "rust panic" upstream
// (the handler ignores `PanicInfo`), then halt forever.
[[noreturn]] void panic(const char*) noexcept {
    static const uint8_t kMsg[] = {'r', 'u', 's', 't', ' ', 'p', 'a', 'n', 'i', 'c'};
    telemetry_panic_hook(kMsg, sizeof(kMsg));
    for (;;) {
        // `loop {}`: the volatile access keeps the loop from being removed.
        __asm__ volatile("" ::: "memory");
    }
}

#else

[[noreturn]] void panic(const char* msg) noexcept {
    std::fprintf(stderr, "sedsnet panic: %s\n", msg != nullptr ? msg : "explicit panic");
    std::fflush(stderr);
    std::abort();
}

#endif

}  // namespace sedsnet

#if SEDSNET_EMBEDDED_ALLOCATOR

namespace sedsnet::embedded_alloc {
namespace {

constexpr size_t HEADER = sizeof(size_t);

inline uintptr_t align_up(uintptr_t addr, size_t align) { return (addr + (align - 1)) & ~(uintptr_t(align) - 1); }

/// `TelemetryAlloc::alloc`: null on overflow or when `telemetryMalloc`
/// fails.
void* alloc(size_t size, size_t align) noexcept {
    if (align < sizeof(size_t)) align = sizeof(size_t);
    if (size > SIZE_MAX - align || size + align > SIZE_MAX - HEADER) return nullptr;
    const size_t total = size + align + HEADER;
    auto* raw = static_cast<uint8_t*>(telemetryMalloc(total));
    if (raw == nullptr) return nullptr;
    const uintptr_t base = reinterpret_cast<uintptr_t>(raw) + HEADER;
    auto* aligned = reinterpret_cast<uint8_t*>(align_up(base, align));
    // Store the original pointer just before the aligned pointer.
    reinterpret_cast<uintptr_t*>(aligned)[-1] = reinterpret_cast<uintptr_t>(raw);
    return aligned;
}

/// `TelemetryAlloc::dealloc`.
void dealloc(void* ptr) noexcept {
    if (ptr == nullptr) return;
    const uintptr_t raw = static_cast<uintptr_t*>(ptr)[-1];
    telemetryFree(reinterpret_cast<void*>(raw));
}

/// Infallible allocation: Rust's `handle_alloc_error`, which panics.
void* alloc_or_panic(size_t size, size_t align) noexcept {
    void* p = alloc(size, align);
    if (p == nullptr) SEDSNET_PANIC("memory allocation failed");
    return p;
}

constexpr size_t DEFAULT_ALIGN = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

}  // namespace
}  // namespace sedsnet::embedded_alloc

namespace ea = sedsnet::embedded_alloc;

SEDSNET_EXPORT void* operator new(size_t size) { return ea::alloc_or_panic(size, ea::DEFAULT_ALIGN); }
SEDSNET_EXPORT void* operator new[](size_t size) { return ea::alloc_or_panic(size, ea::DEFAULT_ALIGN); }
SEDSNET_EXPORT void* operator new(size_t size, const std::nothrow_t&) noexcept { return ea::alloc(size, ea::DEFAULT_ALIGN); }
SEDSNET_EXPORT void* operator new[](size_t size, const std::nothrow_t&) noexcept { return ea::alloc(size, ea::DEFAULT_ALIGN); }
SEDSNET_EXPORT void* operator new(size_t size, std::align_val_t al) { return ea::alloc_or_panic(size, static_cast<size_t>(al)); }
SEDSNET_EXPORT void* operator new[](size_t size, std::align_val_t al) { return ea::alloc_or_panic(size, static_cast<size_t>(al)); }
SEDSNET_EXPORT void* operator new(size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
    return ea::alloc(size, static_cast<size_t>(al));
}
SEDSNET_EXPORT void* operator new[](size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
    return ea::alloc(size, static_cast<size_t>(al));
}

SEDSNET_EXPORT void operator delete(void* p) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete[](void* p) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete(void* p, size_t) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete[](void* p, size_t) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete(void* p, const std::nothrow_t&) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete[](void* p, const std::nothrow_t&) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete(void* p, std::align_val_t) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete[](void* p, std::align_val_t) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete(void* p, size_t, std::align_val_t) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete[](void* p, size_t, std::align_val_t) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { ea::dealloc(p); }
SEDSNET_EXPORT void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { ea::dealloc(p); }

#endif  // SEDSNET_EMBEDDED_ALLOCATOR
