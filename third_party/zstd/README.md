# zstd 1.6.0 (vendored)

The library sources (`lib/common`, `lib/compress`, `lib/decompress` and the
public headers) of Zstandard 1.6.0, unmodified, from the official release
tarball `zstd-1.6.0.tar.gz` (SHA-256
`2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8`). They
are identical to the copy in `zstd-sys 2.2.1+zstd.1.6.0`.

Upstream SEDSnet 11.0.0 builds zstd from source into its static library
through `zstd-sys`, which its Cargo.toml allows from 2.0 up to (not
including) 2.3. Upstream commits no Cargo.lock, so a fresh upstream build
resolves the newest, zstd-sys 2.2.1 with zstd 1.6.0, and this port vendors
the same release so both libraries carry the same compressor. It is built
the same way: the objects are compiled into `libsedsnet.a` with legacy
formats, multithreading and the dictionary builder off, and with
`-fstack-clash-protection` where `zstd-sys` adds it (not on Apple, Windows
or wasm targets). Frames are standard zstd frames either way; upstream's
`src/zstd_lean.rs` and this port's `src/zstd_lean.c` are verified against
both 1.5.7 and 1.6.0. Configure with `-DSEDSNET_SYSTEM_ZSTD=ON` to link a
system zstd instead.

To update: replace `lib/` (those three directories and three headers) and
`LICENSE` / `COPYING` from the release tarball that matches the `zstd-sys`
release upstream resolves, re-check `src/zstd_lean.c` against the new
internals, and re-run the zstd golden tests and the interop matrix.

zstd is dual-licensed BSD-3-Clause or GPL-2.0; see `LICENSE` and `COPYING`.
