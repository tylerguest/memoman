#!/usr/bin/env python3
"""Combine independent allocator stress runs while preserving raw batch samples."""
import json
import pathlib
import random
import statistics
import sys
import zlib


def quantile(values, q):
    ordered = sorted(values)
    position = q * (len(ordered) - 1)
    index = int(position)
    fraction = position - index
    if index + 1 < len(ordered):
        return ordered[index] * (1 - fraction) + ordered[index + 1] * fraction
    return ordered[index]


def load_runs(raw_dir, mode):
    rows = []
    for path in sorted(pathlib.Path(raw_dir).glob(f"run-*/stress_{mode}.json")):
        rows.append(json.loads(path.read_text()))
    if not rows:
        raise RuntimeError(f"no raw runs for {mode} in {raw_dir}")
    return rows


def merge_range(groups, sample_limit=None, sample_key=""):
    samples = [value for item in groups for value in item["samples"]]
    output = dict(groups[0])
    medians = [quantile(item["samples"], 0.5) for item in groups]
    output.update({
        "sample_count_total": len(samples),
        "run_medians": medians,
        "p10": quantile(samples, 0.10),
        "median": quantile(samples, 0.50),
        "p90": quantile(samples, 0.90),
        "max": max(samples),
        "failures": sum(item.get("failures", 0) for item in groups),
        "misaligned_slots": sum(item.get("misaligned_slots", 0) for item in groups),
        "init_failed": int(any(item.get("init_failed", 0) for item in groups)),
    })
    if sample_limit is None:
        output["samples"] = samples
        output["sample_count_retained"] = len(samples)
    elif sample_limit <= 0:
        output.pop("samples", None)
        output["sample_count_retained"] = 0
    else:
        rng = random.Random(zlib.crc32(sample_key.encode("utf-8")))
        retained = samples if len(samples) <= sample_limit else rng.sample(samples, sample_limit)
        output["samples"] = retained
        output["sample_count_retained"] = len(retained)
    return output


def merge_mode(raw_dir, out_dir, mode, repeats, sample_limit):
    runs = load_runs(raw_dir, mode)
    if len(runs) != repeats:
        raise RuntimeError(f"{mode}: expected {repeats} raw runs, found {len(runs)}")
    if any(run.get("equal_total_budget") is not True for run in runs):
        raise RuntimeError(
            f"{mode}: refusing to aggregate results without equal-total-budget accounting"
        )
    merged = dict(runs[0])
    merged["repeats"] = len(runs)
    merged["run_id"] = pathlib.Path(raw_dir).name
    merged["order_offsets"] = [run.get("order_offset", 0) for run in runs]
    merged["batches"] = sum(run.get("batches", 0) for run in runs)
    if "tsc_hz" in runs[0]:
        merged["tsc_hz"] = round(statistics.median(run["tsc_hz"] for run in runs))
    if "harness_ticks" in runs[0]:
        merged["harness_ticks"] = [round(statistics.median(run["harness_ticks"][i] for run in runs), 1)
                                    for i in range(len(runs[0]["harness_ticks"]))]
    if mode in ("mixed", "natural"):
        allocators = []
        for first in runs[0]["allocators"]:
            name = first["name"]
            copies = [next(a for a in run["allocators"] if a["name"] == name) for run in runs]
            result = dict(first)
            result["ranges"] = [merge_range([a["ranges"][i] for a in copies], sample_limit, f"{mode}-{name}-{i}")
                                 for i in range(len(first["ranges"]))]
            allocators.append(result)
        merged["allocators"] = allocators
        merged["all_ok"] = all(not r["init_failed"] and not r["failures"] and
                                (not a["honors_align"] or not r["misaligned_slots"])
                                for a in allocators for r in a["ranges"])
    elif mode == "align":
        allocators = []
        for first in runs[0]["allocators"]:
            name = first["name"]
            copies = [next(a for a in run["allocators"] if a["name"] == name) for run in runs]
            result = dict(first)
            alignments = []
            for k, align_first in enumerate(first["by_align"]):
                align = dict(align_first)
                align["ranges"] = [merge_range([a["by_align"][k]["ranges"][i] for a in copies], 0,
                                                   f"align-{name}-{k}-{i}")
                                   for i in range(len(align_first["ranges"]))]
                medians = [r["median"] for r in align["ranges"]]
                align["mean_median"] = round(statistics.mean(medians), 1)
                alignments.append(align)
            result["by_align"] = alignments
            allocators.append(result)
        merged["allocators"] = allocators
        merged["all_ok"] = all(not r["init_failed"] and not r["failures"] and
                                (not a["honors_align"] or not r["misaligned_slots"])
                                for a in allocators for b in a["by_align"] for r in b["ranges"])
    elif mode == "tail":
        allocators = []
        for first in runs[0]["allocators"]:
            name = first["name"]
            copies = [next(a for a in run["allocators"] if a["name"] == name) for run in runs]
            result = dict(first)
            tails = [a.get("tail") for a in copies]
            if all(t is not None for t in tails):
                result["tail_runs"] = tails
                result["tail"] = dict(tails[0])
                result["tail"]["failures"] = sum(t.get("failures", 0) for t in tails)
                result["tail"]["misaligned_slots"] = sum(t.get("misaligned_slots", 0) for t in tails)
                for operation in ("alloc", "free"):
                    result["tail"][operation] = {
                        key: round(statistics.median(t[operation][key] for t in tails))
                        for key in tails[0][operation]
                    }
            allocators.append(result)
        merged["allocators"] = allocators
        merged["all_ok"] = all(a.get("tail") is not None and not a["tail"].get("failures", 0) and
                                (not a["honors_align"] or not a["tail"].get("misaligned_slots", 0))
                                for a in allocators)
    else:  # Capacity is deterministic; keep every run's result for parity checks.
        capacity_runs = [{a["name"]: a["capacity"] for a in run["allocators"]} for run in runs]
        merged["capacity_repeats"] = capacity_runs
        merged["all_ok"] = all(run == capacity_runs[0] for run in capacity_runs[1:])

    out_path = pathlib.Path(out_dir) / f"stress_{mode}.json"
    out_path.write_text(json.dumps(merged, separators=(",", ":")) + "\n")


def main():
    if len(sys.argv) not in (4, 5):
        raise SystemExit("usage: aggregate.py RAW_RUN_DIR OUTPUT_DIR REPEATS [SAMPLE_LIMIT]")
    raw_dir, out_dir, repeats_text = sys.argv[1:4]
    repeats = int(repeats_text)
    sample_limit = int(sys.argv[4]) if len(sys.argv) == 5 else None
    for mode in ("mixed", "natural", "align", "capacity", "tail"):
        merge_mode(raw_dir, out_dir, mode, repeats, sample_limit)


if __name__ == "__main__":
    main()
