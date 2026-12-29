# zstd 1.5.7 (vendored)

The library sources (`lib/common`, `lib/compress`, `lib/decompress` and the
public headers) of Zstandard 1.5.7, unmodified, from the official release
tarball `zstd-1.5.7.tar.gz` (SHA-256
`eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3`).

Upstream SEDSnet 11.0.0 bundles the same zstd release through `zstd-sys
2.1.2+zstd.1.5.7` and builds it into its static library, so this port does
the same: the objects are compiled into `libsedsnet.a` with legacy formats,
multithreading and the dictionary builder off, as `zstd-sys` builds them.
Configure with `-DSEDSNET_SYSTEM_ZSTD=ON` to link a system zstd instead.

zstd is dual-licensed BSD-3-Clause or GPL-2.0; see `LICENSE` and `COPYING`.
