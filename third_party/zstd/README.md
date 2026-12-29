# zstd 1.5.7 (vendored)

The library sources (`lib/common`, `lib/compress`, `lib/decompress` and the
public headers) of Zstandard 1.5.7, unmodified, from the official release
tarball `zstd-1.5.7.tar.gz` (SHA-256
`eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3`).

Upstream SEDSnet 11.0.0 builds zstd from source into its static library
through `zstd-sys`, which its Cargo.toml allows from 2.0 up to (not
including) 2.3, so zstd 1.5.x to 1.6.0. Upstream commits no Cargo.lock, so a
fresh upstream build currently resolves zstd 1.6.0; upstream's
`src/zstd_lean.rs` is verified against both 1.5.7 and 1.6.0, and the golden
and live interop tests show identical frames with either. This port vendors
1.5.7 and builds it the same way: the objects are compiled into `libsedsnet.a` with legacy formats,
multithreading and the dictionary builder off, as `zstd-sys` builds them.
Configure with `-DSEDSNET_SYSTEM_ZSTD=ON` to link a system zstd instead.

zstd is dual-licensed BSD-3-Clause or GPL-2.0; see `LICENSE` and `COPYING`.
