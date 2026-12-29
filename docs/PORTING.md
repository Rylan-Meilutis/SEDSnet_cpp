# Porting rules (C++ port of SEDSnet)

This repository is a C++ port of the Rust crate `sedsnet`. It must stay a
**drop-in replacement**: the same C ABI (`C-Headers/sedsnet.h` is the upstream
header, unmodified) and the same bytes on every wire, so C++ nodes and Rust
nodes interoperate on any link.

## The specification

- Upstream source: `/Users/rylan/Documents/GitKraken/SEDS/SEDSnet` at commit
  `6b8f12a` (release 11.0.0). **Read-only**: never edit, build into, or commit
  in that tree. To run upstream Rust code, copy what you need into a scratch
  directory.
- Where this port and upstream disagree, upstream is right. Translate
  behaviour, not just shapes: limits, defaults, error codes, ordering,
  wrapping/saturating arithmetic, feature gates and edge cases.

## Layout and naming

- Rust `src/foo.rs` -> `src/foo.hpp` + `src/foo.cpp`; Rust `src/foo/bar.rs`
  -> `src/foo/bar.cpp` (+ `src/foo/bar.hpp` when other files need its items).
  Every Rust module has a predictable C++ home so the two trees can be read
  side by side.
- Namespace `sedsnet`, nested per Rust module (`sedsnet::wire_format`,
  `sedsnet::router`, ...). Keep Rust item names (snake_case functions,
  CamelCase types, SCREAMING constants) so code is traceable to upstream.
- Include paths are relative to `src/` (`#include "wire_format/pack.hpp"`).
- The C ABI lives in `src/c_api/*.cpp`, one file per upstream
  `src/c_api/*.rs`, with `extern "C"` definitions of the functions
  `sedsnet.h` declares. Struct layouts come from the header itself.

