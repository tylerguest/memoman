#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Builds and runs the baseline example programs and writes one JSON line per
# example to results/<commit>.jsonl (first line: run metadata). SCENE_STREAM=1
# adds the bounded scene-stream comparison; ROOM_STREAM=1 adds the Raylib room
# asset lifecycle comparison; RAYLIB_DIR adds Raylib integrations.
# Compare two runs with: diff <(jq -S . results/A.jsonl) <(jq -S . results/B.jsonl)
#
# Env:
#   CPU=N   pin single-threaded examples to CPU N (default 2; empty = no pinning)
#   OUT=f   output file (default results/<short-sha>[-dirty].jsonl)
#   SCENE_STREAM=1  run the fixed-arena Memoman / Conte TLSF scene benchmark
#   SCENE_STREAM_RUNS=N  paired runs to append (default 3 when enabled)
#   ROOM_STREAM=1  run deterministic Raylib room load/revisit/unload comparisons
#   ROOM_STREAM_RUNS=N  paired runs to aggregate (default 3 when enabled)
set -euo pipefail

cd "$(dirname "$0")/.."

CPU=${CPU-2}
EXAMPLES=(multi_heap frame_loop mcu_queue doc_store)
SINGLE_THREADED=(frame_loop mcu_queue doc_store)

make --no-print-directory examples >/dev/null

sha=$(git rev-parse --short HEAD 2>/dev/null || echo nogit)
if [ -n "$(git status --porcelain --untracked-files=no 2>/dev/null)" ]; then sha="$sha-dirty"; fi
status=0
mkdir -p results
OUT=${OUT:-results/$sha.jsonl}

# Identifies the allocator itself, independent of example/script changes.
src_hash=$(cat src/*.c src/*.h | git hash-object --stdin | cut -c1-10)
cpu_model=$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | cut -d: -f2- | sed 's/^ *//' || echo unknown)
compiler=$(${CC:-gcc} --version | head -1)
printf '{"run":{"commit":"%s","memoman_src":"%s","date":"%s","cpu":"%s","compiler":"%s","pinned_cpu":"%s"}}\n' \
  "$sha" "$src_hash" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$cpu_model" "$compiler" "$CPU" > "$OUT"

# Footprint of the allocator itself (REVIEW.md #13, #17, #20): code/data size and
# per-function stack frames at -O2, from one compile with -fstack-usage.
fp_dir=$(mktemp -d)
if ${CC:-gcc} -std=c99 -Isrc -O2 -DNDEBUG -fstack-usage -c src/memoman.c -o "$fp_dir/memoman.o"; then
  read -r text data bss _ < <(size "$fp_dir/memoman.o" | tail -n 1)
  stack_validate=$(awk -F'\t' '$1 ~ /:mm_validate$/ {print $2}' "$fp_dir/memoman.su")
  read -r stack_max stack_max_fn < <(awk -F'\t' '{n=split($1,a,":"); print $2, a[n]}' "$fp_dir/memoman.su" | sort -n -r | head -n 1)
  printf '{"example":"footprint","opt":"-O2","text_bytes":%s,"data_bytes":%s,"bss_bytes":%s,"stack_mm_validate":%s,"stack_max":%s,"stack_max_fn":"%s"}\n' \
    "$text" "$data" "$bss" "${stack_validate:-null}" "$stack_max" "$stack_max_fn" >> "$OUT"
  echo "footprint: done"
else
  echo '{"example":"footprint","error":"build_failed"}' >> "$OUT"
  status=1
fi
rm -rf "$fp_dir"

for ex in "${EXAMPLES[@]}"; do
  runner=()
  if [ -n "$CPU" ] && command -v taskset >/dev/null && [[ " ${SINGLE_THREADED[*]} " == *" $ex "* ]]; then
    runner=(taskset -c "$CPU")
  fi
  if line=$("${runner[@]}" "examples/bin/$ex" | tail -n 1); then
    :
  else
    echo "warning: $ex exited non-zero (integrity or validation error)" >&2
    status=1
  fi
  if [ -z "$line" ]; then
    line="{\"example\":\"$ex\",\"error\":\"no_output\"}"
    status=1
  fi
  echo "$line" >> "$OUT"
  echo "$ex: done"
done

if [[ "${SCENE_STREAM:-0}" == "1" ]]; then
  if RUNS="${SCENE_STREAM_RUNS:-3}" scripts/run_scene_stream_benchmark.sh >> "$OUT"; then
    echo "scene_stream: done"
  else
    echo '{"example":"scene_stream","error":"benchmark_failed"}' >> "$OUT"
    echo "warning: scene_stream failed" >&2
    status=1
  fi
fi

if [[ "${ROOM_STREAM:-0}" == "1" ]]; then
  room_start_lines=$(wc -l < "$OUT")
  if RUNS="${ROOM_STREAM_RUNS:-3}" scripts/run_raylib_room_stream_benchmark.sh >> "$OUT"; then
    echo "raylib_room_stream: done"
  else
    room_end_lines=$(wc -l < "$OUT")
    if [[ "$room_end_lines" == "$room_start_lines" ]]; then
      echo '{"example":"raylib_room_stream","error":"benchmark_failed"}' >> "$OUT"
    fi
    echo "warning: raylib_room_stream reported a failed workload" >&2
    status=1
  fi
fi

if [[ -n "${RAYLIB_DIR:-}" ]]; then
  if line=$(scripts/run_raylib_benchmark.sh); then
    echo "$line" >> "$OUT"
    echo "raylib_images: done"
  else
    echo '{"example":"raylib_images","error":"benchmark_failed"}' >> "$OUT"
    echo "warning: raylib_images failed" >&2
    status=1
  fi
fi

echo "results: $OUT"
exit $status
