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
  sizes follow the zstd release: upstream resolves zstd-sys at build time,
  currently zstd 1.6.0, the port vendors 1.5.7).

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
| `SEDSNET_ZSTD_LTO` | OFF | zstd as fat LTO objects for a firmware that links with `-flto` |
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

| Configuration | C++ text | C++ data | C++ bss | Rust text | Rust data | Rust bss | C++ flash / Rust flash |
|---|---:|---:|---:|---:|---:|---:|---:|
| default (`embedded`) | 412282 | 140 | 1972 | 362214 | 180 | 1088 | 1.138 |
| fec-xor (+ `SEDSNET_FEC_XOR`) | 421690 | 140 | 1972 | 370382 | 180 | 1088 | 1.138 |
| board (+ `FEC_XOR`, `COMPACT_BUNDLE`) | 426970 | 140 | 1980 | 374878 | 180 | 1096 | 1.139 |
| batch (+ `COMPACT_BUNDLE`, `BATCH_DELTA`) | 429370 | 280 | 1984 | 377542 | 320 | 1100 | 1.137 |
| zstd-workspace (+ `ZSTD_WORKSPACE`) | 418514 | 144 | 2004 | 368246 | 188 | 1100 | 1.136 |
| zstd-workspace-lean (+ `ZSTD_WORKSPACE`, `ZSTD_LEAN`) | 411322 | 144 | 2004 | 359458 | 188 | 1100 | 1.144 |

Measured with arm-none-eabi-gcc 13.3.1 (STM32CubeCLT 1.20.0) and rustc
1.99.1 on upstream 6b8f12a (zstd-sys 2.2.1, zstd 1.6.0 upstream; the port
vendors zstd 1.5.7).

The C++ library is currently about 14% larger than upstream's (50 KB on
the default configuration). Feature gates remove their code as upstream's
do: each option adds about the same number of bytes in both builds, and zstd
takes about 50 KB in both (both compile it with upstream's size CFLAGS;
`ZSTD_LEAN` saves 7 KB here and 9 KB upstream). Both firmwares leave
`printf`-family code out (`--gc-sections` drops the one `snprintf` user,
packet text formatting, when the firmware does not call it).

How the C++ number came down from 525.5 KB (the first build of this
configuration, default flags, PIC, no LTO) to 412.3 KB of text, without changing
behaviour:

| Change | Default text (bytes) |
| --- | ---: |
| first cross build (`-Os`, function sections, PIC) | 525,510 |
| `Result<T>` as a tagged union, trivially copyable `TelemetryError` on no-std builds | 497,766 |
| no PIC on bare metal | 487,770 |
| whole-archive LTO prelink | 425,706 |
| `-fwhole-program` (only the C ABI stays global) | 412,282 |

Where the rest goes (symbol sizes, default configuration, C++ vs Rust):
the router module is 226 KB against 180 KB (functions upstream also has are
11% larger here, and about 50 KB are helpers and std container code that
rustc inlined or never generated); discovery, wire format, config and
packet code add about 20 KB together; out-of-line libstdc++ container code
(red-black tree, vector growth, string) is about 18 KB, partly because the
port keeps `std::map` where upstream's embedded build uses its sorted-Vec
`SmallMap`. The CRC table is 8 KB here against 16 KB in crc32fast. Static
RAM (data + bss) is about 2.1 KB against 1.3 KB.
