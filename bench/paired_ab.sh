#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Compare two memoman sources and one fixed rlsf instance in the same executable.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=..
D=${OUT:-build-paired-ab}
BASE_SRC=${1:-$ROOT/src/memoman.c}
NEW_SRC=${2:?usage: paired_ab.sh [base.c] candidate.c [runs]}
RUNS=${3:-15}
CPU=${CPU-2}
CFLAGS=${CFLAGS:-"-O2 -DNDEBUG -fno-plt -ffunction-sections -fdata-sections -std=c99 -I$ROOT/src -I."}
MEMOMAN_CFLAGS=${MEMOMAN_CFLAGS:--DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4}
MEMOMAN_BASE_CFLAGS=${MEMOMAN_BASE_CFLAGS:-$MEMOMAN_CFLAGS}
MEMOMAN_NEW_CFLAGS=${MEMOMAN_NEW_CFLAGS:-$MEMOMAN_CFLAGS}
mkdir -p "$D"
./fetch.sh tlsf o1heap umm_malloc dlmalloc

{
  printf 'commit=%s\n' "$(git rev-parse HEAD)"
  printf 'cpu=%s\nruns=%s\ncflags=%s\n' "$CPU" "$RUNS" "$CFLAGS"
  printf 'base_flags=%s\nnew_flags=%s\n' "$MEMOMAN_BASE_CFLAGS" "$MEMOMAN_NEW_CFLAGS"
  printf 'equal_total_budget=%s\n' "${BENCH_EQUAL_TOTAL_BUDGET:-unset}"
  gcc --version | sed -n '1p'
  sha256sum "$BASE_SRC" "$NEW_SRC" stress.c
} > "$D/metadata.txt"

if ! command -v cargo >/dev/null && [ -x "$HOME/.cargo/bin/cargo" ]; then PATH=$HOME/.cargo/bin:$PATH; fi
cargo build --quiet --release --locked --manifest-path rlsf_ffi/Cargo.toml --target-dir "$D/cargo"

symbols=(mm_create mm_create_with_pool mm_destroy mm_add_pool mm_remove_pool mm_reset
  mm_get_pool mm_get_pool_for_ptr mm_malloc mm_memalign mm_realloc mm_free mm_block_size
  mm_size mm_align_size mm_block_size_min mm_block_size_max mm_pool_overhead mm_alloc_overhead
  mm_validate mm_validate_pool mm_check mm_check_pool mm_walk_pool)
build_variant() {
  local variant=$1 source=$2 prefix=$3
  local defs=()
  for symbol in "${symbols[@]}"; do defs+=("-D${symbol}=${prefix}_${symbol}"); done
  local memoman_cflags=$MEMOMAN_BASE_CFLAGS
  if [[ $variant == new ]]; then memoman_cflags=$MEMOMAN_NEW_CFLAGS; fi
  gcc $CFLAGS $memoman_cflags "${defs[@]}" -c "$source" -o "$D/$variant.memoman.o"
  gcc $CFLAGS $memoman_cflags "${defs[@]}" "-Dbench_memoman=bench_memoman_${variant}" \
    "-DBENCH_MEMOMAN_NAME=\"memoman-${variant}\"" \
    "-DBENCH_MEMOMAN_VERSION=\"${variant}\"" \
    -c adapters/memoman.c -o "$D/$variant.adapter.o"
}

build_variant base "$BASE_SRC" base
build_variant new "$NEW_SRC" new
gcc $CFLAGS -DBENCH_DUAL_MEMOMAN -c stress.c -o "$D/stress.o"
gcc $CFLAGS -c adapters/rlsf.c -o "$D/rlsf.adapter.o"
gcc $CFLAGS -Ithird_party/tlsf -c adapters/tlsf.c -o "$D/tlsf.adapter.o"
gcc $CFLAGS -Ithird_party/tlsf -c third_party/tlsf/tlsf.c -o "$D/tlsf.o"
gcc $CFLAGS -std=c11 -Ithird_party/o1heap/o1heap -c adapters/o1heap.c -o "$D/o1heap.adapter.o"
gcc $CFLAGS -std=c11 -Ithird_party/o1heap/o1heap -c third_party/o1heap/o1heap/o1heap.c -o "$D/o1heap.o"
gcc $CFLAGS -Iadapters/umm_cfg -Ithird_party/umm_malloc/src -c adapters/umm.c -o "$D/umm.adapter.o"
gcc $CFLAGS -Iadapters/umm_cfg -Ithird_party/umm_malloc/src -c third_party/umm_malloc/src/umm_malloc.c -o "$D/umm.o"
gcc $CFLAGS -DONLY_MSPACES=1 -DHAVE_MMAP=0 -DHAVE_MORECORE=0 -DUSE_LOCKS=0 -DNO_MALLINFO=1 \
  -c adapters/dlmalloc.c -o "$D/dlmalloc.adapter.o"
