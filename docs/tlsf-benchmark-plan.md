# TLSF benchmark plan

## Goal

Build a benchmark suite that explains Memoman's behavior across allocator paths, memory pressure, and a representative application lifetime. It should help answer:

1. Is the allocator correct for the trace and arena budget?
2. Which allocator paths dominate time or memory overhead?
3. Under what workload does Memoman differ from another bounded allocator, and is the difference repeatable?
4. Does a proposed code change improve the path it targets without harming other paths?

This is a plan for evidence, not a promise that Memoman wins every workload. Report allocator latency separately from game/frame time. Never label a sampled maximum as a hard worst-case execution time (WCET).

## Benchmark layers

Use three complementary layers. Keep each independently runnable so a controlled result does not get obscured by application noise.

### 1. Controlled allocator-path fixtures

Create small repeatable fixtures for each important operation/path. Fixtures set up a known heap state before timing the target operation, then verify the resulting heap after timing. Time allocation, free, and realloc separately.

| Operation | Required states |
| --- | --- |
| Allocate | Small and large requests; exact-bin head fit; higher nonempty size class; same-bin head too small with next class usable; exhaustion/failure |
| Split | Request that leaves a reusable remainder; request that consumes a whole block; split near the minimum block size |
| Free/coalesce | No free neighbors; free left neighbor; free right neighbor; both neighbors; removing a free-list head and a non-head |
| Alignment | Natural alignment; several supported over-alignments; alignment that creates leading padding; alignment with no leading split |
| Realloc | Shrink in place; grow into next free block; move to another block; preserve contents; failure while retaining the original allocation |
| Pool | Add/remove an empty pool; reject removal with live allocations; return the pool to one free block |

Use a setup assertion for every fixture so the intended path is proven before its timing is accepted. The fixtures already in `extras/wcet_benchmark.c` and the profiling hooks in `bench/churn_profile.c` are starting points; inventory them before adding duplicates. Include both Memoman and pinned Conte TLSF for directly comparable paths where their APIs and semantics match. Label Memoman-only internal fixtures clearly.

### 2. Deterministic engine allocation trace

Use the existing Raylib room-stream game as a source of realistic ownership and lifetime patterns. Capture the game-owned allocation events (operation, request size, alignment, allocation ID, and event order), then replay them repeatedly in memory. Keep file I/O, image decoding, rendering, and trace generation outside the timed replay.

Keep the current campaign, backtrack, and large-room churn scenarios as integration traces. Add a trace profile only when it covers a distinct behavior or reveals a gap. In particular, current traces should not be presented as coverage of realloc or unusual alignment unless they actually contain those events. The replay must check allocation IDs, pointer ownership, requested-size accounting, state fingerprint, and final cleanup.

### 3. Sustained churn and capacity pressure

Retain a synthetic mixed-lifetime workload to explore allocator states that the game does not naturally produce. Run a steady-state phase, a fragmentation/pressure phase, and a recovery phase. Make random seeds and generated traces reproducible and include their hash in results. Vary live-set occupancy and size distribution rather than relying on one arena fill level. Include a fixed-size class distribution and a broad distribution; make failures and recovery explicit outcomes, not silently skipped samples.

## Fair comparison rules

- Primary bounded comparison: Memoman versus a pinned revision of Matthew Conte's TLSF, using the same trace, operation order, caller-provided arena size, alignment, compiler, optimization flags, and machine.
- Record the exact Memoman revision, TLSF revision, compiler version, flags, architecture, OS, CPU model, and benchmark configuration with every run.
- Give each bounded allocator an equivalently aligned, freshly initialized arena. Report control-structure bytes and usable pool bytes so equal total budget is not confused with equal usable capacity.
- Keep libc as an optional system-allocator context, clearly marked unbounded and not an equal-arena competitor. Keep O1Heap as a separate bounded reference with its own documented constraints; do not combine all backends into one undifferentiated ranking.
- Alternate backend order within paired runs. Reset heap state for each pair and use the same deterministic trace. Do not let one backend inherit another's warmed or fragmented state.
- Run timing builds without diagnostic instrumentation. Run a separate instrumented build for path counters because counters can change timing.
- Include a null/empty measurement for timer and harness overhead. If an individual operation is near timer resolution, time batches of identical controlled operations and report batch size and per-operation estimate; do not subtract a single overhead estimate and present it as ground truth.

