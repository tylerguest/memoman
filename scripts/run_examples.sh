#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Builds and runs the baseline example programs and writes one JSON line per
# example to results/<commit>.jsonl (first line: run metadata).
# Compare two runs with: diff <(jq -S . results/A.jsonl) <(jq -S . results/B.jsonl)
#
# Env:
#   CPU=N   pin single-threaded examples to CPU N (default 2; empty = no pinning)
#   OUT=f   output file (default results/<short-sha>[-dirty].jsonl)
set -euo pipefail

cd "$(dirname "$0")/.."

CPU=${CPU-2}
EXAMPLES=(multi_heap frame_loop mcu_queue doc_store)
SINGLE_THREADED=(frame_loop mcu_queue doc_store)

make --no-print-directory examples >/dev/null

sha=$(git rev-parse --short HEAD 2>/dev/null || echo nogit)
if [ -n "$(git status --porcelain --untracked-files=no 2>/dev/null)" ]; then sha="$sha-dirty"; fi
mkdir -p results
OUT=${OUT:-results/$sha.jsonl}

# Identifies the allocator itself, independent of example/script changes.
src_hash=$(cat src/*.c src/*.h | git hash-object --stdin | cut -c1-10)
cpu_model=$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | cut -d: -f2- | sed 's/^ *//' || echo unknown)
compiler=$(${CC:-gcc} --version | head -1)
printf '{"run":{"commit":"%s","memoman_src":"%s","date":"%s","cpu":"%s","compiler":"%s","pinned_cpu":"%s"}}\n' \
  "$sha" "$src_hash" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$cpu_model" "$compiler" "$CPU" > "$OUT"

status=0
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

echo "results: $OUT"
exit $status
