# Bare-metal builds

The port exists to run SEDSnet on boards whose flash cannot hold the Rust
library, while staying a drop-in replacement for it: the same C ABI
(`C-Headers/sedsnet.h`), the same board hooks, the same bytes on the wire and
every upstream feature behind the same feature gates. This page covers what a
firmware needs to link it, how to build it, and how its size compares with
upstream's embedded staticlib.

## Board integration

A bare-metal build (`SEDSNET_EMBEDDED_BUILD=ON` with a toolchain file that
sets `CMAKE_SYSTEM_NAME Generic`, upstream's `not(feature = "std")` +
`target_os = "none"`) needs exactly the symbols upstream's embedded build
needs from the firmware:

| Symbol | Signature | Used for |
| --- | --- | --- |
| `telemetryMalloc` | `void *telemetryMalloc(size_t size)` | every heap allocation the library makes (NULL = out of memory) |
| `telemetryFree` | `void telemetryFree(void *ptr)` | frees a `telemetryMalloc` block |
| `telemetry_panic_hook` | `void telemetry_panic_hook(const uint8_t *msg, size_t len)` | called once on a panic (message `"rust panic"`, as upstream); the library then halts in an endless loop |
| `telemetry_lock` / `telemetry_unlock` | `void (void)` | the library's critical section (`RouterMutex`); zstd runs with it held |
| `seds_error_msg` | `void seds_error_msg(const uint8_t *msg, size_t len)` | error text that upstream prints to stdout on hosts |