## Correctness gates

Discard a performance pair if any backend fails a correctness gate. For each run:

- Verify the trace hash and expected operation counts.
- Check alignment, non-overlap, and that each free/realloc refers to a live allocation.
- Fill allocations with deterministic sentinels and verify bytes that should survive realloc or neighboring operations.
- Record every allocation failure and whether the workload expects it. Do not continue as if a failed allocation were successful.
- Run allocator validation at defined checkpoints, including after each controlled fixture and at workload phase boundaries.
- At shutdown, require zero live allocations and verify that the pool has recovered to the expected free state. For multi-pool tests, verify pool ownership and removal rules.
- Compare backend-independent state fingerprints and final requested-live-byte totals.

Validation should normally run outside timed regions. If validation cost itself is a target, measure it as a separately named operation.

## Measurements

### Timing

Record separate distributions for malloc, free, realloc, and any explicitly measured pool operation. For trace replay, also report total allocator-only replay time. Report p50, p90, p95, p99, p99.9 when sample count supports it, maximum observed, sample count, and paired-run spread. Report frame or room transition time only as application context.

Use a monotonic high-resolution clock or a documented calibrated cycle counter. Record timer overhead and the timing method. Pin to a CPU and reduce background load for focused local runs where practical. Do not claim hard WCET from host measurements or a finite sample maximum.

### Memory and capacity

At phase boundaries and high-water points, record:

- Requested live bytes and peak requested live bytes.
- Allocator block bytes and peak block bytes, including a clear definition of whether headers/control structures are included.
- Usable arena capacity, control bytes, free bytes, and largest free block.
- Internal overhead attributable to headers/alignment where it can be measured reliably.
- External fragmentation indicator: `1 - largest_free_block / total_free_bytes` when total free bytes is nonzero; report both source values too.
- Allocation failures, failed request sizes, and the live-set/arena occupancy at failure.
- Peak number of live blocks and operation counts by type.

Memory snapshots must be taken at identical trace events across backends. Avoid comparing only final usage: fragmentation and peak transition overlap can be the relevant constraints.

### Path attribution (instrumented build)

Add or consolidate counters for Memoman's key decisions: selected size class, higher-class search, same-class fallback, failed search, block split/no-split, alignment padding, left/right/both-neighbor coalescing, free-list head/non-head removal, realloc in-place/move/failure, and pool lifecycle. Report counts and bytes, not only percentages. Where practical, collect analogous externally observable categories for Conte TLSF; mark internal categories unavailable rather than pretending the implementations take identical paths.

Use the counters to explain a timing or capacity difference. Do not use an instrumented binary for headline latency.

## Repetition and result handling

- First establish a stable local protocol: warm the process outside samples, then run at least 20 paired samples per scenario for focused timing comparisons; increase this when run-to-run spread obscures the effect.
- Interleave or rotate backend order. Report paired deltas and their distribution, not just the ratio of two unrelated averages.
- Preserve raw per-run JSONL and trace inputs. Also emit a compact aggregate suitable for the dashboard. Keep timing results separate from deterministic correctness and memory metrics.
- Treat CI primarily as a correctness and regression smoke check. Do not fail general CI on noisy host timing unless a dedicated stable runner and an agreed tolerance exist.
- For a proposed optimization, compare baseline and candidate builds on the same host and trace, then repeat the result on a second workload that should not be affected.

## Result record

Each record should identify at least:

```text
benchmark/schema version, benchmark and trace revision/hash, scenario and seed,
allocator name/revision/configuration, compiler/version/flags, OS/CPU,
arena bytes/alignment/control bytes/usable bytes, backend order and run number,
timer method/overhead, operation counts and failures, latency distributions,
requested and allocator block high-water values, free/largest-free snapshots,
path counters (instrumented records only), validation result, final fingerprint
```

