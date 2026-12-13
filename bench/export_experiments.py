#!/usr/bin/env python3
"""Export compact local benchmark results for the published dashboard."""
import json
import re
import statistics as stats
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"


def read(path):
    return json.loads(path.read_text())


def records(path):
    return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]


def runs(directory, mode):
    files = sorted(directory.glob(f"{mode}-*.json"))
    return [{a["name"]: a for a in read(path)["allocators"]} for path in files]


def score(allocator, mode):
    ranges = allocator["ranges"] if mode != "align" else next(
        a["ranges"] for a in allocator["by_align"] if a["align"] == 32)
    return stats.mean(row["median"] for row in ranges)


def pair_summary(key, label):
    directory = BUILD / f"{key}-ab"
    result = {"label": label, "metrics": {}}
    for mode in ("mixed", "natural", "align", "tail"):
        rows = runs(directory, mode)
        if not rows:
            continue
        result["runs"] = len(rows)
        for field in (("alloc", "free") if mode == "tail" else (mode,)):
            values = [[
                row[name]["tail"][field]["p99"] if mode == "tail" else score(row[name], mode)
                for name in ("memoman-base", "memoman-new")
            ] for row in rows]
            result["metrics"][field] = {
                "base": round(stats.median(b for b, _ in values), 2),
                "candidate": round(stats.median(n for _, n in values), 2),
                "wins": sum(n < b for b, n in values),
                "pairs": len(values),
            }
    return result


def main():
    focused = BUILD / "tlsf-path-bench"
    labels = {
        "alignment-head": "Aligned list head probe",
        "fused-split": "Fused allocation split",
        "class-start": "Class boundary shortcut",
        "unlink-head": "Non-head unlink shortcut",
        "outline-unlink": "Out of line unlink",
        "fused-free": "Fused free and coalescing",
        "size-build": "GCC size build with LTO",
        "shared-alloc": "Shared malloc and memalign",
        "lazy-bin-head": "Load the selected bin head",
    }
    result = {
        "schema_version": 1,
        "footprint": {
            profile: {
                arch: read(BUILD / "footprint-compare" / profile / f"codesize{suffix}.json")["allocators"]
                for arch, suffix in (("x86-64", ""), ("wasm32", "_wasm"))
            } for profile in ("speed", "size")
        },
        "capacity": read(BUILD / "unlink-validation/equal-budget-capacity.json"),
        "comparators": {},
        "experiments": [pair_summary(key, label) for key, label in labels.items()],
        "paths": [
            {key: value for key, value in row.items() if key != "samples_ns"}
            for file in ("memoman-paths", "memoman-path-edges", "memoman-vs-conte-paths")
            for row in records(focused / f"{file}.jsonl")
        ],
        "churn": records(focused / "memoman-churn-profile.jsonl"),
        "allocation_tail": records(focused / "allocation-tail.jsonl"),
        "alignment_matrix": [
            dict(re.findall(r"(\w+)=([^ ]+)", line))
            for line in (focused / "alignment-matrix.txt").read_text().splitlines()
        ],
        "scene": records(BUILD / "scene-stream/latest.jsonl")[-1],
        "rlsf_paths": (focused / "memoman-vs-rlsf.txt").read_text(),
    }
    latest = BUILD / "lazy-bin-head-ab"
    for mode in ("align", "mixed", "tail"):
        rows = runs(latest, mode)
        for name in ("memoman-new", "rlsf", "Conte TLSF", "o1heap"):
            metrics = result["comparators"].setdefault(name, {})
            if mode == "tail":
                for operation in ("alloc", "free"):
                    for quantile in ("p99", "p999"):
                        metrics[f"{operation}_{quantile}"] = stats.median(
                            r[name]["tail"][operation][quantile] for r in rows)
            else:
                metrics[mode] = round(stats.median(score(r[name], mode) for r in rows), 2)
    target = ROOT / "dashboard" / "experiments.json"
    target.write_text(json.dumps(result, separators=(",", ":")) + "\n")


if __name__ == "__main__":
    main()