Everything else comes from the toolchain's C and C++ runtime (newlib or
newlib-nano, libgcc, libstdc++, libm), as for upstream's staticlib, which also
needs the C library (`memcpy`, `malloc` for zstd's one-shot contexts, ...).
`tests/embedded/firmware_link_check.c` is a minimal firmware that defines only
those six hooks; `scripts/check_embedded.sh` links it against every
configuration, so a missing or extra requirement fails the link.

Link a C firmware with the C++ runtime: `-lstdc++ -lm` (CMake adds them
when a C target links `sedsnet::sedsnet`).

### Allocator

Upstream routes all of its allocations through `telemetryMalloc` /
`telemetryFree` with its global allocator (`src/embedded_alloc.rs`): each
block is over-allocated by the alignment plus one word, and the pointer
`telemetryMalloc` returned is kept in the word just below the aligned block.
The port does the same by replacing the global `operator new` / `operator
delete` (all variants: plain, array, sized, aligned, nothrow).

C++ global operators are process-wide: with
`SEDSNET_EMBEDDED_ALLOCATOR=ON` (the default for bare-metal builds) any C++
code in the firmware that uses `new` / `delete` also goes through
`telemetryMalloc` / `telemetryFree`. Turn the option off if the firmware
replaces those operators itself; the library then allocates with whatever
`operator new` the firmware links. Allocation failure in a path upstream
treats as infallible panics (Rust's alloc error handler); fallible paths
(`try_reserve` upstream, `std::nothrow` here) return their error instead.

zstd's one-shot compression and decompression contexts come from the C
`malloc`, as they do upstream (zstd-sys calls `malloc`). With
`SEDSNET_ZSTD_WORKSPACE` the contexts are reserved once from the library's
allocator (`telemetryMalloc`) and zstd allocates nothing.

### Panics

Every upstream `panic!` / `expect` / `unreachable!` / `assert!` is
`SEDSNET_PANIC` (src/platform.hpp). On bare metal it calls
`telemetry_panic_hook("rust panic", 10)` and loops forever, like upstream's
`#[panic_handler]`; hosted builds print the message to stderr and abort.

## Building

```sh
cmake -S . -B build/arm -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel \
  -DCMAKE_TOOLCHAIN_FILE=cmake/arm-none-eabi-cortex-m4f.cmake \
  [-DSEDSNET_FEC_XOR=ON -DSEDSNET_COMPACT_BUNDLE=ON ...]
cmake --build build/arm -j4
```

`cmake/arm-none-eabi-cortex-m4f.cmake` targets Cortex-M4F with the hardware
FPU (`-mcpu=cortex-m4 -mthumb -mfloat-abi=hard -mfpu=fpv4-sp-d16`, Rust's
`thumbv7em-none-eabihf`). It finds `arm-none-eabi-gcc` in
`ARM_TOOLCHAIN_DIR`, then STM32CubeCLT's install directory, then `PATH`.
For another core copy it and change the CPU flags. Firmware projects can also
add this repository with `add_subdirectory` / FetchContent from their own
toolchain; selecting arm-none-eabi turns `SEDSNET_EMBEDDED_BUILD` on.

What a bare-metal build does by default (none of it changes behaviour):

- `-Os`, one section per function and object, no exceptions, RTTI, unwind
  tables or thread-safe static guards, and no position-independent code,
  whatever flags the firmware's toolchain sets (Debug builds keep their
  optimisation level unless `SEDSNET_FORCE_RELEASE=ON`).
- `SEDSNET_EMBEDDED_LTO=ON` (GCC): the sources compile to GCC IR, and a
  post-build step runs whole-program LTO over the archive as one relocatable
  link, leaving `libsedsnet.a` with a single machine-code object. Only the C
  ABI and the global `operator new` / `delete` stay global, so internal
  helpers are inlined or dropped, as in upstream's fat-LTO staticlib. The
  firmware links it normally (no `-flto`, any GCC); `--gc-sections` still
  removes functions it never calls.
- zstd is compiled as upstream's `build.py` compiles it for embedded targets:
  `-Oz`, only the level-1 block compressor, the single-symbol / short decoder
  paths and a 1 KiB decoder literal buffer (`SEDSNET_EMBEDDED_CFLAGS_AUTO=0`
  turns this off). Frames are unchanged; the decoder context, and so what
  `seds_zstd_workspace_sizes` reports, shrinks as it does upstream (exact
  sizes follow the zstd release; the port vendors zstd 1.6.0, the release
  upstream's zstd-sys 2.2 builds). With `SEDSNET_EMBEDDED_LTO`
  zstd is compiled to GCC IR too and goes through the same prelink, so its
  symbols are local to the library (no clash with a firmware's own zstd)
  and its per-file copies of constant tables are merged.
- Ordered tables use upstream's sorted-vector `SmallMap` / `SmallSet`
  (src/small_map.hpp) instead of `std::map` / `std::set`, exactly where
  upstream's embedded build switches from `BTreeMap` (same key order). Their
  storage code is one non-template implementation shared by every table.
- The software CRC-32 slices by 8 with an 8 KiB table, as hosted builds
  do (upstream's crc32fast slices by 16 with 16 KiB). A single 1 KiB table
  would save about 7 KB of flash at roughly a fifth of the throughput; the
  port keeps the faster table. A board with a hardware CRC unit can install
  it with `seds_set_crc32_fn`.

### Options

All upstream CMake options keep their names and meaning. Embedded-relevant
ones:

| Option | Default | Effect |
| --- | --- | --- |
| `SEDSNET_EMBEDDED_BUILD` | auto for arm-none-eabi | `embedded` feature set (no `std`) |
| `SEDSNET_FEC`, `SEDSNET_FEC_XOR`, `SEDSNET_FEC_DECODE_XOR` | OFF | packet FEC (full / one XOR repair / receive-only) |
| `SEDSNET_COMPACT_BUNDLE` | OFF | compact-bundle radio framing |
| `SEDSNET_BATCH_DELTA`, `SEDSNET_BATCH_ZSTD` | OFF | router delta batching (lz-lite / + zstd) |
| `SEDSNET_ZSTD_WORKSPACE` | OFF | zstd contexts sized once by `seds_init_zstd_workspace` |
| `SEDSNET_ZSTD_LEAN` | OFF | leaves zstd's long-distance matcher and target-block-size compressor out (upstream `zstd-lean`); frames unchanged |
| `SEDSNET_ZSTD_LTO` | OFF | zstd as fat LTO objects for a firmware that links with `-flto` (without it, `SEDSNET_EMBEDDED_LTO` already includes zstd in the prelink) |
| `SEDSNET_FAIR_ADMISSION`, `SEDSNET_PATH_ESTIMATION`, `SEDSNET_COMPACT_PACKET_STORE`, ... | OFF | as upstream |
| `SEDSNET_EMBEDDED_ALLOCATOR` | ON on bare metal | global `operator new` / `delete` -> `telemetryMalloc` / `telemetryFree` |
| `SEDSNET_EMBEDDED_LTO` | ON on bare-metal GCC (non-Debug) | whole-archive LTO prelink |
| `SEDSNET_EMBEDDED_SCHEMA_PATH` | unset | compile-time schema catalog (see README) |

## Size compared with upstream

`scripts/check_embedded.sh` builds each configuration below for Cortex-M4F,
links `tests/embedded/firmware_link_check.c` against it (`-Os`,
`--gc-sections`, newlib-nano, nosys) and, with `UPSTREAM_DIR` pointing at a
Rust checkout, does the same with upstream's staticlib built by
`build.py --release --target thumbv7em-none-eabihf` (release-embedded
profile: `opt-level = "z"`, fat LTO, `panic = "abort"`, upstream's zstd
CFLAGS). Both firmwares call the same C functions, so the numbers compare
what each library pulls in. Flash is text + data, in bytes.

| Configuration | C++ text | C++ data | C++ bss | Rust text | Rust data | Rust bss | C++ flash / Rust flash | C++ RAM / Rust RAM |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| default (`embedded`) | 362650 | 136 | 1076 | 362214 | 180 | 1088 | 1.001 | 0.956 |
| fec-xor (+ `SEDSNET_FEC_XOR`) | 371578 | 136 | 1076 | 370382 | 180 | 1088 | 1.003 | 0.956 |
| board (+ `FEC_XOR`, `COMPACT_BUNDLE`) | 376346 | 136 | 1084 | 374878 | 180 | 1096 | 1.004 | 0.956 |
| batch (+ `COMPACT_BUNDLE`, `BATCH_DELTA`) | 378554 | 276 | 1088 | 377542 | 320 | 1100 | 1.003 | 0.961 |
| zstd-workspace (+ `ZSTD_WORKSPACE`) | 371130 | 140 | 1108 | 368246 | 188 | 1100 | 1.008 | 0.969 |
| zstd-workspace-lean (+ `ZSTD_WORKSPACE`, `ZSTD_LEAN`) | 362894 | 140 | 1108 | 359458 | 188 | 1100 | 1.009 | 0.969 |

Flash is text + data and RAM is static RAM (data + bss). Measured with
arm-none-eabi-gcc 13.3.1 (STM32CubeCLT 1.20.0) and rustc 1.99.1
on upstream 6b8f12a. Both libraries build zstd 1.6.0 with the same flags
(upstream through zstd-sys 2.2.1, the port from its vendored copy).

Where zstd is only linked for packet compression the C++ library uses
0.4 to 1.4 KB (0.1 to 0.4 %) more flash than upstream's, and with the zstd
workspace 2.8 to 3.4 KB (0.8 to 0.9 %) more. Static RAM is 40 to 56 bytes
less in every configuration. Moving to upstream's zstd cost the port about
1.7 KB in the default configuration: 0.65 KB for zstd 1.6.0 over 1.5.7 and
1 KB for `-fstack-clash-protection`, which zstd-sys 2.2 adds on every target
but Apple, Windows and wasm, bare-metal ARM included, so upstream's
firmware carries the same probes. Feature gates remove their code as upstream's do; each option
adds about the same number of bytes in both builds. Both firmwares leave
`printf`-family code out (`--gc-sections` drops the one `snprintf` user,
packet text formatting, when the firmware does not call it).

How the C++ number came down from 525.5 KB (the first build of this
configuration, default flags, PIC, no LTO) without changing behaviour or
wire output:

| Change | Default text (bytes) |
| --- | ---: |
| first cross build (`-Os`, function sections, PIC) | 525,510 |
| `Result<T>` as a tagged union, trivially copyable `TelemetryError` on no-std builds | 497,766 |
| no PIC on bare metal | 487,770 |
| whole-archive LTO prelink | 425,706 |
| `-fwhole-program` (only the C ABI stays global) | 412,282 |
| built-in type catalog `constexpr` (no static constructor), type cache on the heap as upstream | 412,106 |
| upstream's sorted-vector `SmallMap` / `SmallSet` for `OrdMap` / `OrdSet` | 400,634 |
| `SEDS_TRY` / `SEDS_TRY_ASSIGN` copy the checked error straight into the caller's result (Rust's `?`), checked accessors inline | 373,338 |
| router state and time-sync runtime built in place (no large move constructors) | 371,450 |
| `TelemetryError` message and sizes share storage (12 bytes, two stores per error) | 369,194 |
| zstd in the LTO prelink | 360,706 |
| single 1 KiB CRC-32 table | 353,442 |
| merge of the test-parity work (allocation fixes in the library) | 353,714 |
| 8 KiB slicing-by-8 CRC-32 table restored for throughput | 360,978 |
| zstd 1.6.0 and zstd-sys 2.2's stack-probe flag, as upstream builds zstd | 362,650 |

Static RAM was 2112 bytes (data + bss) against upstream's 1280: the
built-in type table (836 bytes) had a dynamic initialiser and lived in
.bss, and the type cache slots were a static array where upstream allocates
them on first use. Both now match upstream's placement.

Where the bytes are now (symbol sizes, default configuration, C++ vs
Rust): the router module is 200 KB against 188 KB (GCC's Thumb-2 code is
still larger function for function than rustc's, whose -Oz runs LLVM's
machine outliner), the CRC table is 8 KB against 16 KB, zstd is 50 KB
against 58 KB after LTO, and out-of-line runtime and container code is
about the same in both.

