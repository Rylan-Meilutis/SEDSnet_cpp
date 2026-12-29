# SEDSnet C++

A C++20 port of [SEDSnet](https://github.com/Rylan-Meilutis/SEDSnet), the Rust
telemetry and routing library. It is a drop-in replacement for the Rust
library:

- **Same C ABI.** `C-Headers/sedsnet.h` is the upstream header, unmodified,
  and every function it declares is defined here with upstream's behaviour.
  The C and C++ wrappers in `c-wrapper/` are upstream's too.
- **Same wire.** Frames are byte-identical to upstream's, so C++ and Rust
  nodes share any link: canonical frames, reliable headers and origins,
  side transport and header templates, compact bundles, delta batches, packet
  FEC, discovery, time sync, managed variables, P2P and end-to-end encryption.
- **Same CMake interface.** Option, target and variable names match upstream's
  `CMakeLists.txt` (`sedsnet`, `sedsnet::sedsnet`, `sedsnet::c_wrapper`,
  `sedsnet::cpp_wrapper`, `SEDSNET_INCLUDE_DIR`, `SEDSNET_*` options and
  feature switches).

Port version **11.0.0**, matching upstream release 11.0.0 (commit `6b8f12a`).

## Build and test

Requirements: CMake 3.22+, a C++20 compiler, zstd, and GoogleTest for the
tests.

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build -j8
```

The suites:

- `sedsnet_unit_tests`: every module below the router, with golden frames
  generated from the Rust crate and the cross-binding wire vectors.
- `sedsnet_router_tests`, `sedsnet_capi_tests` (host builds): upstream's router
  and C API tests, ported to GoogleTest, linked against a second build of the
  library with upstream's `#[cfg(test)]` hooks. The `RoutingMultipathSim*` and
  `TimesyncRadioSim*` simulations take several minutes in Debug builds.
- `sedsnet_integration_tests`: upstream's integration tests (`tests/*.rs`,
  `tests/rust-system-test/`), against the shipped library.
- `sedsnet_alloc_*`: one executable per upstream integration test that
  installs its own global allocator; each replaces `operator new`/`delete`
  the same way, to check allocation counts, peaks and refusal handling.

`docs/TEST_PARITY.md` maps every upstream test to its C++ port (regenerate
it with `docs/test_parity/generate.py`).
- `c-system-test/` and `c-example-code/`: upstream's own C programs, unmodified.
  Build them against this library the same way upstream does:

  ```sh
  cmake -S c-system-test -B build/csys -G Ninja && cmake --build build/csys
  ctest --test-dir build/csys
  ```

- `tests/interop/`: live Rust <-> C++ networks over lossy simulated links,
  plus byte-for-byte comparison of every transmitted frame between an all-Rust
  and an all-C++ run. Needs Cargo and an upstream checkout; see
  `tests/interop/README.md`.

  ```sh
  python3 tests/interop/interop.py --matrix
  ```

Embedded builds use `-DSEDSNET_EMBEDDED_BUILD=ON` (detected automatically for
arm-none-eabi toolchains). The library builds without exceptions or RTTI.

## Use from CMake

```cmake
include(FetchContent)

set(SEDSNET_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SEDSNET_ENABLE_C_WRAPPER ON CACHE BOOL "" FORCE) # optional

FetchContent_Declare(
  sedsnet_cpp
  GIT_REPOSITORY https://github.com/Rylan-Meilutis/SEDSnet_cpp.git
  GIT_TAG <commit-sha-or-release-tag>
)
FetchContent_MakeAvailable(sedsnet_cpp)

target_link_libraries(my_app PRIVATE sedsnet::sedsnet)
```

Projects that use upstream with `add_subdirectory(<sedsnet>)` can point the
same call at this tree. C-only projects link it too: the library names the
C++ runtime on its link interface.

## Documentation

Behaviour, wire format and API usage are upstream's: see upstream's
`docs/wiki/` and `C-Headers/sedsnet.h`. This repository's own documents cover
the port:

- `docs/PORTING.md`: translation rules (layout, type mapping, fidelity).
- `docs/ROUTER_PORT.md`: the router's file map and conventions.

## License

GPL-2.0-only, as upstream.
