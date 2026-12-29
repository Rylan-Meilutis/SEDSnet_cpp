// Target detection, the bare-metal application hooks and the library's one
// panic function. Not an upstream file: it gathers what upstream spreads
// over `cfg(all(not(feature = "std"), target_os = "none"))` in src/lib.rs
// and src/embedded_alloc.rs, and stands in for Rust's `panic!`.
#pragma once

#include <cstddef>
#include <cstdint>

// `cfg(all(not(feature = "std"), target_os = "none"))`: a no_std build for a
// bare-metal target. Bare-metal toolchains (arm-none-eabi and the like)
// define none of the hosted-OS macros.
#if !SEDSNET_FEATURE_STD && !defined(__unix__) && !defined(__APPLE__) && !defined(_WIN32)
#define SEDSNET_TARGET_OS_NONE 1
#else
#define SEDSNET_TARGET_OS_NONE 0
#endif

#if SEDSNET_TARGET_OS_NONE || SEDSNET_EMBEDDED_ALLOCATOR
// Provided by the application, as for upstream's embedded build.
extern "C" {
void* telemetryMalloc(size_t size);
void telemetryFree(void* ptr);
}
#endif

#if SEDSNET_TARGET_OS_NONE
extern "C" {
void telemetry_panic_hook(const uint8_t* msg, size_t len);
void seds_error_msg(const uint8_t* msg, size_t len);
}
#endif

// Marks a symbol the library exports to applications (the C ABI, the
// replaced global operator new/delete). Bare-metal LTO builds
// (SEDSNET_EMBEDDED_LTO) link the library with -fwhole-program, which makes
// every other symbol local so it can be inlined or dropped, like the
// internal items of upstream's fat-LTO staticlib.
#if defined(__GNUC__) && !defined(__clang__)
#define SEDSNET_EXPORT __attribute__((externally_visible))
#else
#define SEDSNET_EXPORT
#endif

namespace sedsnet {

/// Rust `panic!` (and the alloc error handler) for this library. On bare
/// metal it reports through `telemetry_panic_hook` and halts forever, as
/// upstream's `#[panic_handler]` does; hosted builds print `msg` to stderr
/// and abort.
[[noreturn]] void panic(const char* msg) noexcept;

}  // namespace sedsnet

// Panic with a message. Upstream's bare-metal panic handler ignores the
// message (it always reports "rust panic"), so bare-metal builds drop the
// string rather than keep it in flash.
#if SEDSNET_TARGET_OS_NONE
#define SEDSNET_PANIC(msg) ::sedsnet::panic(nullptr)
#else
#define SEDSNET_PANIC(msg) ::sedsnet::panic(msg)
#endif
