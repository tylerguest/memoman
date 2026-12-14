#!/usr/bin/env python3
"""Run repeated document-store allocator traces and preserve JSONL evidence.

Backend order is rotated to reduce order bias. Timing remains exploratory due
to host noise and the modeled workload's limits.
"""
import argparse
import hashlib
import json
import platform
import subprocess
import sys
import time
from pathlib import Path


BACKEND_NAMES = ["memoman", "Conte TLSF", "rlsf", "o1heap"]
EXPECTED_VALIDATORS = {
    "memoman": "pass",
    "conte tlsf": "pass",
    "rlsf": "unavailable",
    "o1heap": "pass",
}


def git_value(repo: Path, *args: str) -> str | None:
    try:
        return subprocess.check_output(["git", *args], cwd=repo, text=True,
                                       stderr=subprocess.DEVNULL).strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def cpu_model() -> str | None:
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.lower().startswith(("model name", "hardware")):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor() or None


def inspect_report(raw: object, seed: int, backend_order: int,
                   trace_by_seed: dict[int, str]) -> dict:
    if not isinstance(raw, dict):
        return {"ok": False, "scenario_seed_order_match": False,
                "trace_hash_stable_for_seed": False, "backend_execution_order_ok": False,
                "initialized": False, "integrity_ok": False,
                "validators_and_counts_ok": False, "service_complete_by_backend": {}}

    scenario_seed_ok = (raw.get("scenario") == "document_store"
                        and raw.get("seed", "").lower() == f"0x{seed:016x}")
    reported_order = raw.get("backend_execution_order")
    expected_order = [BACKEND_NAMES[(backend_order + i) % 4] for i in range(4)]
    order_ok = reported_order == expected_order
    trace_hash = raw.get("trace_hash")
    hash_ok = (isinstance(trace_hash, str) and len(trace_hash) == 16
               and all(c in "0123456789abcdefABCDEF" for c in trace_hash))
    stable = bool(hash_ok and (seed not in trace_by_seed or trace_by_seed[seed] == trace_hash))
    if hash_ok and seed not in trace_by_seed:
        trace_by_seed[seed] = trace_hash

    rows = raw.get("backends")
    shape_ok = isinstance(rows, list) and len(rows) == len(BACKEND_NAMES)
    names_ok = shape_ok and {row.get("name", "").lower() for row in rows} == {
        name.lower() for name in BACKEND_NAMES
    }
    initialized = bool(shape_ok and all(row.get("initialized") is True for row in rows))
    integrity_ok = bool(shape_ok and raw.get("integrity_ok") is True and all(
        row.get("integrity_ok") is True
        and row.get("integrity_errors") == 0
        and row.get("validation_errors") == 0 for row in rows
    ))
    service_status = ({row["name"]: row.get("service_complete") for row in rows}
                      if shape_ok else {})
    validators_ok = bool(shape_ok and names_ok)
    counts_ok = bool(shape_ok and all(
        isinstance(row.get("attempts"), int)
        and isinstance(row.get("successes"), int)
        and isinstance(row.get("oom"), int)
        and row["attempts"] == row["successes"] + row["oom"]
        for row in rows
    ))
    for row in rows if shape_ok else []:
        expected = EXPECTED_VALIDATORS.get(row.get("name", "").lower())
        validators_ok &= expected is not None and row.get("validator") == expected
        if expected == "unavailable":
            validators_ok &= row.get("validator_checks") == 0
        else:
            validators_ok &= row.get("validator_checks", 0) > 0

    ok = (scenario_seed_ok and order_ok and raw.get("trace_replayed_for_each_backend") is True
          and hash_ok and raw.get("trace_hash") and stable and initialized
          and integrity_ok and validators_ok and counts_ok)
    return {
        "ok": ok,
        "scenario_seed_order_match": scenario_seed_ok and order_ok,
        "trace_hash_stable_for_seed": stable,
        "same_trace_replayed_for_each_backend": raw.get("trace_replayed_for_each_backend"),
        "backend_execution_order_ok": order_ok,
        "initialized": initialized,
        "integrity_ok": integrity_ok,
        "validators_and_counts_ok": validators_ok and counts_ok,
        "service_complete_by_backend": service_status,
        "trace_hash": trace_hash if hash_ok else None,
    }


