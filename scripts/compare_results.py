#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare the deterministic metrics of two example runs.

Footprint, failure counts, heap shapes, realloc in-place rates and the like
are exact for a given allocator build, so any difference is a real change.
Timing (latency, throughput, elapsed time, timer calibration, the comparison's `timing`) and the
multi_heap thread scenarios are ignored because their timings are nondeterministic.

Each input is either a run file from scripts/run_examples.sh (first line run
metadata, then one line per example) or one combined dashboard line
({"run": ..., "examples": [...]}); with several dashboard lines the last is used.

Usage: compare_results.py OLD NEW [--json]
Prints one line per changed metric; --json prints them as a JSON list instead.
Exit status: 0 always (changes are reported, not judged).
"""
import json
import sys

IGNORED_KEYS = {
    "ticks_per_ns", "timer_overhead", "elapsed_s", "timer", "ops_per_s", "heap_rounds", "timing",
    "decode_ns", "unload_ns", "stream_ns", "frame_ns",
    "frame_p50_ns", "frame_p95_ns", "frame_p99_ns", "frame_p999_ns", "frame_max_ns",
    "alloc_p50_ns", "alloc_p95_ns", "alloc_p99_ns", "alloc_p999_ns", "alloc_max_ns",
    "scene_load_p50_ns", "scene_load_max_ns", "scene_unload_p50_ns", "scene_unload_max_ns",
    "pool_cycle_p50_ns", "pool_cycle_max_ns",
}
IGNORED_PREFIXES = ("multi_heap.threads",)


def load(path):
    with open(path) as f:
        lines = [json.loads(line) for line in f if line.strip()]
    if lines and "examples" in lines[-1]:
        return lines[-1]["run"], lines[-1]["examples"]
    run = lines[0].get("run", {}) if lines else {}
    return run, [line for line in lines[1:] if "example" in line]


def is_latency(value):
    return isinstance(value, dict) and "p99" in value


def flatten(prefix, value, out):
    if is_latency(value):
        return
    if isinstance(value, dict):
        for key, sub in value.items():
            if key not in IGNORED_KEYS:
                flatten(f"{prefix}.{key}", sub, out)
    elif isinstance(value, list):
        for i, sub in enumerate(value):
            flatten(f"{prefix}[{i}]", sub, out)
    elif not prefix.startswith(IGNORED_PREFIXES):
        out[prefix] = value


def metrics(examples):
    out = {}
    for ex in examples:
        name = ex.get("example", "?")
        flatten(name, {k: v for k, v in ex.items() if k != "example"}, out)
    return out


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    if len(args) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    old_run, old_ex = load(args[0])
    new_run, new_ex = load(args[1])
    old, new = metrics(old_ex), metrics(new_ex)
    changes = []
    for key in sorted(set(old) | set(new)):
        if old.get(key) != new.get(key):
            changes.append({"metric": key, "old": old.get(key), "new": new.get(key)})
    if old_run.get("compiler") != new_run.get("compiler"):
        changes.append({"metric": "run.compiler", "old": old_run.get("compiler"), "new": new_run.get("compiler")})

    if "--json" in argv:
        print(json.dumps(changes, separators=(",", ":")))
    elif not changes:
        print("deterministic metrics: no change")
    else:
        print(f"deterministic metrics: {len(changes)} changed")
        for c in changes:
            print(f"  {c['metric']}: {json.dumps(c['old'])} -> {json.dumps(c['new'])}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
