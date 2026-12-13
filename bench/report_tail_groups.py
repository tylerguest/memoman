#!/usr/bin/env python3
"""Compare size/alignment tails against rlsf in the same process."""
import argparse
import json
import statistics
from pathlib import Path


def quantile(buckets, percentile):
    count = sum(n for _, n in buckets)
    rank = (count - 1) * percentile // 100
    for ticks, n in buckets:
        if rank < n:
            return ticks
        rank -= n
    raise ValueError("Empty tail histogram")


def tail_rate(buckets, threshold):
    return sum(n for ticks, n in buckets if ticks > threshold) / sum(n for _, n in buckets)


def groups(allocator):
    tail = allocator["tail"]
    if tail["failures"] or tail["misaligned_slots"]:
        raise ValueError(f'invalid tail result for {allocator["name"]}')
    hist = tail["histogram"]
    return {
        (g["min_size"], g["max_size"], g["requested_alignment"]): g
        for g in hist["groups"]
    }, hist["tick_limit"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_directory", type=Path)
    args = parser.parse_args()
    pairs = {}
    runs = sorted(args.run_directory.glob("run-*/stress_tail.json"))
    if not runs:
        parser.error("no tail run records found")
    for run in runs:
        data = json.loads(run.read_text())
        allocators = {a["name"]: a for a in data["allocators"]}
        if not data["equal_total_budget"]:
            raise ValueError(f"{run}: expected equal total budgets")
        memoman, limit = groups(allocators["memoman"])
        rlsf, rlsf_limit = groups(allocators["rlsf"])
        if memoman.keys() != rlsf.keys() or limit != rlsf_limit:
            raise ValueError(f"{run}: incompatible histogram groups")
        for key in sorted(memoman):
            for op in ("alloc", "free"):
                ours, theirs = memoman[key][op], rlsf[key][op]
                if sum(n for _, n in ours) != sum(n for _, n in theirs):
                    raise ValueError(f"{run}: request counts differ in {key}")
                reference = quantile(theirs, 99)
                if reference >= limit:
                    raise ValueError(f"{run}: reference p99 reached overflow in {key}")
                pairs.setdefault((*key, op), []).append((
                    quantile(ours, 99), reference,
                    tail_rate(ours, reference), tail_rate(theirs, reference),
                ))
    print(f"{len(runs)} paired runs with equal total budgets")
    print("size B    align op     p99 MM  p99 rlsf  MM > ref  rlsf > ref")
    for (lo, hi, align, op), rows in pairs.items():
        m, r, mp, rp = map(statistics.median, zip(*rows))
        print(f"{lo:4}-{hi:<4} {align:5} {op:5} {m:8g} {r:9g} {mp:9.2%} {rp:11.2%}")


if __name__ == "__main__":
    main()
