#!/usr/bin/env python3
"""Run reproducible headless Memory Lab diagnostic campaigns (not a timing benchmark)."""
import argparse
import hashlib
import json
import os
import platform
import subprocess
import sys
import time
from pathlib import Path


def git_value(repo: Path, *args: str) -> str | None:
    try:
        return subprocess.check_output(["git", *args], cwd=repo, text=True, stderr=subprocess.DEVNULL).strip()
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


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default="build/memoman-lab/memoman_lab")
    parser.add_argument("--profiles", default="0,1,2,3", help="comma-separated profile IDs")
    parser.add_argument("--seeds", default="0x4d454d4f,0x12345678,0x9e3779b9,0xc001d00d")
    parser.add_argument("--runs", type=int, default=5, help="measured runs per profile and seed")
    parser.add_argument("--warmups", type=int, default=1, help="discarded process warmups per profile")
    parser.add_argument("--steps", type=int, default=5000)
    parser.add_argument("--output", help="JSONL output path; default stdout")
    args = parser.parse_args()

    if args.runs < 1 or args.warmups < 0 or args.steps < 1:
        parser.error("runs and steps must be positive; warmups cannot be negative")
    try:
        profiles = [int(v, 0) for v in args.profiles.split(",")]
        seeds = [int(v, 0) for v in args.seeds.split(",")]
    except ValueError as exc:
        parser.error(f"invalid profile or seed: {exc}")
    if not profiles or any(p not in (0, 1, 2, 3) for p in profiles) or not seeds:
        parser.error("profiles must be selected from 0,1,2,3 and at least one seed is required")

    repo = Path(__file__).resolve().parents[1]
    binary = Path(args.binary).resolve()
    if not binary.is_file():
        parser.error(f"Memory Lab binary does not exist: {binary}")
    digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    output = open(args.output, "w", encoding="utf-8") if args.output else sys.stdout

    def emit(record: dict) -> None:
        output.write(json.dumps(record, sort_keys=True, separators=(",", ":")) + "\n")
        output.flush()

    emit({
        "record_type": "campaign",
        "schema_version": 1,
        "tool": "memoman-lab-headless-campaign",
        "binary": str(binary),
        "binary_sha256": digest,
        "repo_revision": git_value(repo, "rev-parse", "HEAD"),
        "working_tree_dirty": bool(git_value(repo, "status", "--porcelain")),
        "host": {"system": platform.platform(), "machine": platform.machine(), "cpu": cpu_model()},
        "python": platform.python_version(),
        "profiles": profiles,
        "seeds": [f"0x{s:08x}" for s in seeds],
        "runs_per_profile_seed": args.runs,
        "warmups_per_profile": args.warmups,
        "steps": args.steps,
        "timing_note": "runner wall time includes process startup and is not allocator latency",
    })

    failed = False
    for profile in profiles:
        # Warm each profile once with a fixed seed, outside measured records.
        for warmup in range(args.warmups):
            seed = seeds[warmup % len(seeds)]
            completed = invoke(binary, profile, seed, args.steps)
            if not completed["ok"]:
                failed = True
                emit({"record_type": "run", "profile": profile, "seed": f"0x{seed:08x}",
                      "warmup": True, **completed})

        for seed in seeds:
            for repetition in range(args.runs):
                completed = invoke(binary, profile, seed, args.steps)
                emit({"record_type": "run", "profile": profile, "seed": f"0x{seed:08x}",
                      "repetition": repetition, "warmup": False, **completed})
                if not completed["ok"]:
                    failed = True

    if output is not sys.stdout:
        output.close()
    return 1 if failed else 0


def invoke(binary: Path, profile: int, seed: int, steps: int) -> dict:
    command = [str(binary), "--self-test", "--profile", str(profile),
               "--seed", hex(seed), "--steps", str(steps)]
    start = time.perf_counter()
    result = subprocess.run(command, text=True, capture_output=True)
    elapsed = time.perf_counter() - start
    try:
        report = json.loads(result.stdout)
        parsed = True
    except json.JSONDecodeError:
        report = None
        parsed = False
    ok = (result.returncode == 0 and parsed and report.get("profile") == profile
          and report.get("allocator_correct") is True
          and report.get("workload_complete") is True and report.get("harness_limit") is False)
    return {"ok": ok, "returncode": result.returncode, "runner_wall_seconds": elapsed,
            "report": report, "stderr": result.stderr.strip() if result.stderr.strip() else None,
            "stdout": None if parsed else result.stdout[-4000:]}


if __name__ == "__main__":
    raise SystemExit(main())
