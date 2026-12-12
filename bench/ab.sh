#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# A/B check for allocator changes (REVIEW step 6a): two builds of memoman.c, compared on
#   - code linked for init/alloc/free, x86-64 and wasm32, measured as bench/run.sh does, plus bytes per
#     function (x86-64);
#   - speed: plain, mixed, 8/16/32 B (mean of range medians) and allocate p99/p99.9 in ticks, the median of
#     RUNS interleaved runs, each build linked with rlsf as a same-run control;
#   - control bytes and usable capacity on the same 70 KiB arena.
#
# Usage: bench/ab.sh [base.c [new.c]]   default: HEAD's src/memoman.c against the working tree
# Env: RUNS (default 5), CPU (default 2; empty = no pinning), MEMOMAN_CFLAGS as in bench/run.sh,
#      BASE_MEMOMAN_CFLAGS / NEW_MEMOMAN_CFLAGS override MEMOMAN_CFLAGS for either build.
#      BASE_ADAPTER: the base build's adapter (default adapters/memoman.c, which the new build uses)
set -euo pipefail
cd "$(dirname "$0")"
ROOT=..
D=build-ab
mkdir -p "$D"
if [ $# -ge 1 ]; then cp "$1" "$D/base.c"; else git -C "$ROOT" show HEAD:src/memoman.c >"$D/base.c"; fi
cp "${2:-$ROOT/src/memoman.c}" "$D/new.c"
cp "${BASE_ADAPTER:-adapters/memoman.c}" "$D/base.adapter.c"
cp adapters/memoman.c "$D/new.adapter.c"
RUNS=${RUNS:-5}
CPU=${CPU-2}
MEMOMAN_CFLAGS=${MEMOMAN_CFLAGS--DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4}
CFLAGS="-O2 -DNDEBUG -fno-plt -ffunction-sections -fdata-sections"
# memoman.c includes memoman.h from its own directory.
MM="-std=c99 -I$ROOT/src -DBENCH_MEMOMAN_VERSION=\"ab\" -w"

./fetch.sh >/dev/null
if ! command -v cargo >/dev/null && [ -x "$HOME/.cargo/bin/cargo" ]; then PATH=$HOME/.cargo/bin:$PATH; fi
cargo build -q --release --manifest-path rlsf_ffi/Cargo.toml --target-dir "$D/cargo"
gcc $CFLAGS -std=c11 -I. -c stress.c -o "$D/stress.o"
gcc $CFLAGS -w -c adapters/rlsf.c -o "$D/rlsf.o"
. "$ROOT/scripts/wasm_tools.sh"

# size <cc...>: probe bytes of base and new, as bench/run.sh's codesize().
size_of() { # <size tool> <section> <file>
  "$1" -A "$3" | awk -v s="$2" '$1==s{print $2}'
}
for v in base new; do
  case "$v" in
    base) layout=${BASE_MEMOMAN_CFLAGS-$MEMOMAN_CFLAGS} ;;
    new) layout=${NEW_MEMOMAN_CFLAGS-$MEMOMAN_CFLAGS} ;;
  esac
  printf '%s\n' "$layout" >"$D/$v.flags"
  # shellcheck disable=SC2086
  gcc $CFLAGS $MM $layout -I. -DBENCH_ADAPTER=bench_memoman size_probe.c "$D/$v.adapter.c" "$D/$v.c" -o "$D/$v.x86" -Wl,--gc-sections
  # shellcheck disable=SC2086
  $WASI_CC ${CFLAGS/-fno-plt/} $MM $layout -I. -DBENCH_ADAPTER=bench_memoman size_probe.c "$D/$v.adapter.c" "$D/$v.c" -o "$D/$v.wasm" -Wl,--gc-sections
  # shellcheck disable=SC2086
  gcc $CFLAGS $MM $layout -c "$D/$v.c" -o "$D/$v.o"
  # shellcheck disable=SC2086
  gcc $CFLAGS $MM $layout -I. -I"$PWD" -c "$D/$v.adapter.c" -o "$D/$v.adapter.o"
  gcc -o "$D/$v.stress" "$D/stress.o" "$D/$v.o" "$D/$v.adapter.o" "$D/rlsf.o" "$D/cargo/release/librlsf_ffi.a" -lpthread -ldl