Store instrumentation mode explicitly so dashboard queries cannot mix profiled and unprofiled timings. The dashboard should show (1) operation latency distributions, (2) capacity and fragmentation over workload phases, (3) path counters for diagnostic runs, and (4) the engine trace summary. Let users filter by scenario, backend, build, and run set; retain links or downloads for raw records.

## How results should drive Memoman work

Do not change the allocator in response to a single outlier or a small median difference near measurement overhead. First identify a repeatable difference, then connect it to a path counter or capacity state, then make one targeted change and rerun the affected fixture plus the full trace.

## Current coverage and evidence

The repository has three complementary benchmark layers:

- `make bench-compare` runs the broad allocator comparison and regenerates the checked-in charts and reference metrics under `docs/bench/`. Bounded allocators share the total-memory budget; libc is an unbounded system reference.
- `make tlsf-bench RUNS=5 CPU=2` runs controlled Memoman paths, matched Memoman/Conte API operations, optional rlsf controls, instrumented churn, and the bounded scene-stream workload. Use `make tlsf-path-bench` for the focused path layer alone.
- `make raylib-room-stream-bench RUNS=5` replays campaign, backtracking, and large-room churn scenarios. It measures game-owned allocation lifetimes; it does not cover every allocator path. See [`raylib-game-plan.md`](raylib-game-plan.md) and [`scene-stream-layout-trial.md`](bench/scene-stream-layout-trial.md).

The controlled fixtures cover higher-tier search, same-bin fallback and failure, minimum-remainder split/no-split, free with zero/one/two neighbors, padded alignment, realloc shrink/grow/move/failure, and pool add/remove. `extras/tlsf_path_compare.c` compares native realloc paths only between MemoMan and Conte TLSF because RLSF and O1Heap do not expose matching APIs. It verifies each designed path, reports per-backend outcomes, and defaults to 20 paired rounds with a paired-median bootstrap interval. Internal path cases are MemoMan-only; compare other allocators only on observable API behavior. `bench/churn_profile.c` records internal counters in an instrumented run and must not be used for headline timing.

The O1Heap adapter does not honor requested alignment (`honors_align: false`), so its fixed-32-byte and mixed-alignment values are not valid alignment comparisons. Check alignment mismatches in the result records; do not present those values as wins or losses for aligned requests.

`make tail-diagnostics RUNS=7 CPU=2` groups single-call tails by request size, alignment, and operation. Its strongest current gap is at 32-byte alignment: allocation p99 was 195 TSC ticks for Memoman and 156 for rlsf across three size bands. The host timer advances in 39-tick steps, so treat one-step differences as inconclusive. `make capacity-diagnostics` sweeps fill and release patterns; `make footprint-attribution` groups linked native text by path, with attribution treated as compiler-dependent diagnostics. Current priorities and decisions are in [`ROADMAP.md`](../ROADMAP.md).

A five-run integrated path and scene-stream pass on 2026-12-13 completed its correctness checks with matching Conte scene fingerprints and no allocation failures. Scene p50 medians were 2,640 vs. 2,660 ns for frame work, 130 vs. 150 ns per allocator call, and 233,110 vs. 233,660 ns for scene load (Memoman vs. Conte). These are host observations near timer and scheduler noise, not a general performance claim.

The optional `MEMOMAN_ALIGN=32` profile reduced fixed-32-byte and mixed pair cost in the 12-run paired comparison, but reduced small-request capacity. The headless scene-stream layout trials showed no meaningful overall win. Keep 32-byte base alignment optional until a representative application trace justifies the tradeoff; full measurements and the reproduction command are in [`scene-stream-layout-trial.md`](bench/scene-stream-layout-trial.md).

## Historical experiment outcomes

Most values use the curated dashboard's paired medians; the 20-pair align32 bin-head rerun below records a direct paired A/B result. Older prose in this file used different aggregates and should not be mixed with these values. Lower pair cost is better. Raw `build/` directories are local artifacts, not durable result inputs.

