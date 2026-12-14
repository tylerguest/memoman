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
#      and the same on wasm32 (scripts/wasm_tools.sh) -> docs/bench/codesize_wasm.json
#   5. draw the charts (bench/plot.py)             -> docs/bench/*.svg
#      and collect the deterministic metrics       -> docs/bench/bench_metrics.json
#
# Env:
#   CPU=N        CPU to pin the timing run to (default 2; empty = no pinning)
#   TAIL_ONLY=1  build and run only the tail benchmark, preserving each process result
#   SIZE_ONLY=1  build linked code size probes without timing runs
#   BENCH_OPT=   C optimization flags (default -O2)
#   BATCHES=N    timed batches per size range (default 2000)
#   REPEATS=N    independent process repetitions with rotated allocator order (default 7)
#   OUT=dir      output directory, relative to the caller (default docs/bench)
#   RAW_DIR=dir  retained per-process JSON (default build/bench-runs/<RUN_ID>)
#   SAMPLE_LIMIT=N chart JSON samples retained per range after aggregation (default 2000; 0 removes arrays)
#   BUILD_DIR=dir isolated compiler-output directory (default bench/build)
#   MEMOMAN_CFLAGS=...  memoman's layout (src/memoman.c). Default: max block 2^17 and 16 classes per tier,
#                matching rlsf's Tlsf<u16, u16, 12, 16> here; MEMOMAN_CFLAGS= (empty) is the default layout
#   REQUIRE_ALL_ALLOCATORS=0  allow a partial local run; default requires all pinned comparators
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
REPEATS=${REPEATS:-7}
OUT=${OUT:-$(cd "$ROOT" && pwd)/docs/bench}
CC=${CC:-gcc}
B=${BUILD_DIR:-build}
RUN_ID=${RUN_ID:-$(date -u +%Y%m%dT%H%M%SZ)}
if ! [[ "$REPEATS" =~ ^[1-9][0-9]*$ ]]; then echo "REPEATS must be a positive integer" >&2; exit 2; fi
SAMPLE_LIMIT=${SAMPLE_LIMIT:-2000}
if ! [[ "$SAMPLE_LIMIT" =~ ^[0-9]+$ ]]; then echo "SAMPLE_LIMIT must be zero or a positive integer" >&2; exit 2; fi
RAW_DIR=${RAW_DIR:-$(cd "$ROOT" && pwd)/build/bench-runs/$RUN_ID}
TP=third_party
CFLAGS="${BENCH_OPT:--O2} -DNDEBUG -fno-plt -ffunction-sections -fdata-sections"

./fetch.sh
mkdir -p "$B" "$OUT" "$RAW_DIR"

memoman_version=$(git -C "$ROOT" describe --always --dirty 2>/dev/null || echo unknown)

# Each allocator once: name -> extra cflags, and name -> adapter + allocator sources.
declare -A FLAGS SRCS
export MEMOMAN_CFLAGS=${MEMOMAN_CFLAGS--DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4}
FLAGS[memoman]="-std=c99 -I$ROOT/src -DBENCH_MEMOMAN_VERSION=\"$memoman_version\" $MEMOMAN_CFLAGS"
SRCS[memoman]="adapters/memoman.c $ROOT/src/memoman.c"
FLAGS[tlsf]="-I$TP/tlsf"
SRCS[tlsf]="adapters/tlsf.c $TP/tlsf/tlsf.c"
FLAGS[o1heap]="-std=c11 -I$TP/o1heap/o1heap"
SRCS[o1heap]="adapters/o1heap.c $TP/o1heap/o1heap/o1heap.c"
FLAGS[umm]="-Iadapters/umm_cfg -I$TP/umm_malloc/src"
SRCS[umm]="adapters/umm.c $TP/umm_malloc/src/umm_malloc.c"
FLAGS[dlmalloc]="-DONLY_MSPACES=1 -DHAVE_MMAP=0 -DHAVE_MORECORE=0 -DUSE_LOCKS=0 -DNO_MALLINFO=1"
SRCS[dlmalloc]="adapters/dlmalloc.c $TP/dlmalloc/malloc.c"
FLAGS[glibc]=""
SRCS[glibc]="adapters/glibc.c"

