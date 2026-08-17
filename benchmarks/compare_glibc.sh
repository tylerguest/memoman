#!/usr/bin/env bash
#
# compare_glibc.sh — pinned, alternating, repeated 30s soak comparison.
#
# Runs the memoman soak harness (tests/test_soak.c) in time mode against
# memoman and system glibc malloc, alternating which backend runs first per
# round, pinning each process to one CPU, and reports median / min / max /
# range / stddev of throughput across N rounds.
#
# Reproduces the numbers documented in BENCHMARKS.md.
#
# Usage:
#   ROUNDS=7 CPU=3 SOAK_SECONDS=30 ./benchmarks/compare_glibc.sh
#
# Env:
#   ROUNDS    number of alternating rounds (default: 5)
#   SOAK_SECONDS   soak duration per backend (default: 30)
#   CPU       CPU to pin each run to (default: 3)
#   FLAGS     CFLAGS used to build the soak binary (default: "-O3 -DNDEBUG")
#
set -u

ROUNDS=${ROUNDS:-5}
SOAK_SECONDS=${SOAK_SECONDS:-30}
CPU=${CPU:-3}
FLAGS=${FLAGS:--O3 -DNDEBUG}

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SOAK_BIN=$(mktemp /tmp/mm_soak_bench.XXXXXX)
trap 'rm -f "$SOAK_BIN"' EXIT

echo "== memoman vs glibc malloc: $ROUNDS rounds, ${SOAK_SECONDS}s each, pinned to CPU $CPU =="
echo "flags: $FLAGS"
echo "hw: $(grep -m1 'model name' /proc/cpuinfo | sed 's/.*: //')"
echo "cc: $(gcc --version | head -1)"
echo "glibc: $(ldd --version | head -1)"
echo

gcc $FLAGS -o "$SOAK_BIN" "$ROOT/src/memoman.c" "$ROOT/tests/test_soak.c" || { echo "build failed" >&2; exit 1; }

MM_OPS=()
MALLOC_OPS=()

for i in $(seq 1 "$ROUNDS"); do
  # Alternate execution order each round so neither backend always runs first.
  if [ $((i % 2)) -eq 1 ]; then
    ORDER=(memoman malloc)
  else
    ORDER=(malloc memoman)
  fi
  echo "--- round $i/$ROUNDS (order: ${ORDER[0]} -> ${ORDER[1]}) ---"
  for backend in "${ORDER[@]}"; do
    line=$(taskset -c "$CPU" env \
      MM_SOAK_BACKEND="$backend" \
      MM_SOAK_SECONDS="$SOAK_SECONDS" \
      MM_SOAK_RT=1 MM_SOAK_CPU="$CPU" \
      MM_SOAK_VERBOSE=0 \
      "$SOAK_BIN" 2>/dev/null | grep "MM_SOAK_TIME_DONE" | tail -1)
    steps=$(echo "$line" | sed -n 's/.*steps=\([0-9]*\).*/\1/p')
    if [ -z "$steps" ]; then
      echo "  $backend: FAILED (no MM_SOAK_TIME_DONE line)" >&2
      continue
    fi
    ops=$((steps / SOAK_SECONDS))
    echo "  $backend: ${ops} ops/s"
    if [ "$backend" = "memoman" ]; then MM_OPS+=("$ops"); else MALLOC_OPS+=("$ops"); fi
  done
done

echo
echo "== results (ops/s) =="
python3 - "${#MM_OPS[@]}" "${MM_OPS[@]}" "${MALLOC_OPS[@]}" <<'PY'
import sys, statistics

n_mm = int(sys.argv[1])
mm = sorted(int(x) for x in sys.argv[2:2 + n_mm])
ma = sorted(int(x) for x in sys.argv[2 + n_mm:])

def row(name, vals):
    n = len(vals)
    if n == 0:
        return f"{name}: no runs recorded"
    med = statistics.median(vals)
    rng = vals[-1] - vals[0]
    sd = statistics.stdev(vals) if n > 1 else 0
    return f"{name}: median={med:,.0f} min={vals[0]:,.0f} max={vals[-1]:,.0f} range={rng:,.0f} stddev={sd:,.0f} (n={n})"

print(row("memoman", mm))
print(row("malloc ", ma))

if mm and ma:
    mm_med = statistics.median(mm)
    ma_med = statistics.median(ma)
    pct = (mm_med - ma_med) / ma_med * 100.0
    print(f"\nmedian difference: memoman is {pct:+.1f}% vs glibc malloc")
    # Rough noise check: does the median gap exceed each backend's own spread?
    mm_half = (mm[-1] - mm[0]) / 2.0
    ma_half = (ma[-1] - ma[0]) / 2.0
    gap = abs(mm_med - ma_med)
    print(f"gap={gap:,.0f} ops/s vs half-range memoman={mm_half:,.0f} malloc={ma_half:,.0f}")
    if gap > mm_half + ma_half:
        print("verdict: median gap exceeds combined run-to-run spread (result stable)")
    else:
        print("verdict: median gap is within run-to-run spread (treat as noise)")
PY