| Experiment | Historical result | Decision / caveat |
| --- | --- | --- |
| Aligned bin-head fast path | Eight pairs: fixed-32 108.47→103.40 ticks (7/8 wins), mixed 97.26→93.00 (8/8). Candidate allocation p99 was 195 ticks in all six tail runs; baseline was 156 in five. | Removed: throughput gain came with worse tail. |
| Aligned bin-head fast path, 20-pair rerun | Ryzen 7 3800X, GCC 15.2 `-O2`, CPU 2, 70 KiB equal-budget arena: fixed-32 candidate/base median ratio 1.0070 (7/20 wins); mixed 0.9798 (12/20); natural 0.9824 (12/20). Allocation p99 tied at 195 ticks; p99.9 worsened 234→273 ticks (0/20 wins). Free p99 and p99.9 tied. | Rejected: the primary aligned mode was slightly slower and its allocation tail worsened. All modes had identical live/requested bytes and block counts, equal 1,368-byte control sizes, and zero allocation, alignment, or initialization failures. The harness has no placement fingerprint. Candidate SHA-256 `e20d3fdc73c2347b205bb026e3d527fe6505f89efb388f09c50274b560d6a24e`; baseline `src/memoman.c` SHA-256 `4c1c02ca9c7ba2837b638911d8bb12915e7598dfb56770369b02f3360210a4a1`. Raw runs are local under `bench/build/align32-head-ab-cpu2-20/`. |
| Fused allocation split | Six pairs: fixed-32 104.77→103.56 ticks (6/6), mixed 96.50→95.98 (4/6); allocation p99 175.5→156 ticks (2/6). Placement hash matched over 128,000 requests; seven edge fixtures passed. | Kept as the default path; legacy branch and target removed. |
| Class-boundary shortcut | Six pairs: fixed-32 102.80→103.62 ticks (0/6), mixed 96.38→97.03 (1/6). Placement matched over 128,000 requests. | Rejected; branch and target removed. |
| Eager bin-head load | Six pairs: mixed 100.33→98.41 ticks (4/6); fixed-32 effectively flat. Free p99 156→117 ticks (4/6). Placement matched over 128,000 requests. | Kept the lazy selected-bin lookup; eager branch and target removed. |
| Fused free/coalescing | Six pairs: fixed-32 104.30→101.57 ticks (5/6), mixed 96.69→95.65 (3/6); allocation and free p99 each improved in three pairs. Placement matched over 128,000 requests. A separate linked probe measured 1,987→1,891 native and 1,703→1,639 wasm bytes. | Kept as the default path; legacy branch and target removed. Size probe is historical. |
| Non-head unlink shortcut (retired) | Current 12-pair rerun: fixed-32 100.69→101.41 ticks (6/12), mixed 96.60→96.37 (7/12), natural 77.64→77.51 (7/12). Allocation p99 195→175.5 ticks (4/12), p99.9 234→234 (3/12); free p99 136.5→117 (4/12), p99.9 195→156 (6/12). | No stable throughput win. The tail deltas are near the timer's 39-tick step. Retired the compile-time branch and target; retain this result as historical evidence. Earlier six-pair results used a different bounded-comparator budget and should not be compared with current rlsf results. |
| Out-of-line unlink (retired) | Current 12-pair rerun: fixed-32 101.31→106.76 ticks (1/12), mixed 95.88→100.72 (1/12). Allocation p99 195→156 ticks (7/12); p99.9 234→234 (3/12). Free p99 156→156 (1/12); p99.9 175.5→195 (1/12). Linked `.text`: x86-64 1,715→1,651 bytes; wasm32 unchanged at 1,554. | The 64-byte native reduction did not justify the roughly 5% slowdown. Retired the attribute branch and target. This macro had no effect on wasm, whose unlink function was already noinline. |
| GCC `-Os -flto` profile | Current 12-pair rerun: fixed-32 103.07→104.06 ticks (5/12), mixed 96.41→97.37 (3/12), natural 79.41→80.29 (5/12). Allocation p99/p99.9 tied at 195/234 ticks; free p99 117→156 (1/12), p99.9 156→195 (0/12). Linked `.text`: x86-64 1,715→1,349 bytes; wasm32 1,554→1,452. | Keep as an optional footprint profile. It saves 366 native and 102 wasm bytes at roughly 1% slower paired throughput. The target records both timing and linked size. |
| Shared malloc/memalign | Current 12-pair rerun: mixed 95.71→92.13 ticks (12/12), fixed-32 101.24→99.14 (12/12), natural alignment 77.58→80.52 (1/12). Allocation p99 195→156 ticks (8/12), p99.9 234→195 (8/12); free p99/p99.9 tied at 117/156 ticks (3/12 wins each). Linked `.text`: x86-64 1,715→1,587 bytes; wasm32 1,554→1,494. | Keep only as a macro-isolated candidate pending the real game-engine trace: the mixed/fixed-32 gains and smaller code come with a repeatable natural-alignment regression. Do not promote by synthetic results alone. |

