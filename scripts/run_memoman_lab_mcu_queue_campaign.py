#!/usr/bin/env python3
"""Repeat the deterministic MCU packet-queue workload and retain JSONL evidence.

The reported latency distributions are exploratory. The binary has a fixed
backend order and this campaign does not control CPU scheduling or system load.
"""
import argparse
import hashlib
import json
import platform
import subprocess
import sys
import time
from pathlib import Path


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


def inspect_report(raw: object, seed: int, trace_by_seed: dict[int, str]) -> dict:
    if not isinstance(raw, dict):
        return {"ok": False, "scenario_and_seed_match": False,
                "integrity_ok": False, "backend_validators_ok": False,
                "service_complete": False, "trace_hash": None,
                "trace_hash_stable_for_seed": False}

    scenario_ok = raw.get("scenario") == "mcu_packet_queue"
    seed_ok = raw.get("seed", "").lower() == f"0x{seed:016x}"
    trace_hash = raw.get("trace_hash")
    hash_format_ok = isinstance(trace_hash, str) and len(trace_hash) == 16
    stable = bool(hash_format_ok and (seed not in trace_by_seed or trace_by_seed[seed] == trace_hash))
    if hash_format_ok and seed not in trace_by_seed:
        trace_by_seed[seed] = trace_hash

    rows = raw.get("backends")
    backend_integrity_ok = isinstance(rows, list) and len(rows) == len(EXPECTED_VALIDATORS)
    validators_ok = backend_integrity_ok
    service_complete = backend_integrity_ok
    alignment_ok = backend_integrity_ok
    names_seen = set()
    if backend_integrity_ok:
        for row in rows:
            name = row.get("name", "")
            key = name.lower()
            names_seen.add(key)
            expected = EXPECTED_VALIDATORS.get(key)
            backend_integrity_ok &= row.get("integrity_ok") is True
            backend_integrity_ok &= row.get("integrity_errors") == 0
            backend_integrity_ok &= row.get("validation_errors") == 0
            alignment_ok &= row.get("alignment_misses") == 0
            validators_ok &= (expected is not None and row.get("validator") == expected)
            if expected == "pass":
                validators_ok &= row.get("validator_checks", 0) > 0
            elif expected == "unavailable":
                validators_ok &= row.get("validator_checks", 0) == 0
            service_complete &= row.get("service_complete") is True
    validators_ok &= names_seen == set(EXPECTED_VALIDATORS)

    all_integrity_ok = raw.get("integrity_ok") is True and backend_integrity_ok
    return {
        "ok": (scenario_ok and seed_ok and hash_format_ok and stable
               and all_integrity_ok and alignment_ok and validators_ok),
        "scenario_and_seed_match": scenario_ok and seed_ok,
        "integrity_ok": all_integrity_ok,
        "backend_validators_ok": validators_ok,
        "alignment_contract_ok": alignment_ok,
        "service_complete": service_complete,
        "trace_hash": trace_hash if hash_format_ok else None,
        "trace_hash_stable_for_seed": stable,
    }


def run_one(binary: Path, seed: int, trace_by_seed: dict[int, str]) -> dict:
    command = [str(binary), "--seed", hex(seed)]
    start = time.perf_counter()
    result = subprocess.run(command, text=True, capture_output=True)
    elapsed = time.perf_counter() - start
    try:
        raw = json.loads(result.stdout)
    except json.JSONDecodeError:
        raw = None
    checks = inspect_report(raw, seed, trace_by_seed)
    checks["ok"] = checks["ok"] and result.returncode == 0
    return {"ok": checks["ok"], "checks": checks, "returncode": result.returncode,
            "runner_wall_seconds": elapsed, "raw": raw,
            "stderr": result.stderr.strip() or None,
            "stdout_tail": None if raw is not None else result.stdout[-4000:]}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default="build/memoman-lab/memoman_lab_mcu_queue_workload",
                        help="path to the already-built MCU queue workload binary")
    parser.add_argument("--seeds", default="0xd1b54a32d192ed03,0x2545f4914f6cdd1d",
                        help="comma-separated uint64 seeds (default: two reproducible seeds)")
    parser.add_argument("--runs", type=int, default=10,
                        help="measured repetitions per seed (default: 10)")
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
    if not seeds or any(seed < 0 or seed >= 1 << 64 for seed in seeds):
        parser.error("provide at least one seed in the unsigned 64-bit range")

    repo = Path(__file__).resolve().parents[1]
    binary = Path(args.binary).resolve()
    if not binary.is_file():
        parser.error(f"MCU queue workload binary does not exist: {binary}; build it first")
    binary_hash = hashlib.sha256(binary.read_bytes()).hexdigest()
    output = open(args.output, "w", encoding="utf-8") if args.output else sys.stdout

    def emit(record: dict) -> None:
        output.write(json.dumps(record, sort_keys=True, separators=(",", ":")) + "\n")
        output.flush()

    emit({
        "record_type": "campaign",
        "schema_version": 1,
        "tool": "memoman-lab-mcu-queue-campaign",
        "binary": str(binary),
        "binary_sha256": binary_hash,
        "source_revision": git_value(repo, "rev-parse", "HEAD"),
        "working_tree_dirty": bool(git_value(repo, "status", "--porcelain")),
        "host": {"system": platform.platform(), "machine": platform.machine(), "cpu": cpu_model()},
        "python": platform.python_version(),
        "seeds": [f"0x{seed:016x}" for seed in seeds],
        "runs_per_seed": args.runs,
        "warmups_per_seed": args.warmups,
        "timing_claim_level": "exploratory",
        "timing_note": ("Backend order is fixed, and this runner does not pin CPU affinity or "
                        "control system load; use these distributions for exploration, not final "
                        "performance claims."),
    })

    failed = False
    trace_by_seed: dict[int, str] = {}
    for seed in seeds:
        for warmup_index in range(args.warmups):
            result = run_one(binary, seed, trace_by_seed)
            emit({"record_type": "run", "seed": f"0x{seed:016x}",
                  "warmup": True, "warmup_index": warmup_index, **result})
            failed |= not result["ok"]
        for repetition in range(args.runs):
            result = run_one(binary, seed, trace_by_seed)
            emit({"record_type": "run", "seed": f"0x{seed:016x}",
                  "warmup": False, "repetition": repetition, **result})
            failed |= not result["ok"]

    if output is not sys.stdout:
        output.close()
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