# name -> "objects" (adapter + allocator sources compiled to objects)
declare -A OBJS
build() { # <name>
  local name=$1 flags=${FLAGS[$1]}
  local objs=() src obj i=0
  # shellcheck disable=SC2086
  for src in ${SRCS[$name]}; do
    i=$((i + 1))
    obj="$B/$name-$i-$(basename "${src%.c}").o"
    # shellcheck disable=SC2086
    if ! $CC $CFLAGS $flags -w -c "$src" -o "$obj" 2>"$B/$name.build.log"; then
      echo "warning: $name failed to build, skipped (see bench/$B/$name.build.log)" >&2
      return 1
    fi
    objs+=("$obj")
  done
  OBJS[$name]="${objs[*]}"
}

for name in memoman tlsf o1heap umm dlmalloc glibc; do build "$name" || true; done

# rustup installs to ~/.cargo/bin, which may not be on PATH.
if ! command -v cargo >/dev/null && [ -x "$HOME/.cargo/bin/cargo" ]; then PATH=$HOME/.cargo/bin:$PATH; fi
if command -v cargo >/dev/null; then
  echo "building rlsf (cargo)"
  if cargo build -q --release --locked --manifest-path rlsf_ffi/Cargo.toml --target-dir "$B/cargo"; then
    FLAGS[rlsf]=""
    SRCS[rlsf]="adapters/rlsf.c"
    if build rlsf; then
      RLSF_LIB=$B/cargo/release/librlsf_ffi.a
      OBJS[rlsf]="${OBJS[rlsf]} $RLSF_LIB"
    fi
    if cargo build -q --release --locked --manifest-path rlsf_ffi/Cargo.toml --target-dir "$B/cargo" --target wasm32-wasip1; then
      RLSF_WASM=$B/cargo/wasm32-wasip1/release/librlsf_ffi.a
    else
      echo "warning: rlsf not built for wasm32 (rustup target add wasm32-wasip1), left out of its size chart" >&2
    fi
  else
    echo "warning: rlsf failed to build, skipped" >&2
  fi
else
  echo "warning: cargo not found, rlsf skipped (install Rust to include it)" >&2
fi

