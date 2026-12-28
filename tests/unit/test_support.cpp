// Test-binary support: the application hooks an embedded (no-std) build
// expects (`telemetry_lock` / `telemetry_unlock`), as a firmware provides.
#if !SEDSNET_FEATURE_STD
#include <mutex>

namespace {
std::recursive_mutex g_telemetry_lock;
}

extern "C" void telemetry_lock(void) { g_telemetry_lock.lock(); }
extern "C" void telemetry_unlock(void) { g_telemetry_lock.unlock(); }
#endif
