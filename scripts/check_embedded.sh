#!/usr/bin/env bash
# Cross-build SEDSnet for a bare-metal Cortex-M4F (cmake/arm-none-eabi-cortex-m4f.cmake)
# in several feature configurations, link tests/embedded/firmware_link_check.c
# against each build, and report flash/RAM use.
#
# The firmware program defines only the board hooks upstream's embedded build
# needs (telemetryMalloc, telemetryFree, telemetry_panic_hook, telemetry_lock,
# telemetry_unlock, seds_error_msg); everything else must come from the
# library or the toolchain's C/C++ runtime (newlib-nano, --specs=nosys.specs),
# so any other undefined symbol fails the link.
#
# Usage: scripts/check_embedded.sh [build-root]
#   ARM_TOOLCHAIN_DIR  directory with arm-none-eabi-gcc (default: STM32CubeCLT, then PATH)
#   UPSTREAM_DIR       optional: a Rust sedsnet checkout to build with
#                      `build.py --release --target thumbv7em-none-eabihf` and
#                      link into the same firmware for a size comparison
#   CONFIGS            optional: space-separated subset of the config names below
#   JOBS / CARGO_JOBS  parallel compile jobs for CMake (default 4) and Cargo (default 2);
#                      configurations are built one at a time to bound memory use
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:-$ROOT/build/embedded-check}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

if [[ -z "${ARM_TOOLCHAIN_DIR:-}" ]]; then
  for d in /opt/ST/STM32CubeCLT*/GNU-tools-for-STM32/bin; do
    [[ -x "$d/arm-none-eabi-gcc" ]] && ARM_TOOLCHAIN_DIR="$d"
  done
fi
if [[ -n "${ARM_TOOLCHAIN_DIR:-}" ]]; then
  export PATH="$ARM_TOOLCHAIN_DIR:$PATH"
fi
command -v arm-none-eabi-gcc >/dev/null || { echo "arm-none-eabi-gcc not found (set ARM_TOOLCHAIN_DIR)" >&2; exit 1; }

CPU=(-mcpu=cortex-m4 -mthumb -mfloat-abi=hard -mfpu=fpv4-sp-d16)
CFLAGS=("${CPU[@]}" -Os -ffunction-sections -fdata-sections -Wall -Wextra -Werror)
LDFLAGS=("${CPU[@]}" -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs)

# name | CMake options | C defines (what sedsnet's CMake exports for the
# header) | upstream Cargo features
CONFIG_TABLE=(
  "default||-USEDS_ENABLE_FEC|embedded"
  "fec-xor|-DSEDSNET_FEC_XOR=ON|-DSEDS_ENABLE_FEC=1 -DSEDS_ENABLE_FEC_DECODE=1|embedded,fec-xor"
  "board|-DSEDSNET_FEC_XOR=ON -DSEDSNET_COMPACT_BUNDLE=ON|-DSEDS_ENABLE_FEC=1 -DSEDS_ENABLE_FEC_DECODE=1 -DSEDS_ENABLE_COMPACT_BUNDLE=1|embedded,fec-xor,compact-bundle"
  "batch|-DSEDSNET_COMPACT_BUNDLE=ON -DSEDSNET_BATCH_DELTA=ON|-DSEDS_ENABLE_COMPACT_BUNDLE=1 -DSEDS_ENABLE_BATCH_DELTA=1|embedded,compact-bundle,batch-delta"
  "zstd-workspace|-DSEDSNET_ZSTD_WORKSPACE=ON|-DSEDS_ENABLE_ZSTD_WORKSPACE=1|embedded,zstd-workspace"
  "zstd-workspace-lean|-DSEDSNET_ZSTD_WORKSPACE=ON -DSEDSNET_ZSTD_LEAN=ON|-DSEDS_ENABLE_ZSTD_WORKSPACE=1|embedded,zstd-workspace,zstd-lean"
)

want() {
  [[ -z "${CONFIGS:-}" ]] && return 0
  local c
  for c in $CONFIGS; do [[ "$c" == "$1" ]] && return 0; done
  return 1
}