if [ "${REQUIRE_ALL_ALLOCATORS:-1}" = 1 ]; then
  missing=()
  for name in memoman tlsf rlsf o1heap umm dlmalloc glibc; do
    [ -n "${OBJS[$name]:-}" ] || missing+=("$name")
  done
  if ((${#missing[@]})); then
    echo "error: required allocator(s) unavailable: ${missing[*]} (inspect build logs; install cargo for rlsf). Set REQUIRE_ALL_ALLOCATORS=0 only for exploratory partial runs." >&2
    exit 1
  fi
fi

# Timing run.
if [ "${SIZE_ONLY:-0}" != 1 ]; then
  all_objs=()
  for name in "${!OBJS[@]}"; do
    # shellcheck disable=SC2206
    all_objs+=(${OBJS[$name]})
  done
  $CC $CFLAGS -std=c11 -I. -c stress.c -o "$B/stress.o"
  $CC -o "$B/stress" "$B/stress.o" "${all_objs[@]}" -lpthread -ldl
  runner=()
  if [ -n "$CPU" ]; then
    command -v taskset >/dev/null || { echo "CPU pinning requires taskset" >&2; exit 2; }
    runner=(taskset -c "$CPU")
  fi
  modes=(mixed natural align capacity tail)
  if [ "${TAIL_ONLY:-0}" = 1 ]; then modes=(tail); fi
  for mode in "${modes[@]}"; do
    for ((rep=0; rep<REPEATS; rep++)); do
      echo "running stress benchmark: $mode (run $((rep + 1))/$REPEATS, order offset $rep)"
      mkdir -p "$RAW_DIR/run-$((rep + 1))"
      "${runner[@]}" env BENCH_ORDER_OFFSET="$rep" "$B/stress" "$mode" "$BATCHES" \
        >"$RAW_DIR/run-$((rep + 1))/stress_$mode.json"
    done
  done
fi

if [ "${SIZE_ONLY:-0}" = 1 ] || [ "${TAIL_ONLY:-0}" = 1 ]; then
  {
    printf 'commit=%s\n' "$(git -C "$ROOT" rev-parse HEAD)"
    printf 'c_flags=%s\nmemoman_flags=%s\n' "$CFLAGS" "$MEMOMAN_CFLAGS"
    printf 'rust_opt_level=%s\n' "${CARGO_PROFILE_RELEASE_OPT_LEVEL:-3}"
    printf 'cpu=%s\nrepeats=%s\nequal_total_budget=true\n' "$CPU" "$REPEATS"
    if command -v rustc >/dev/null; then rustc --version; fi
    sha256sum "$ROOT/src/memoman.c" size_probe.c rlsf_ffi/Cargo.lock
  } >"$OUT/metadata.txt"
fi

if [ "${TAIL_ONLY:-0}" = 1 ]; then
  echo "Tail diagnostics in $RAW_DIR"
  exit 0
fi

# Code size: the probe linked with one allocator, minus the probe linked with none (BENCH_NULL).
# codesize <out.json> <arch> <section> <rlsf staticlib or ""> <compiler command...>
LDGC="-Wl,--gc-sections"
codesize() {
  local out=$1 arch=$2 section=$3 rlsf=$4 d=$B/size-$2 name extra null first=1
  shift 4
  mkdir -p "$d"
  sec() { "$SIZE" -A "$1" | awk -v s="$section" '$1==s{print $2}'; }
  # shellcheck disable=SC2086
  "$@" -I. -DBENCH_NULL size_probe.c -o "$d/null" $LDGC
  null=$(sec "$d/null")
  {
    printf '{"arch":"%s","compiler":"%s","allocators":[' "$arch" "$("$1" --version | head -1 | sed 's/ (http[^)]*)//')"
    for name in memoman tlsf rlsf o1heap umm dlmalloc; do
      [ -n "${SRCS[$name]:-}" ] || continue
      extra=
      if [ "$name" = rlsf ]; then
        [ -n "$rlsf" ] || continue
        extra=$rlsf
      fi
      # shellcheck disable=SC2086
      if "$@" ${FLAGS[$name]} -w -I. -DBENCH_ADAPTER="bench_$name" size_probe.c ${SRCS[$name]} $extra \
        -o "$d/$name" $LDGC 2>"$d/$name.log"; then
        [ $first -eq 1 ] || printf ','
        first=0
        printf '{"key":"%s","code_bytes":%d}' "$name" $(($(sec "$d/$name") - null))
      else
        echo "warning: $name failed to build for $arch (see bench/$d/$name.log)" >&2
      fi
    done
    printf ']}\n'
  } >"$out"
}

# shellcheck disable=SC2086
SIZE=size codesize "$OUT/codesize.json" "$(uname -m)" .text "${RLSF_LIB:-}" $CC $CFLAGS

# The same on wasm32 (rlsf's README charts it too). libc is static there, so memcpy/memset count where an
# allocator calls them (printf is stubbed in size_probe.c).
# shellcheck source=../scripts/wasm_tools.sh
if . "$ROOT/scripts/wasm_tools.sh"; then
  # shellcheck disable=SC2086
  SIZE=$WASI/bin/llvm-size codesize "$OUT/codesize_wasm.json" wasm32 CODE "${RLSF_WASM:-}" $WASI_CC ${CFLAGS/-fno-plt/}
else
  echo "warning: wasm tools unavailable, wasm32 code size skipped" >&2
fi

if [ "${SIZE_ONLY:-0}" != 1 ]; then
  python3 aggregate.py "$RAW_DIR" "$OUT" "$REPEATS" "$SAMPLE_LIMIT"
  python3 plot.py "$OUT"
fi
echo "results in $OUT"