def run_one(binary: Path, seed: int, backend_order: int,
            trace_by_seed: dict[int, str]) -> dict:
    if backend_order not in range(4):
        raise ValueError("backend_order must be in 0..3")
    command = [str(binary), "--seed", hex(seed), "--backend-order", str(backend_order)]
    start = time.perf_counter()
    result = subprocess.run(command, text=True, capture_output=True)
    elapsed = time.perf_counter() - start
    try:
        raw = json.loads(result.stdout)
    except json.JSONDecodeError:
        raw = None
    checks = inspect_report(raw, seed, backend_order, trace_by_seed)
    checks["ok"] = checks["ok"] and result.returncode == 0
    return {"ok": checks["ok"], "checks": checks, "returncode": result.returncode,
            "runner_wall_seconds": elapsed, "raw": raw,
            "stderr": result.stderr.strip() or None,
            "stdout_tail": None if raw is not None else result.stdout[-4000:]}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default="build/memoman-lab/memoman_lab_doc_store_workload",
                        help="path to the already-built document-store workload binary")
    parser.add_argument("--seeds", default="0xa0761d6478bd642f,0x2545f4914f6cdd1d,0x9e3779b97f4a7c15",
                        help="comma-separated nonzero uint64 seeds; each is repeated --runs times")
    parser.add_argument("--runs", type=int, default=8,
                        help="measured repetitions per seed (default: 8)")
    parser.add_argument("--warmups", type=int, default=1,
                        help="discarded warmups per seed (default: 1)")
    parser.add_argument("--output", help="JSONL output path; default stdout")
    args = parser.parse_args()
    if args.runs < 1 or args.warmups < 0:
        parser.error("runs must be positive and warmups cannot be negative")
    try:
        seeds = [int(value, 0) for value in args.seeds.split(",")]
    except ValueError as exc:
        parser.error(f"invalid seed: {exc}")
    if not seeds or any(seed <= 0 or seed >= 1 << 64 for seed in seeds):
        parser.error("provide at least one nonzero seed in the unsigned 64-bit range")

    repo = Path(__file__).resolve().parents[1]
    binary = Path(args.binary).resolve()
    if not binary.is_file():
        parser.error(f"document-store workload binary does not exist: {binary}; build it first")
    binary_hash = hashlib.sha256(binary.read_bytes()).hexdigest()
    output = open(args.output, "w", encoding="utf-8") if args.output else sys.stdout

    def emit(record: dict) -> None:
        output.write(json.dumps(record, sort_keys=True, separators=(",", ":")) + "\n")
        output.flush()

    order_counts = [args.runs // 4 + int(order < args.runs % 4) for order in range(4)]
    emit({
        "record_type": "campaign",
        "schema_version": 1,
        "tool": "memoman-lab-document-store-campaign",
        "binary": str(binary),
        "binary_sha256": binary_hash,
        "source_revision": git_value(repo, "rev-parse", "HEAD"),
        "working_tree_dirty": bool(git_value(repo, "status", "--porcelain")),
        "host": {"system": platform.platform(), "machine": platform.machine(), "cpu": cpu_model()},
        "python": platform.python_version(),
        "seeds": [f"0x{seed:016x}" for seed in seeds],
        "runs_per_seed": args.runs,
        "warmups_per_seed": args.warmups,
        "backend_order_values": [0, 1, 2, 3],
        "backend_order_counts_per_seed": order_counts,
        "all_orders_used_per_seed": args.runs >= 4,
        "backend_order_mapping": {str(order): [BACKEND_NAMES[(order + i) % 4] for i in range(4)]
                                  for order in range(4)},
        "timing_claim_level": "exploratory",
        "timing_note": ("Backend order rotation reduces order bias when each seed covers all four "
                        "orders; host noise and the modeled workload remain."),
    })

    failed = False
    trace_by_seed: dict[int, str] = {}
    for seed in seeds:
        for warmup_index in range(args.warmups):
            order = warmup_index % 4
            result = run_one(binary, seed, order, trace_by_seed)
            emit({"record_type": "run", "seed": f"0x{seed:016x}",
                  "backend_order": order, "warmup": True,
                  "warmup_index": warmup_index, **result})
            failed |= not result["ok"]
        for repetition in range(args.runs):
            order = repetition % 4
            result = run_one(binary, seed, order, trace_by_seed)
            emit({"record_type": "run", "seed": f"0x{seed:016x}",
                  "backend_order": order, "warmup": False,
                  "repetition": repetition, **result})
            failed |= not result["ok"]

    if output is not sys.stdout:
        output.close()
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