The router (src/router.rs + src/router/**) has its own file map and
conventions on top of these rules: see docs/ROUTER_PORT.md.

## Type mapping

| Rust | C++ |
| --- | --- |
| `TelemetryResult<T>` / `TelemetryError` | `sedsnet::Result<T>` / `sedsnet::TelemetryError` (`src/error.hpp`), `SEDS_TRY` for `?` |
| `Option<T>` | `std::optional<T>` |
| `Vec<T>`, `VecDeque<T>` | `std::vector<T>`, `std::deque<T>` |
| `BTreeMap`, `BTreeSet` | `std::map`, `std::set` (iteration order is observable on the wire) |
| `OrdMap`, `OrdSet` | `sedsnet::OrdMap` / `OrdSet` (src/small_map.hpp): `std::map` / `std::set` on hosted builds, the sorted-vector `SmallMap` / `SmallSet` on embedded no-std builds, as upstream (same ascending order; `-DSEDSNET_SMALL_MAP=1` selects `SmallMap` on a host, as upstream's tests do) |
| `HashMap`, `HashSet` | `std::unordered_map`, `std::unordered_set` only where order never leaks |
| `Arc<T>`, `Arc<str>`, `Arc<[T]>` | `std::shared_ptr<const T>`, `SharedStr`, `SharedSlice<T>` (`src/shared_slice.hpp`); `Arc<[u8]>` is `SharedSlice<uint8_t>` |
| `crate::SharedBytes` | `sedsnet::SharedBytes` (`src/shared_bytes.hpp`): the same type as `SharedSlice<uint8_t>` by default, `SmallPayload<0>` under `compact-packet-store`. Follow upstream's choice between the two exactly, and convert only where upstream calls `shared_bytes::convert` |
| `&[u8]`, `&mut [u8]` | `std::span<const uint8_t>`, `std::span<uint8_t>` |
| `Mutex`, `RwLock`, atomics | wrappers in `src/lock.hpp`, `std::atomic` |
| `#[cfg(feature = "x-y")]` | `#if SEDSNET_FEATURE_X_Y` (set by CMake from the same feature graph as Cargo) |
| `#[cfg(test)]` code | GoogleTest in `tests/unit/` |

Library code never throws and never relies on RTTI (embedded targets build
with `-fno-exceptions -fno-rtti`). No iostreams in library code.

Panics go through `SEDSNET_PANIC(msg)` (src/platform.hpp), never
`std::abort()`. Exported C functions are defined `extern "C" SEDSNET_EXPORT`
so bare-metal whole-program LTO keeps them (see docs/EMBEDDED.md). Read and
write wire integers with `read_le` / `write_le` (src/macros.hpp), never by
copying host memory, so big-endian hosts produce the same bytes.

## Fidelity checklist

- Integer widths and overflow: use fixed-width types; replicate
  `wrapping_*`, `saturating_*`, `checked_*` exactly; watch C++ integer
  promotion on `uint8_t`/`uint16_t` arithmetic and shifts.
- Byte order: wire fields are little-endian unless upstream says otherwise.
- Floats: Rust `f32`/`f64` semantics; text output (JSON, display strings)
  must match upstream formatting where a test or peer can see it.
- Hashes, CRCs, identity functions, varints, zigzag: bit-exact.
- Defaults and limits: host and embedded values as upstream (`std` vs
  `embedded` features), including CMake overrides (`SEDSNET_CFG_*`).

## Tests

- Every upstream test has a C++ counterpart or a recorded reason why not;
  `docs/TEST_PARITY.md` is the map. Where a port goes:
  - `tests/unit/<module>_test.cpp`: `#[cfg(test)]` tests that need neither
    the Router nor test-only hooks. Links the shipped library and builds in
    every configuration.
  - `tests/router/`, `tests/capi/`: Router/Relay and C API tests (host
    builds). They link `sedsnet_testhooks`, a library build with
    `SEDSNET_TEST_HOOKS=1`, which compiles upstream's `#[cfg(test)]` items;
    add a hook there, behind `#if SEDSNET_TEST_HOOKS`, when a ported test
    needs one.
  - `tests/integration/<name>_test.cpp`: upstream's `tests/*.rs` and
    `tests/rust-system-test/**`, public API only, against the shipped
    library, in every configuration (one executable;
    `telemetry_lock_hooks.cpp` supplies the no-std lock hooks once,
    `process_support.hpp` re-executes the binary for upstream's child
    process tests).
  - `tests/alloc/<name>_test.cpp` or `tests/alloc/<name>/`: an integration
    test crate with a `#[global_allocator]`, as its own executable that
    replaces `operator new`/`delete` to count, track or refuse what the
    upstream allocator does (`tests/alloc/alloc_support.hpp`). Keep
    upstream's exact counts: an allocation C++ makes where Rust does not is
    a library bug.
  - Name each test after its upstream fn in CamelCase, start each file
    with `// Port of upstream <path>`, turn `#[ignore]` into `DISABLED_`,
    gate on the same `SEDSNET_FEATURE_*` as upstream, and record a test
    that cannot be ported as `// Not ported: <fn> -- <reason>`. The parity
    table is generated from those names and comments.
  - ctest runs every test in its own process, as upstream's per-crate
    processes and child-process tests isolate theirs; a few tests depend
    on process-wide state (the schema registry, timestamp nonces) and only
    pass that way.
- Golden data: `tests/fixtures/cross_binding_vectors.txt` (from upstream).
- Acceptance: upstream's own C programs in `c-system-test/` and
  `c-example-code/` (copied unmodified) must build and pass against this
  library, and `tests/interop/` runs live Rust <-> C++ peers.
- Build-time generators: upstream's build.rs embedded catalog is
  `scripts/gen_embedded_schema.py` (wired by `cmake/EmbeddedSchema.cmake`);
  keep it in step with build.rs and check it with `tests/c-schema-dump/`.

## Building

```sh
cmake -S . -B build/<your-dir> -G Ninja && cmake --build build/<your-dir>
ctest --test-dir build/<your-dir> --output-on-failure
```

Use your own build directory. `src/**/*.cpp` and `tests/unit/*.cpp` are
globbed, so a new file is picked up on the next configure.

## Commits

GPG-signed (the repo config signs automatically), imperative subject line,
prose body wrapped at 72 columns explaining what and why, and **no
`Co-authored-by` or other attribution trailers**.