The current shared-allocation, unlink-head, outline-unlink, and `-Os -flto` reruns used 12 alternating paired runs on CPU 2 with GCC 15.2.0, `-O2 -DNDEBUG -fno-plt -ffunction-sections -fdata-sections`, 70 KiB bounded arenas, and equal Memoman control allocation (1,368 bytes each). Their working-tree source hashes were `76c39325` for shared allocation and unlink-head, `d15b0463` for outline-unlink, and `82ffb042` for `-Os -flto`; the recorded Git HEAD was `94607bb`. GCC's driver performs LTO when linked objects were compiled with `-flto` [as documented by GCC](https://gcc.gnu.org/onlinedocs/gcc/Optimize-Options.html#Optimize-Options). The harness verified initialization, allocation failures, and returned alignment, but did not compare placement fingerprints. Tail percentiles move in coarse 39-tick steps. The historical numbers above are useful for their direct Memoman A/B direction; older rlsf-relative comparisons used an accounting convention that did not charge rlsf's external control storage to the arena.

The unlink-shortcut trials used the original pool-size convention. Do not compare them with current equal-total-budget results. The `-Oz -flto` layout probe is now part of `make align32-profile-bench`; broader 32-byte capacity sweeps remain under `make capacity-diagnostics-align32`.

## Result ownership and reproduction

| Data | Owner and purpose |
| --- | --- |
| `docs/bench/*.json` and `*.svg` | `bench/run.sh`, `bench/aggregate.py`, and `bench/plot.py` generate checked-in comparison data and README charts. Stress JSON retains a deterministic 2,000-sample subset per allocator/range from 14,000 observations: full observations determine p10/median/p90/max, while retained samples drive violin KDE and the sample-derived p99 chart axis. Keep these arrays because ignored raw runs are not available in a clean checkout and they are required to reproduce those plots. Regenerate charts locally with `python3 bench/plot.py docs/bench`; the Pages workflow removes `.samples` from published dashboard JSON. |
| `dashboard/experiments.json` | Curated diagnostics snapshot published by the Pages workflow; do not regenerate it from local build directories. |
| Pages `data/runs.jsonl` | CI appends per-push example and comparison history; the dashboard uses it for branch/time-series views. |
| `build/` JSONL and binaries | Local raw runs and compiler outputs. Record metadata with a result, but do not treat these ignored files as durable evidence. |

Reproduce the main layers with `make bench-compare`, `make tlsf-bench RUNS=5 CPU=2`, `make align32-profile-bench RUNS=12 CPU=2`, and `make size-build-ab RUNS=12 CPU=2`. Run `make capacity-diagnostics-align32` for the broader optional-layout sweep. Keep raw timing separate from instrumented path counts, record compiler/flags/machine/arena/run order/timer method, and never present a sampled maximum as hard WCET. The Pages workflow publishes the curated snapshot and CI history separately.
