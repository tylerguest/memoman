#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
RAYLIB_DIR=${RAYLIB_DIR:-../raylib}
RAYLIB_DIR=$(cd "$RAYLIB_DIR" && pwd)
RUNS=${RUNS:-3}
ARENA_MB=${ARENA_MB:-16}
if ! [[ "$ARENA_MB" =~ ^[1-9][0-9]*$ ]]; then echo "ARENA_MB must be a positive integer" >&2; exit 2; fi
bench/fetch.sh tlsf o1heap >&2
if ! [[ "$RUNS" =~ ^[1-9][0-9]*$ ]]; then echo "RUNS must be a positive integer" >&2; exit 2; fi
while read -r expected path; do
  actual=$(sha256sum "$RAYLIB_DIR/$path" | cut -d' ' -f1)
  if [[ "$actual" != "$expected" ]]; then
    echo "Raylib room fixture hash mismatch: $path" >&2
    exit 2
  fi
done < bench/raylib/assets.sha256
RAYLIB_COMMIT=$(git -C "$RAYLIB_DIR" rev-parse HEAD 2>/dev/null || echo unknown)
cmake -S bench/raylib -B build/raylib-room-stream \
  -DRAYLIB_SOURCE_DIR="$RAYLIB_DIR" -DRAYLIB_WINDOWED_ONLY=OFF \
  -DROOM_STREAM_ARENA_MB="$ARENA_MB" \
  -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build/raylib-room-stream --target raylib_room_stream_benchmark --parallel >&2
RESULT_FILE=${RESULT_FILE:-build/raylib-room-stream/latest.jsonl}
RAW=${RESULT_FILE%.jsonl}.pairs.jsonl
mkdir -p "$(dirname "$RESULT_FILE")"
: > "$RAW"
for ((run=1;run<=RUNS;run++)); do
  first=$((run%4))
  if build/raylib-room-stream/raylib_room_stream_benchmark --benchmark "$RAYLIB_DIR" "$first" >> "$RAW"; then
    echo "room stream pair $run/$RUNS: done" >&2
  else
    echo "room stream pair $run/$RUNS: FAILED" >&2
  fi
done
python3 - "$RAW" "$RESULT_FILE" "$RAYLIB_COMMIT" <<'PY'
import copy, json, statistics, sys
raw, output, raylib_commit = sys.argv[1:]
rows = [json.loads(line) for line in open(raw) if line.strip()]
if not rows:
    raise SystemExit("no room-stream results")
result = copy.deepcopy(rows[-1])
result["paired_runs"] = len(rows)
result["raylib_commit"] = raylib_commit
stable_top = ("fingerprints_match", "route_transitions", "rooms_visited", "room_revisits", "blocked_gate_checks")
stable_backend = ("alloc_calls", "free_calls", "failures", "load_failures",
                  "requested_total_bytes", "peak_live_requested_bytes", "peak_used_block_bytes",
                  "final_live_bytes", "control_bytes", "usable_capacity_bytes", "final_free_bytes", "oom_count",
                  "peak_request_size_bytes", "route_completed", "allocator_version", "decoded_asset_total_bytes", "fingerprint", "validation_ok")
same_across_pairs = all(all(r[k] == rows[0][k] for k in stable_top) for r in rows)
same_across_pairs = same_across_pairs and all(
    all(r[b][k] == rows[0][b][k] for k in stable_backend) for r in rows
    for b in ("baseline", "memoman", "conte_tlsf", "o1heap"))
result["deterministic_across_pairs"] = same_across_pairs
result["all_ok"] = all(r.get("all_ok") for r in rows) and same_across_pairs
result["fingerprints_match"] = all(r.get("fingerprints_match") for r in rows)
for backend in ("baseline", "memoman", "conte_tlsf", "o1heap"):
    metrics = result[backend]
    for timing in ("load_time_ns", "transition_time_ns", "allocator_call_ns"):
        for percentile in ("p50", "p95", "p99"):
            metrics[timing][percentile] = int(statistics.median(
                r[backend][timing][percentile] for r in rows))
with open(output, "w") as f:
    f.write(json.dumps(result, separators=(",", ":")) + "\n")
print(json.dumps(result, separators=(",", ":")))
if not result["all_ok"]:
    raise SystemExit(1)
PY
echo "result: $RESULT_FILE" >&2
