#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
RAYLIB_DIR=${RAYLIB_DIR:-../raylib}
RAYLIB_DIR=$(cd "$RAYLIB_DIR" && pwd)
RUNS=${RUNS:-3}
ARENA_MB=${ARENA_MB:-16}
# Optional: TRACE_EXPORT=build/traces/room writes one durable JSONL trace per scenario.
TRACE_EXPORT=${TRACE_EXPORT:-}
if ! [[ "$ARENA_MB" =~ ^[1-9][0-9]*$ ]]; then echo "ARENA_MB must be a positive integer" >&2; exit 2; fi
bench/fetch.sh tlsf o1heap >&2
"${CARGO:-cargo}" build --locked --manifest-path bench/rlsf_ffi/Cargo.toml --release \
  --features large-pool --target-dir build/rlsf-large-pool >&2
RLSF_LIBRARY=$(pwd)/build/rlsf-large-pool/release/librlsf_ffi.a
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
  -DRLSF_LIBRARY="$RLSF_LIBRARY" \
  -DROOM_STREAM_ARENA_MB="$ARENA_MB" \
  -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build/raylib-room-stream --target raylib_room_stream_benchmark --parallel >&2
RESULT_FILE=${RESULT_FILE:-build/raylib-room-stream/latest.jsonl}
RAW=${RESULT_FILE%.jsonl}.pairs.jsonl
mkdir -p "$(dirname "$RESULT_FILE")"
: > "$RAW"
SCENARIOS=(campaign backtrack large_asset_churn)
run_failed=0
for ((run=1;run<=RUNS;run++)); do
  for ((scenario=0;scenario<${#SCENARIOS[@]};scenario++)); do
    first=$(((run+scenario)%5))
    trace_args=()
    trace_path=""
    if [[ -n "$TRACE_EXPORT" && "$run" -eq 1 ]]; then
      trace_path="${TRACE_EXPORT}.${SCENARIOS[$scenario]}.jsonl"
      mkdir -p "$(dirname "$trace_path")"
      trace_args=(--trace-export "$trace_path")
      echo "exporting captured application trace: $trace_path" >&2
    elif [[ "$run" -eq 1 && "$scenario" -eq 0 ]]; then
      trace_path="build/raylib-room-stream/import-smoke.${SCENARIOS[$scenario]}.jsonl"
      mkdir -p "$(dirname "$trace_path")"
      trace_args=(--trace-export "$trace_path")
    fi
    if build/raylib-room-stream/raylib_room_stream_benchmark --benchmark "$RAYLIB_DIR" "$first" "$scenario" "${trace_args[@]}" >> "$RAW"; then
      echo "room stream ${SCENARIOS[$scenario]} pair $run/$RUNS: done" >&2
      if [[ "$run" -eq 1 && "$scenario" -eq 0 ]]; then
        replay_result="build/raylib-room-stream/import-smoke-result.json"
        if build/raylib-room-stream/raylib_room_stream_benchmark --replay-trace "$trace_path" > "$replay_result" && \
           python3 - "$replay_result" <<'PY'
import json, sys
result = json.load(open(sys.argv[1]))
expected = {"libc", "memoman", "conte_tlsf", "rlsf", "o1heap"}
if result.get("all_ok") is not True or set(result.get("backends", {})) != expected:
    raise SystemExit("imported room trace did not pass all five backends")
PY
        then
          echo "imported trace smoke replay: done" >&2
        else
          echo "imported trace smoke replay: FAILED" >&2
          run_failed=1
        fi
      fi
    else
      echo "room stream ${SCENARIOS[$scenario]} pair $run/$RUNS: FAILED" >&2
      run_failed=1
    fi
  done
done
if ((run_failed)); then
  echo "one or more room-stream benchmark processes failed; refusing to summarize partial results" >&2
  exit 1
fi
python3 - "$RAW" "$RESULT_FILE" "$RAYLIB_COMMIT" "$RUNS" <<'PY'
import copy, hashlib, json, pathlib, platform, random, statistics, subprocess, sys
raw, output, raylib_commit, expected_runs = sys.argv[1:]
expected_runs = int(expected_runs)
cache_path = pathlib.Path("build/raylib-room-stream/CMakeCache.txt")
cmake = {}
if cache_path.exists():
    for line in cache_path.read_text().splitlines():
        if line and not line.startswith("#") and "=" in line:
            key, value = line.split("=", 1)
            cmake[key.split(":", 1)[0]] = value
compiler = cmake.get("CMAKE_C_COMPILER", "unknown")
try:
    compiler_version = subprocess.run([compiler, "--version"], check=True,
        capture_output=True, text=True).stdout.splitlines()[0]
except (OSError, subprocess.CalledProcessError, IndexError):
    compiler_version = "unknown"
cpu_model = platform.processor() or "unknown"
cpuinfo = pathlib.Path("/proc/cpuinfo")
if cpuinfo.exists():
    for line in cpuinfo.read_text(errors="replace").splitlines():
        if line.lower().startswith(("model name", "hardware")) and ":" in line:
            cpu_model = line.split(":", 1)[1].strip()
            break
environment = {
    "os": platform.platform(), "machine": platform.machine(), "cpu_model": cpu_model,
    "compiler": pathlib.Path(compiler).name if compiler != "unknown" else "unknown",
    "compiler_version": compiler_version,
    "compiler_flags_release": cmake.get("CMAKE_C_FLAGS_RELEASE", "unknown"),
    "build_type": cmake.get("CMAKE_BUILD_TYPE", "unknown"),
}
all_rows = [json.loads(line) for line in open(raw) if line.strip()]
if not all_rows:
    raise SystemExit("no room-stream results")
groups = {}
for row in all_rows:
    groups.setdefault(row["scenario"], []).append(row)
expected_scenarios = {"campaign", "backtrack", "large_asset_churn"}
if set(groups) != expected_scenarios:
    missing = sorted(expected_scenarios - set(groups))
    unexpected = sorted(set(groups) - expected_scenarios)
    raise SystemExit(f"incomplete scenario set: missing={missing}, unexpected={unexpected}")
bad_counts = {scenario: len(rows) for scenario, rows in groups.items()
              if len(rows) != expected_runs}
if bad_counts:
    raise SystemExit(f"incomplete benchmark pairs: expected {expected_runs} per scenario, got {bad_counts}")
results = []
def paired_median_bootstrap(deltas, seed_text, resamples=20000):
    """Deterministic percentile bootstrap CI for the median of paired deltas."""
    center = statistics.median(deltas)
    if len(deltas) < 20:
        return None
    seed = int.from_bytes(hashlib.sha256(seed_text.encode()).digest()[:8], "big")
    rng = random.Random(seed)
    estimates = sorted(statistics.median(rng.choices(deltas, k=len(deltas)))
                       for _ in range(resamples))
    lo = estimates[int(0.025 * resamples)]
    hi = estimates[min(resamples - 1, int(0.975 * resamples))]
    return lo, hi

stable_top = ("scenario", "fingerprints_match", "route_transitions", "rooms_visited", "room_revisits", "blocked_gate_checks")
stable_backend = ("alloc_calls", "free_calls", "failures", "load_failures",
                  "requested_total_bytes", "peak_live_requested_bytes", "peak_used_block_bytes",
                  "final_live_bytes", "control_bytes", "usable_capacity_bytes", "final_free_bytes", "oom_count",
                  "peak_request_size_bytes", "route_completed", "allocator_version", "decoded_asset_total_bytes", "fingerprint", "validation_ok")
stable_backend += ("allocator_call_sample_count", "allocator_call_p999_supported")
stable_trace = ("event_count", "alloc_events", "free_events", "rounds", "trace_fingerprint", "export_ok")
stable_trace_backend = ("allocator_version", "alloc_calls", "free_calls", "failures",
                        "requested_total_bytes", "peak_live_requested_bytes", "peak_used_block_bytes",
                        "control_bytes", "usable_capacity_bytes", "final_free_bytes", "oom_count",
                        "final_live_bytes", "route_completed", "validation_ok",
                        "allocation_sample_count", "free_sample_count", "p999_supported")
for scenario, rows in groups.items():
    result = copy.deepcopy(rows[-1])
    result["paired_runs"] = len(rows)
    result["raylib_commit"] = raylib_commit
    result["environment"] = environment
    same_across_pairs = all(all(r[k] == rows[0][k] for k in stable_top) for r in rows)
    same_across_pairs = same_across_pairs and all(
        all(r[b][k] == rows[0][b][k] for k in stable_backend) for r in rows
        for b in ("baseline", "memoman", "conte_tlsf", "rlsf", "o1heap"))
    same_across_pairs = same_across_pairs and all(
        all(r["trace_replay"][k] == rows[0]["trace_replay"][k] for k in stable_trace) and
        all(r["trace_replay"][b][k] == rows[0]["trace_replay"][b][k] for k in stable_trace_backend)
        for r in rows for b in ("baseline", "memoman", "conte_tlsf", "rlsf", "o1heap"))
    result["deterministic_across_pairs"] = same_across_pairs
    result["trace_replay"]["all_ok"] = all(r["trace_replay"].get("all_ok") for r in rows)
    result["all_ok"] = all(r.get("all_ok") for r in rows) and same_across_pairs and result["trace_replay"]["all_ok"]
    result["fingerprints_match"] = all(r.get("fingerprints_match") for r in rows)
    result["timer_pair_overhead_ns"] = int(statistics.median(r["timer_pair_overhead_ns"] for r in rows))
    for backend in ("baseline", "memoman", "conte_tlsf", "rlsf", "o1heap"):
        metrics = result[backend]
        for timing in ("load_time_ns", "transition_time_ns", "allocator_call_ns"):
            for percentile in ("p50", "p95", "p99"):
                metrics[timing][percentile] = int(statistics.median(
                    r[backend][timing][percentile] for r in rows))
    for backend in ("baseline", "memoman", "conte_tlsf", "rlsf", "o1heap"):
        metrics = result["trace_replay"][backend]
        for timing in ("allocation_time_ns", "free_time_ns"):
            for percentile in ("p50", "p95", "p99", "p999", "max"):
                metrics[timing][percentile] = int(statistics.median(
                    r["trace_replay"][backend][timing][percentile] for r in rows))
    # Deltas are paired by run and reported as Memoman minus Conte TLSF; negative
    # values mean lower observed latency for Memoman. Raw rows remain untouched.
    paired = {"comparison": "memoman_minus_conte_tlsf",
              "units": "ns", "confidence_level": 0.95,
              "interval_method": "deterministic percentile bootstrap of median paired delta",
              "resamples": 20000, "metrics": {}}
    for timing in ("allocation_time_ns", "free_time_ns"):
        paired["metrics"][timing] = {}
        for percentile in ("p50", "p99", "p999"):
            deltas = [r["trace_replay"]["memoman"][timing][percentile] -
                      r["trace_replay"]["conte_tlsf"][timing][percentile] for r in rows]
            sample_key = "allocation_sample_count" if timing == "allocation_time_ns" else "free_sample_count"
            per_run_samples = min(r["trace_replay"]["memoman"][sample_key] for r in rows)
            enough_tail_samples = percentile != "p999" or per_run_samples >= 10000
            interval = paired_median_bootstrap(
                deltas, f"{scenario}:{timing}:{percentile}:{len(deltas)}") if enough_tail_samples else None
            low, high = interval if interval is not None else (None, None)
            paired["metrics"][timing][percentile] = {
                "n": len(deltas), "sample_count_per_run": per_run_samples,
                "median_delta": statistics.median(deltas) if enough_tail_samples else None,
                "ci95_median_delta": [low, high] if low is not None else None,
                "insufficient_pairs": len(deltas) < 20,
                "unsupported_tail": not enough_tail_samples, "paired_deltas": deltas}
    result["paired_latency_deltas"] = paired
    results.append(result)
with open(output, "w") as f:
    for result in results:
        f.write(json.dumps(result, separators=(",", ":")) + "\n")
        print(json.dumps(result, separators=(",", ":")))
if any(not result["all_ok"] for result in results):
    raise SystemExit(1)
PY
echo "result: $RESULT_FILE" >&2
