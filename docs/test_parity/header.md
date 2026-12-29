# Test parity with upstream

This file maps every upstream test (sedsnet 11.0.0, commit `6b8f12a`) to
its C++ port, so the port is verified as thoroughly as upstream verifies
itself. Covered: each `#[test]` fn in `src/**` (inline `mod tests`,
`src/tests/**`, `*_tests.rs`), in `sedsnet_macros/`, and in the
integration test crates under `tests/` (including `tests/rust-system-test/`),
plus the Python tests where they test library behaviour reachable through
the C API (see the end of this file).

@TOTAL@ upstream Rust tests: @PORTED@ ported, @NOT@ not ported (each with
its reason below).

## Where the ports live

| upstream | C++ | executable | builds |
| --- | --- | --- | --- |
| `#[cfg(test)]` tests that need no Router and no test-only hooks | `tests/unit/*.cpp` | `sedsnet_unit_tests` (shipped library) | every configuration |
| `#[cfg(test)]` Router/Relay tests (`src/tests/**`, `src/router/**`) | `tests/router/*.cpp` | `sedsnet_router_tests` | host (std) |
| `#[cfg(test)]` C API tests (`src/c_api/**`) | `tests/capi/*.cpp` | `sedsnet_capi_tests` | host (std) |
| integration tests `tests/*.rs`, `tests/rust-system-test/**` | `tests/integration/*.cpp` | `sedsnet_integration_tests` (shipped library) | every configuration |
| integration tests with a `#[global_allocator]` | `tests/alloc/<name>_test.cpp`, `tests/alloc/<name>/` | one `sedsnet_alloc_<name>` each, replacing `operator new`/`delete` as upstream replaces the allocator | every configuration |
| `tests/test_c_identity_abi.py` | `tests/abi/identity_abi.c` | `sedsnet_identity_abi_{normal,short}` | every configuration |

The router and C API executables link `sedsnet_testhooks`, a second build of
the library with `SEDSNET_TEST_HOOKS=1`, which adds the test-only hooks
upstream compiles under `#[cfg(test)]`; the shipped library never has them.
Each C++ test is named after its upstream fn in CamelCase
(`fn relay_drops_stale_acks` -> `RelayDropsStaleAcks`), its file starts
with `// Port of upstream <path>`, upstream `#[ignore]` becomes a
`DISABLED_` prefix, and upstream feature gates become the same
`SEDSNET_FEATURE_*` conditions. Tests left out carry a
`// Not ported: <fn> -- <reason>` comment next to their siblings.

This file is generated from the two source trees by matching those names
and comments (`docs/test_parity/manual.json` holds the few entries with no
C++ home): after porting or renaming tests, run
`python3 docs/test_parity/generate.py <upstream checkout>`, which also
prints any upstream test it cannot map. Do not edit it by hand.

## Upstream Rust tests by file