REPORT="$OUT/sizes.txt"
printf '%-22s %-8s %9s %7s %7s %9s\n' config library text data bss flash > "$REPORT"

link_fw() { # name label defines lib... ; prints size row
  local name="$1" label="$2" defines="$3"; shift 3
  local dir="$OUT/$name"
  mkdir -p "$dir"
  # shellcheck disable=SC2086
  arm-none-eabi-gcc "${CFLAGS[@]}" $defines -I"$ROOT/C-Headers" \
    -c "$ROOT/tests/embedded/firmware_link_check.c" -o "$dir/fw-$label.o"
  # newlib's nosys stubs warn that they always fail; keep the log, show it
  # only when the link fails.
  if ! arm-none-eabi-gcc "${LDFLAGS[@]}" -Wl,-Map="$dir/fw-$label.map" "$dir/fw-$label.o" \
    "$@" -lstdc++ -lm -o "$dir/fw-$label.elf" 2>"$dir/fw-$label.link.log"; then
    cat "$dir/fw-$label.link.log" >&2
    echo "link failed: $name ($label)" >&2
    exit 1
  fi
  local t d b
  read -r t d b _ < <(arm-none-eabi-size "$dir/fw-$label.elf" | tail -1)
  printf '%-22s %-8s %9s %7s %7s %9s\n' "$name" "$label" "$t" "$d" "$b" "$((t + d))" | tee -a "$REPORT"
}

for row in "${CONFIG_TABLE[@]}"; do
  IFS='|' read -r name opts defines features <<<"$row"
  want "$name" || continue
  bdir="$OUT/$name/cpp-build"
  # shellcheck disable=SC2086
  cmake -S "$ROOT" -B "$bdir" -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/arm-none-eabi-cortex-m4f.cmake" $opts >/dev/null
  cmake --build "$bdir" --target sedsnet -j "${JOBS:-4}" >/dev/null
  link_fw "$name" "c++" "$defines" "$bdir/libsedsnet.a"
  # What the library itself leaves undefined: the board hooks plus C/C++
  # runtime functions (newlib, libgcc, libstdc++).
  arm-none-eabi-nm -u "$bdir/libsedsnet.a" | awk 'NF==2{print $2}' | sort -u >"$OUT/$name/undefined.all"
  arm-none-eabi-nm -g --defined-only "$bdir/libsedsnet.a" | awk 'NF==3{print $3}' | sort -u >"$OUT/$name/defined"
  comm -23 "$OUT/$name/undefined.all" "$OUT/$name/defined" >"$OUT/$name/undefined.txt"
  arm-none-eabi-nm --size-sort -C -S "$OUT/$name/fw-c++.elf" | tail -25 >"$OUT/$name/largest-c++.txt"

  if [[ -n "${UPSTREAM_DIR:-}" ]]; then
    lib="$OUT/$name/rust/libsedsnet.a"
    if [[ ! -f "$lib" || -n "${REBUILD_UPSTREAM:-}" ]]; then
      mkdir -p "$OUT/$name/rust"
      # One Cargo target directory for every configuration (dependencies
      # build once); the library is copied out after each build.
      (cd "$UPSTREAM_DIR" && CARGO_TARGET_DIR="$OUT/rust-target" CARGO_BUILD_JOBS="${CARGO_JOBS:-2}" \
        python3 build.py build --release --target thumbv7em-none-eabihf --crate-type staticlib \
        --features "$features" >"$OUT/$name/rust/build.log" 2>&1)
      cp "$OUT/rust-target/thumbv7em-none-eabihf/release-embedded/libsedsnet.a" "$lib"
    fi
    link_fw "$name" "rust" "$defines" "$lib"
  fi
done

echo
echo "Sizes (bytes; flash = text + data):"
cat "$REPORT"
echo
echo "Per configuration: undefined.txt (symbols libsedsnet.a needs from the board and runtime),"
echo "largest-c++.txt (largest symbols in the C++ firmware), fw-*.map (linker maps) under $OUT/<config>/."
