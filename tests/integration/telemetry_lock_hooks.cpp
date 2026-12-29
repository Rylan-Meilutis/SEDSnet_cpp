// The application hooks an embedded (no-std) build expects
// (`telemetry_lock` / `telemetry_unlock`). Upstream's embedded integration
// test crates (tests/embedded_cached_transit.rs, embedded_schema_identity.rs,
// ...) each define them with `#[unsafe(no_mangle)]`, as no-ops for their
// single-threaded harness ("The real board supplies recursive RTOS locks").
// Every integration test here links into one executable, so it gets one
// definition: a recursive lock, which behaves as those no-ops for a single
// thread and is still safe for any test that runs a second one.
#if !SEDSNET_FEATURE_STD
#include <mutex>

namespace {
std::recursive_mutex g_integration_telemetry_lock;
}

extern "C" void telemetry_lock(void) { g_integration_telemetry_lock.lock(); }
extern "C" void telemetry_unlock(void) { g_integration_telemetry_lock.unlock(); }
#endif
