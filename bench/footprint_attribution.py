#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Attribute linked native benchmark code to symbols and allocator operations."""

import argparse
import hashlib
import json
from pathlib import Path
import platform
import re
import subprocess

ROOT = Path(__file__).resolve().parent.parent
TEXT_SYMBOL = re.compile(r"^([0-9a-f]+)\s+\S+\s+F\s+\.text\s+([0-9a-f]+)\s+(.+)$")
GROUPS = ("initialize", "allocate", "free", "shared block helpers", "adapter and support")


def output(*args):
    return subprocess.check_output(args, text=True, cwd=ROOT)


def group(name):
    if name.startswith(("mm_create", "rlsf_bench_init", "pool_init", "pool_register",
                        "control_construct", "init", "o1heapInit", "tlsf_create", "tlsf_add_pool")):
        return "initialize"
    if name.startswith(("mm_malloc", "mm_memalign", "rlsf_bench_alloc", "block_locate_free",
                        "alloc", "o1heapAllocate", "tlsf_malloc", "tlsf_memalign")):
        return "allocate"
    if name.startswith(("mm_free", "rlsf_bench_free", "block_merge", "dealloc",
                        "o1heapFree", "tlsf_free")):
        return "free"
    if name.startswith(("block_prepare", "insert_free_block", "remove_free_block",
                        "block_split", "block_insert", "block_trim")) or name.endswith((
        "::link_free_block", "::unlink_free_block"
    )):
        return "shared block helpers"
    return "adapter and support"


def inspect(path):
    # objdump identifies the output section, so e.g. .init and .fini are
    # excluded even though nm would label them as text symbols.
    symbols = {}
    for line in output("objdump", "-t", "-C", str(path)).splitlines():
        match = TEXT_SYMBOL.fullmatch(line)
        if match:
            addr, length, name = match.groups()
            if int(length, 16):
                symbols.setdefault((int(addr, 16), int(length, 16)), []).append(name)
    section_bytes = next(int(line.split()[1]) for line in output("size", "-A", str(path)).splitlines()
                         if line.split()[:1] == [".text"])
    return section_bytes, symbols


def profile_report(directory, profile, arch):
    binaries = directory / f"build-{profile}" / f"size-{arch}"
    null_size, null_symbols = inspect(binaries / "null")
    common_names = {name for names in null_symbols.values() for name in names}
    metadata = directory / profile / "metadata.txt"
    items = {}
    for backend in ("memoman", "rlsf", "tlsf", "o1heap"):
        binary = binaries / backend
        section_bytes, symbols = inspect(binary)
        rows = []
        for (_, length), names in symbols.items():
            names = [name for name in names if name not in common_names]
            if names:
                rows.append({"names": names, "bytes": length, "group": group(names[0])})
        rows.sort(key=lambda row: (-row["bytes"], row["names"]))
        linked_bytes = section_bytes - null_size
        groups = {label: sum(row["bytes"] for row in rows if row["group"] == label) for label in GROUPS}
        items[backend] = {
            "linked_text_bytes": linked_bytes,
            "attributed_bytes": groups,
            "unattributed_delta_bytes": linked_bytes - sum(groups.values()),
            "symbols": rows,
            "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        }
    return {
        "baseline_text_bytes": null_size,
        "build_metadata": metadata.read_text().splitlines() if metadata.exists() else [],
        "allocators": items,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rebuild", action="store_true", help="run make footprint-compare first")
    args = parser.parse_args()
    if args.rebuild:
        subprocess.run(["make", "footprint-compare"], cwd=ROOT, check=True)
    directory = ROOT / "build" / "footprint-compare"
    arch = platform.machine()
    profiles = {name: profile_report(directory, name, arch) for name in ("speed", "size")}
    report = {
        "architecture": arch,
        "profiles": profiles,
        "notes": [
            "The linked .text delta subtracts the null probe.",
            "Symbols shared by name with the null probe are excluded from attribution.",
            "Attribution groups identify linked functions, with inlined helpers charged to their callers.",
            "The unattributed delta includes padding and changes to shared probe symbols.",
        ],
    }
    target = directory / "native-attribution.json"
    target.write_text(json.dumps(report, indent=2) + "\n")
    for profile, data in profiles.items():
        print(f"\n{profile} profile, bytes")
        print(f"{'Allocator':16} {'Linked':>6} {'Init':>6} {'Alloc':>6} {'Free':>6} {'Shared':>6} {'Other':>6} {'Residual':>8}")
        for backend, item in data["allocators"].items():
            print(f"{backend:16} {item['linked_text_bytes']:6} "
                  + " ".join(f"{item['attributed_bytes'][label]:6}" for label in GROUPS)
                  + f" {item['unattributed_delta_bytes']:8}")
    print(f"\n{target}")


if __name__ == "__main__":
    main()
