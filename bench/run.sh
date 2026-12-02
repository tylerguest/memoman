#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Comparison benchmark (`make bench-compare`):
#   1. fetch the pinned third-party allocators (bench/fetch.sh)
#   2. build each allocator with its adapter; rlsf only if cargo is available
#   3. run bench/stress pinned to one CPU in every mode
#        mixed, natural  cost per free+allocate pair, rlsf's methodology
#        align           cost per fixed alignment (8/16/32 B)
#        capacity        arena filled before the first failure (deterministic)
#        tail            single-call percentiles
#                                                  -> docs/bench/stress_<mode>.json
#   4. measure linked code size of init/alloc/free -> docs/bench/codesize.json
#   5. draw the charts (bench/plot.py)             -> docs/bench/*.svg
#      and collect the deterministic metrics       -> docs/bench/bench_metrics.json
#
# Env:
#   CPU=N        CPU to pin the timing run to (default 2; empty = no pinning)
#   BATCHES=N    timed batches per size range (default 2000)
#   OUT=dir      output directory, relative to the caller (default docs/bench)
set -euo pipefail

# OUT is relative to the caller's directory; everything else to bench/.
if [ -n "${OUT:-}" ]; then
  mkdir -p "$OUT"
  OUT=$(cd "$OUT" && pwd)
fi
cd "$(dirname "$0")"
ROOT=..
CPU=${CPU-2}
BATCHES=${BATCHES:-2000}
OUT=${OUT:-$(cd "$ROOT" && pwd)/docs/bench}
CC=${CC:-gcc}
B=build
TP=third_party
CFLAGS="-O2 -DNDEBUG -fno-plt -ffunction-sections -fdata-sections"

./fetch.sh
rm -rf "$B"
mkdir -p "$B" "$OUT"

memoman_version=$(git -C "$ROOT" describe --always --dirty 2>/dev/null || echo unknown)

# name -> "objects" (adapter + allocator sources compiled to objects)
declare -A OBJS
build() { # <name> <extra-cflags> <sources...>
  local name=$1 flags=$2
  shift 2
  local objs=() src obj i=0
  for src in "$@"; do
    i=$((i + 1))
    obj="$B/$name-$i-$(basename "${src%.c}").o"
    # shellcheck disable=SC2086
    if ! $CC $CFLAGS $flags -w -c "$src" -o "$obj" 2>"$B/$name.build.log"; then
      echo "warning: $name failed to build, skipped (see bench/$B/$name.build.log)" >&2
      return 0
    fi
    objs+=("$obj")
  done
  OBJS[$name]="${objs[*]}"
}

build memoman "-std=c99 -I$ROOT/src -DBENCH_MEMOMAN_VERSION=\"$memoman_version\"" \
  adapters/memoman.c "$ROOT/src/memoman.c"
build tlsf "-I$TP/tlsf" adapters/tlsf.c "$TP/tlsf/tlsf.c"
build o1heap "-std=c11 -I$TP/o1heap/o1heap" adapters/o1heap.c "$TP/o1heap/o1heap/o1heap.c"
build umm "-Iadapters/umm_cfg -I$TP/umm_malloc/src" adapters/umm.c "$TP/umm_malloc/src/umm_malloc.c"
build dlmalloc "-DONLY_MSPACES=1 -DHAVE_MMAP=0 -DHAVE_MORECORE=0 -DUSE_LOCKS=0 -DNO_MALLINFO=1" \
  adapters/dlmalloc.c "$TP/dlmalloc/malloc.c"
build glibc "" adapters/glibc.c

# rustup installs to ~/.cargo/bin, which may not be on PATH.
if ! command -v cargo >/dev/null && [ -x "$HOME/.cargo/bin/cargo" ]; then PATH=$HOME/.cargo/bin:$PATH; fi
if command -v cargo >/dev/null; then
  echo "building rlsf (cargo)"
  if cargo build -q --release --manifest-path rlsf_ffi/Cargo.toml --target-dir "$B/cargo"; then
    build rlsf "" adapters/rlsf.c
    OBJS[rlsf]="${OBJS[rlsf]} $B/cargo/release/librlsf_ffi.a"
  else
    echo "warning: rlsf failed to build, skipped" >&2
  fi
else
  echo "warning: cargo not found, rlsf skipped (install Rust to include it)" >&2
fi

# Timing run.
all_objs=()
for name in "${!OBJS[@]}"; do
  # shellcheck disable=SC2206
  all_objs+=(${OBJS[$name]})
done
$CC $CFLAGS -std=c11 -I. -c stress.c -o "$B/stress.o"
$CC -o "$B/stress" "$B/stress.o" "${all_objs[@]}" -lpthread -ldl
runner=()
if [ -n "$CPU" ] && command -v taskset >/dev/null; then runner=(taskset -c "$CPU"); fi
for mode in mixed natural align capacity tail; do
  echo "running stress benchmark: $mode"
  "${runner[@]}" "$B/stress" "$mode" "$BATCHES" >"$OUT/stress_$mode.json"
done

# Code size: .text of the probe linked with one allocator, minus the null probe.
LDGC="-Wl,--gc-sections"
$CC $CFLAGS -I. -DBENCH_NULL size_probe.c -o "$B/probe_null" $LDGC
null_text=$(size -A "$B/probe_null" | awk '$1==".text"{print $2}')
{
  printf '{"arch":"%s","cflags":"%s","compiler":"%s","allocators":[' \
    "$(uname -m)" "$CFLAGS" "$($CC --version | head -1)"
  first=1
  for name in memoman tlsf rlsf o1heap umm dlmalloc; do
    [ -n "${OBJS[$name]:-}" ] || continue
    adapter=bench_$name
    # shellcheck disable=SC2086
    if $CC $CFLAGS -I. -DBENCH_ADAPTER="$adapter" size_probe.c ${OBJS[$name]} -o "$B/probe_$name" $LDGC \
      -lpthread -ldl 2>"$B/probe_$name.log"; then
      text=$(size -A "$B/probe_$name" | awk '$1==".text"{print $2}')
      [ $first -eq 1 ] || printf ','
      first=0
      printf '{"key":"%s","code_bytes":%d}' "$name" $((text - null_text))
    fi
  done
  printf ']}\n'
} >"$OUT/codesize.json"

python3 plot.py "$OUT"
echo "results in $OUT"
