#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
RAYLIB_DIR=${RAYLIB_DIR:-../raylib}
RAYLIB_DIR=$(cd "$RAYLIB_DIR" && pwd)
FRAMES=${FRAMES:-3000}
RUNS=${RUNS:-1}
if ! [[ "$RUNS" =~ ^[1-9][0-9]*$ ]]; then echo "RUNS must be a positive integer" >&2; exit 2; fi
RAYLIB_COMMIT=$(git -C "$RAYLIB_DIR" rev-parse HEAD 2>/dev/null || echo unknown)
CPU_MODEL=$(awk -F: '/model name/ {sub(/^ /,"",$2); print $2; exit}' /proc/cpuinfo 2>/dev/null || echo unknown)
cmake -S bench/raylib -B build/raylib-windowed \
  -DRAYLIB_SOURCE_DIR="$RAYLIB_DIR" -DRAYLIB_WINDOWED_ONLY=ON \
  -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build/raylib-windowed --target raylib_simple_particles_benchmark --parallel >&2
OUT=${OUT:-build/raylib-windowed/simple-particles.jsonl}
mkdir -p "$(dirname "$OUT")"
: > "$OUT"
for ((run=1; run<=RUNS; run++)); do
  build/raylib-windowed/raylib_simple_particles_benchmark "$FRAMES" "$RAYLIB_COMMIT" "$CPU_MODEL" | tee -a "$OUT"
done
echo "result: $OUT" >&2