gcc $CFLAGS -DONLY_MSPACES=1 -DHAVE_MMAP=0 -DHAVE_MORECORE=0 -DUSE_LOCKS=0 -DNO_MALLINFO=1 \
  -c third_party/dlmalloc/malloc.c -o "$D/dlmalloc.o"
gcc $CFLAGS -c adapters/glibc.c -o "$D/glibc.adapter.o"
gcc -o "$D/stress" "$D/stress.o" "$D/base.memoman.o" "$D/base.adapter.o" \
  "$D/new.memoman.o" "$D/new.adapter.o" "$D/rlsf.adapter.o" \
  "$D/cargo/release/librlsf_ffi.a" "$D/tlsf.adapter.o" "$D/tlsf.o" \
  "$D/o1heap.adapter.o" "$D/o1heap.o" "$D/umm.adapter.o" "$D/umm.o" \
  "$D/dlmalloc.adapter.o" "$D/dlmalloc.o" "$D/glibc.adapter.o" -lpthread -ldl

runner=()
if [ -n "$CPU" ]; then
  command -v taskset >/dev/null || { echo "CPU pinning requires taskset" >&2; exit 2; }
  runner=(taskset -c "$CPU")
fi
for run in $(seq "$RUNS"); do
  reverse=()
  if ((run % 2 == 0)); then reverse=(env BENCH_AB_REVERSE=1); fi
  for mode in align mixed ${BENCH_AB_EXTRA_MODES:-}; do
    "${reverse[@]}" "${runner[@]}" "$D/stress" "$mode" 2000 >"$D/${mode}-${run}.json"
  done
done

python3 - "$D" "$RUNS" "${BENCH_AB_EXTRA_MODES:-}" <<'PY'
import json, statistics, sys
from pathlib import Path
d, runs = Path(sys.argv[1]), int(sys.argv[2])
paired = {name: [] for name in ("base", "new")}
direct = []
for i in range(1, runs + 1):
    data = json.loads((d / f"align-{i}.json").read_text())
    allocs = {a["name"]: a for a in data["allocators"]}
    rlsf = allocs["rlsf"]
    rlsf_ranges = next(x["ranges"] for x in rlsf["by_align"] if x["align"] == 32)
    rlsf_mean = statistics.mean(x["median"] for x in rlsf_ranges)
    means = {}
    for name in ("base", "new"):
        item = allocs[f"memoman-{name}"]
        ranges = next(x["ranges"] for x in item["by_align"] if x["align"] == 32)
        mean = statistics.mean(x["median"] for x in ranges)
        means[name] = mean
        paired[name].append(mean / rlsf_mean)
    direct.append(means["new"] / means["base"])
    print(f"run {i:02}: base={means['base']:.1f} new={means['new']:.1f} "
          f"new/base={direct[-1]:.4f} base/rlsf={paired['base'][-1]:.4f} "
          f"new/rlsf={paired['new'][-1]:.4f}")
for name in paired:
    print(f"{name}: median paired 32 B ratio={statistics.median(paired[name]):.4f}")
print(f"candidate/base median={statistics.median(direct):.4f}; "
      f"candidate wins {sum(x < 1 for x in direct)}/{runs} paired runs")
modes = ["align", "mixed", *sys.argv[3].split()]
for mode in modes:
    for i in range(1, runs + 1):
        data = json.loads((d / f"{mode}-{i}.json").read_text())
        for item in data["allocators"]:
            if item["name"] not in ("memoman-base", "memoman-new"):
                continue
            results = (item.get("ranges", []) if mode != "align" else
                       [r for group in item["by_align"] for r in group["ranges"]])
            if mode == "tail":
                results = [item["tail"]]
            if any(not r or any(r.get(k) for k in ("failures", "misaligned_slots", "init_failed"))
                   for r in results):
                raise SystemExit(f"{mode} run {i}: invalid {item['name']} result")

if "tail" in modes:
    for operation in ("alloc", "free"):
        for quantile in ("p99", "p999"):
            values = {"memoman-base": [], "memoman-new": []}
            for i in range(1, runs + 1):
                data = json.loads((d / f"tail-{i}.json").read_text())
                for item in data["allocators"]:
                    if item["name"] in values:
                        values[item["name"]].append(item["tail"][operation][quantile])
            base, new = values.values()
            print(f"{operation} {quantile}: base {statistics.median(base):g}, "
                  f"new {statistics.median(new):g} ticks; improved "
                  f"{sum(n < b for b, n in zip(base, new))}/{runs} pairs")

PY
