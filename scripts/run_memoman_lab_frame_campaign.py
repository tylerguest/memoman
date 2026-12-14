#!/usr/bin/env python3
"""Repeat the headless game-frame allocator workload and retain raw JSONL results.

Measured runs rotate backend order. Timing distributions remain exploratory;
balanced order controls reduce order bias, while host noise still remains.
"""
import argparse
import hashlib
import json
import platform
import subprocess
import sys
import time
from pathlib import Path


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


BACKEND_NAMES = ["memoman", "Conte TLSF", "rlsf", "o1heap"]
EXPECTED_VALIDATORS = {
    "memoman": "pass",
    "conte tlsf": "pass",
    "rlsf": "unavailable",
    "o1heap": "pass",
}


def run_one(binary: Path, seed: int, backend_order: int) -> dict:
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
    backends = raw.get("backends", []) if isinstance(raw, dict) else []
    expected_order = [BACKEND_NAMES[(backend_order + offset) % 4] for offset in range(4)]
    reported_order_ok = isinstance(raw, dict) and raw.get("backend_order") == expected_order
    backend_service_ok = bool(backends) and all(
        row.get("initialized") is True and row.get("service_complete") is True
        and row.get("integrity_ok") is True
        for row in backends
    )
    validators_ok = len(backends) == len(EXPECTED_VALIDATORS)
    for row in backends:
        expected = EXPECTED_VALIDATORS.get(row.get("name", "").lower())
        validators_ok &= expected is not None and row.get("validator") == expected
        if expected == "unavailable":
            validators_ok &= row.get("validator_checks") == 0
        else:
            validators_ok &= row.get("validator_checks", 0) > 0
    ok = (result.returncode == 0 and isinstance(raw, dict)
          and raw.get("scenario") == "game_frame_loop"
          and raw.get("seed", "").lower() == f"0x{seed:016x}"
          and reported_order_ok
          and raw.get("all_checked_integrity_ok") is True
          and backend_service_ok and validators_ok)
    return {
        "ok": ok,
        "returncode": result.returncode,
        "runner_wall_seconds": elapsed,
        "checks": {
            "scenario_and_seed_match": bool(isinstance(raw, dict)
                                              and raw.get("scenario") == "game_frame_loop"
                                              and raw.get("seed", "").lower() == f"0x{seed:016x}"),
            "backend_order_matches": reported_order_ok,
            "all_checked_integrity_ok": raw.get("all_checked_integrity_ok") if isinstance(raw, dict) else None,
            "all_backend_service_complete": backend_service_ok,
            "backend_validators_ok": validators_ok,
        },
        "raw": raw,
        "stderr": result.stderr.strip() or None,
        "stdout_tail": None if raw is not None else result.stdout[-4000:],
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default="build/memoman-lab/memoman_lab_frame_workload",
                        help="path to the already-built game-frame workload binary")
    parser.add_argument("--seeds", default="0x2545f4914f6cdd1d,0x123456789abcdef,0x9e3779b97f4a7c15",
                        help="comma-separated integer seeds; each is repeated --runs times")
    parser.add_argument("--runs", type=int, default=10,
                        help="measured repetitions per seed (default: 10)")
    parser.add_argument("--warmups", type=int, default=1,
                        help="discarded process warmups before measured runs (default: 1)")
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
        parser.error(f"frame workload binary does not exist: {binary}; build it first")
    digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    output = open(args.output, "w", encoding="utf-8") if args.output else sys.stdout

    def emit(record: dict) -> None:
        output.write(json.dumps(record, sort_keys=True, separators=(",", ":")) + "\n")
        output.flush()

    order_counts = [args.runs // 4 + int(order < args.runs % 4) for order in range(4)]
    order_balanced = args.runs >= 4
    emit({
        "record_type": "campaign",
        "schema_version": 1,
        "tool": "memoman-lab-game-frame-campaign",
        "binary": str(binary),
        "binary_sha256": digest,
        "source_revision": git_value(repo, "rev-parse", "HEAD"),
        "working_tree_dirty": bool(git_value(repo, "status", "--porcelain")),
        "host": {"system": platform.platform(), "machine": platform.machine(), "cpu": cpu_model()},
        "python": platform.python_version(),
        "seeds": [f"0x{seed:016x}" for seed in seeds],
        "runs_per_seed": args.runs,
        "warmups": args.warmups,
        "backend_order_values": [0, 1, 2, 3],
        "backend_order_mapping": {str(order): [BACKEND_NAMES[(order + i) % 4] for i in range(4)]
                                  for order in range(4)},
        "backend_order_counts_per_seed": order_counts,
        "all_orders_used_per_seed": order_balanced,
        "timing_claim_level": "exploratory",
        "timing_note": ("Backend-order rotation controls order bias when each seed spans all four "
                        "orders; remaining host noise means timing distributions stay exploratory."),
    })

    failed = False
    for seed_index, seed in enumerate(seeds):
        for index in range(args.warmups):
            order = (seed_index * args.warmups + index) % 4
            result = run_one(binary, seed, order)
            emit({"record_type": "run", "seed": f"0x{seed:016x}", "backend_order": order,
                  "warmup": True, "warmup_index": index, **result})
            if not result["ok"]:
                failed = True
        for repetition in range(args.runs):
            order = repetition % 4
            result = run_one(binary, seed, order)
            emit({"record_type": "run", "seed": f"0x{seed:016x}", "backend_order": order,
                  "warmup": False, "repetition": repetition, **result})
            if not result["ok"]:
                failed = True

    if output is not sys.stdout:
        output.close()
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
