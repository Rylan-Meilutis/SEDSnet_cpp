// The firmware lock hooks a no_std build of the library calls. Upstream's
// embedded integration tests (tests/runtime_schema_cohesion.rs,
// runtime_schema_process.rs, embedded_dynamic_schema.rs,
// embedded_lookup_cache.rs, ...) each define them as no-ops
// (`#[cfg(not(feature = "std"))] extern "C" fn telemetry_lock() {}`); every
// tests/integration/*.cpp links into one executable, so they are defined
// once here.
#if !SEDSNET_FEATURE_STD
extern "C" void telemetry_lock(void) {}
extern "C" void telemetry_unlock(void) {}
#endif