done
# shellcheck disable=SC2086
gcc $CFLAGS -I. -DBENCH_NULL size_probe.c -o "$D/null.x86" -Wl,--gc-sections
# shellcheck disable=SC2086
$WASI_CC ${CFLAGS/-fno-plt/} -I. -DBENCH_NULL size_probe.c -o "$D/null.wasm" -Wl,--gc-sections
for v in base new; do
  {
    echo "x86 $(($(size_of size .text "$D/$v.x86") - $(size_of size .text "$D/null.x86")))"
    echo "wasm $(($(size_of "$WASI/bin/llvm-size" CODE "$D/$v.wasm") - $(size_of "$WASI/bin/llvm-size" CODE "$D/null.wasm")))"
    nm -S -t d "$D/$v.x86" | awk '$3 ~ /^[tT]$/ && ($4 ~ /^(mm_|block_|insert_|remove_|control_|pool_|mapping_)/ || $4=="alloc") {print "fn " $4 " " $2+0}'
  } >"$D/$v.size"
done

runner=()
if [ -n "$CPU" ] && command -v taskset >/dev/null; then runner=(taskset -c "$CPU"); fi
for v in base new; do
  "${runner[@]}" "$D/$v.stress" capacity >"$D/$v.capacity.json" 2>/dev/null
done
for r in $(seq "$RUNS"); do
  order=(base new)
  if ((r % 2 == 0)); then order=(new base); fi
  for v in "${order[@]}"; do
    mkdir -p "$D/$v.run$r"
    for mode in natural mixed align tail; do
      "${runner[@]}" "$D/$v.stress" "$mode" 2000 >"$D/$v.run$r/stress_$mode.json" 2>/dev/null
    done
  done
done

python3 -B - "$D" "$RUNS" <<'EOF'
import json, sys, statistics as st
sys.path.insert(0, ".")
from plot import timing
d, runs = sys.argv[1], int(sys.argv[2])
size = {}
for v in ("base", "new"):
    size[v] = {}
    for line in open(f"{d}/{v}.size"):
        p = line.split()
        size[v][p[-2] if p[0] == "fn" else p[0]] = int(p[-1])
for v in ("base", "new"):
    print(f"{v} flags: {open(f'{d}/{v}.flags').read().strip()}")
print(f"{'code bytes':24}{'base':>8}{'new':>8}{'diff':>8}")
for k in ["x86", "wasm"] + sorted({k for v in size.values() for k in v} - {"x86", "wasm"},
                                    key=lambda k: -max(size[v].get(k, 0) for v in size)):
    b, n = size["base"].get(k, 0), size["new"].get(k, 0)
    if k in ("x86", "wasm") or b != n:
        print(f"{k:24}{b:>8}{n:>8}{n - b:>+8}")
capacity = {}
for v in ("base", "new"):
    with open(f"{d}/{v}.capacity.json") as report:
        capacity[v] = next(a for a in json.load(report)["allocators"] if a["name"] == "memoman")
print(f"\n{'70 KiB arena':24}{'base':>8}{'new':>8}")
print(f"{'control bytes':24}{capacity['base']['control_bytes']:>8}{capacity['new']['control_bytes']:>8}")
for b, n in zip(capacity["base"]["capacity"], capacity["new"]["capacity"], strict=True):
    assert (b["min"], b["max"]) == (n["min"], n["max"])
    label = f"fill %, {b['min']}–{b['max']} B"
    print(f"{label:24}{b['fill_pct']:>8.2f}{n['fill_pct']:>8.2f}")
keys = ["natural", "mixed", "align8", "align16", "align32", "alloc_p99", "alloc_p999"]
med = {}
for v in ("base", "new"):
    t = [timing(f"{d}/{v}.run{r}") for r in range(1, runs + 1)]
    for a in ("memoman", "rlsf"):
        med[(v, a)] = {k: st.median(x[a][k] for x in t) for k in keys}
print(f"\n{'ticks (median of ' + str(runs) + ')':24}{'base':>8}{'new':>8}{'diff':>8}   rlsf base/new")
for k in keys:
    b, n = med[("base", "memoman")][k], med[("new", "memoman")][k]
    rb, rn = med[("base", "rlsf")][k], med[("new", "rlsf")][k]
    print(f"{k:24}{b:>8.1f}{n:>8.1f}{100 * (n - b) / b:>+7.1f}%   {rb:.1f}/{rn:.1f}")
EOF
