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

## Current follow-up diagnostics

Three focused probes now supplement the broad stress and scene-stream workloads:

- `make tail-diagnostics RUNS=7 CPU=2` records per-size/alignment allocation and
  free latency histograms from paired Memoman/rlsf processes with equal total
  budgets. Seven runs found the clearest remaining timing gap at 32-byte
  alignment: Memoman allocation p99 was 195 TSC ticks versus rlsf's 156 in all
  three size bands (16–255, 256–511, and 512–1023 bytes). Other groups' p99s
  generally tied. The 39-tick timer step is coarse, so use these results to
  target a fixture, not to claim broad latency dominance.
- `make footprint-attribution` maps linked native text symbols to initialize,
  allocate, free, and shared-helper groups. In the size build Memoman is 1,301
  bytes versus rlsf's 1,101. The free group accounts for the largest positive
  difference (400 vs 188 bytes); allocation is 485 vs 426, while initialize
  and shared helpers are smaller or nearly equal. Symbol grouping depends on
  compiler inlining and is diagnostic, not an exact per-operation cost model.
- `make capacity-diagnostics` sweeps uniform request sizes and probes whether
  larger blocks remain available after alternating, clustered, and full
  releases in a 70 KiB total budget. At 16-byte alignment, Memoman's largest
  successful swept request was 18,432 / 45,056 / 69,632 bytes after those
  three release patterns, versus rlsf's 16,384 / 40,960 / 65,536. This is a
  discrete sweep, not an exact maximum-block measurement. Uniform fills also
  show Memoman ahead of rlsf in successful allocations at 17 bytes (2,196 vs
  1,095) and 256 bytes (258 vs 243).

The dashboard's published experiment snapshot contains the summarized results.
Raw process records and capacity JSONL remain under `build/` for local analysis.
### 32-byte base-alignment experiment

The 32-byte allocation path in a 16-byte base build adds 16 bytes of worst-case
search room, rounds the returned pointer, and stores a tagged back-pointer.
`MEMOMAN_ALIGN=32` makes the same request use the ordinary allocation path.
An eight-run paired experiment on CPU 2 measured:

| Metric | 16-byte default | 32-byte build | Candidate wins |
| --- | ---: | ---: | ---: |
| Fixed 32-byte pair cost (TSC ticks) | 101.42 | 76.21 | 8/8 |
| Mixed alignment pair cost | 96.55 | 76.39 | 8/8 |
| Natural alignment pair cost | 78.64 | 76.50 | 6/8 |
| Allocation p99 (TSC ticks) | 195 | 156 | 6/8 |
| Allocation p99.9 (TSC ticks) | 234 | 195 | 5/8 |

The layout change is promising, but has a capacity tradeoff. In the 70 KiB
fill probe it reduced the 256-byte fill from 258 to 244 blocks and clustered
release's largest successful swept allocation from 45,056 to 40,960 bytes.
It still matched or exceeded rlsf on the sampled fill sizes and exceeded its
largest swept request after alternating or full release. Linked text changed
from 1,715 to 1,699 bytes (speed build), 1,301 to 1,292 bytes (size build) on
x86-64; wasm32 was effectively flat at 1,554 to 1,551 and 1,459 to 1,463.

Repeat the comparison with `make align32-layout-ab RUNS=8 CPU=2`,
`make capacity-diagnostics-align32`, and `make align32-layout-footprint`.
Keep this as a compile-time layout option for now. Before changing the default,
check application traces with many 16-byte-aligned small objects and verify
placement fingerprints and the full correctness suite under both layouts.

Examples:

- High same-bin fallback or search cost: examine class mapping and bounded search behavior.
- High alignment padding: examine alignment split rules and request patterns.
- High block overhead or poor largest-free capacity under pressure: investigate splitting, coalescing, and workload size classes.
- Slow free when both neighbors are free: inspect coalescing and free-list removal paths.
- Realloc moves/fails often: examine growth patterns and in-place expansion behavior.
- Good microbenchmark but no trace change: the optimized path is not material to this workload; do not claim an application benefit.

Accept a change only when correctness remains intact, the targeted metric improves repeatably beyond observed noise, and the full engine trace does not show a material regression in latency or usable capacity.

## Current status and first steps

The current suite has a useful deterministic Raylib room lifecycle, controlled allocator fixtures in `extras/wcet_benchmark.c`, and Memoman churn attribution in `bench/churn_profile.c`. These pieces answer different questions and should remain distinct. The room trace currently measures a narrow game-owned allocation path; it cannot by itself show every TLSF path or justify a general game-performance claim. Its per-operation samples also need careful interpretation when they approach clock-pair overhead.

### Existing coverage inventory

This matrix is based on the current fixtures in `extras/wcet_benchmark.c`, the optional `WCET_COMPARE_RLSF` comparisons in that file, and `bench/churn_profile.c`. “Partial” means a related path exists, but one or more requested states, assertions, or backend comparisons are absent.

| Area | Existing evidence | Status | Remaining gap |
| --- | --- | --- | --- |
| Basic malloc | Memoman `malloc_small`; matched batched malloc/free and `malloc_64` against Conte | Covered for basic observable API behavior | Add larger request classes if a target workload identifies them; internal exact-bin selection remains Memoman-only |
| Higher-class search | `malloc_higher_tier` asserts the first block is in a higher class | Covered for Memoman internal path | Conte's internal search class is not inferred from API timing; compare only observable outcomes |
| Same-bin fallback | `malloc_same_bin_fallback` leaves the request's own bin as the only populated class and asserts that its head fits; `malloc_own_bin_too_small` checks failure when the head is undersized | Covered for Memoman's own-bin fallback and failure | This Memoman-specific policy is not claimed for Conte; the matched large-request failure is a separate API-level case |
| Split behavior | `memoman_path_edges.c` verifies exact minimum-remainder split and just-below-threshold no-split outcomes, including reuse of the minimum free block | Covered for Memoman | Add cross-backend observable split/capacity comparisons; internal remainder layouts remain allocator-specific |
| Free without neighbors | Memoman `free_no_coalesce`; matched Conte API path | Covered for no-neighbor free | Keep timer and batch details with each result |
| Free with neighbors | Memoman `free_coalesce2`; matched Conte API fixtures cover left/right/both | Covered for observable neighbor states | Internal coalescing steps remain allocator-specific; preserve setup state checks |
| Free-list head removal | `memoman_path_edges.c` times right-neighbor coalescing with the free block at list head and non-head | Covered for Memoman | Conte's internal list topology is not compared; only its public behavior and timing are |
| Alignment | Memoman padded path; matched 32-byte allocation path against Conte with pointer-alignment checks | Covered for one over-aligned API case | Add a broader alignment sweep only for a real workload need; internal padding paths remain Memoman-only |
| Realloc | Memoman growth/move/shrink/failure fixtures; matched Conte API shrink/grow/move/failure fixtures with payload checks | Covered for sampled API outcomes | Record moved/in-place proportions if realloc behavior becomes a decision metric |
| Allocation failure | Memoman own-bin-head-too-small; matched large-request failure against Conte | Covered for two failure causes | Add trace-driven capacity failure cases; do not merge these failure types |
| Pool lifecycle | `memoman_path_edges.c` measures add/remove of an empty second pool and checks rejection/removal around a live allocation | Covered for Memoman | Keep lifecycle separate from malloc/free comparisons; Conte multi-pool lifecycle is out of scope for the current adapter |
| Churn path counters | `churn_profile.c` emits versioned instrumented JSONL for attempts/failures, bins, higher tier, padding, splits, coalescing counts, and free TSC groups by neighbor/head count | Covered for current Memoman profile | No realloc counters; keep profile records visibly separate from uninstrumented timings |
| Engine trace | Room-stream scenarios report deterministic fingerprints, counts, peak requested/used bytes, failures, and allocator-call percentiles | Useful integration coverage | Current trace does not cover all allocator paths; retain as app-lifecycle evidence, not universal path coverage |

The same-bin fixtures cover a specific bounded fallback: when the upward good-fit search finds no class, Memoman may take the head of the request's own class if it fits; if that head is too small, it fails. It does not scan later entries in that list. The default focused suite exercises both outcomes and Memoman realloc payload preservation. `memoman-vs-conte-paths.jsonl` compares observable malloc/free/alignment/realloc behavior using identical operation sequences and fresh equal-size arenas. It cannot prove that Conte TLSF follows Memoman's internal search, split, or list-removal path. The optional `WCET_COMPARE_RLSF` mode remains a separate comparison with Rust rlsf.

The full local entry point is `make tlsf-bench RUNS=5`; pass `CPU=2` to pin focused path runs to an available CPU. `make tlsf-path-bench` runs only the focused layer. The full target runs its timing phases sequentially and writes separate JSONL records under `build/tlsf-path-bench/` for Memoman paths, Memoman-only edge paths, matched Memoman-versus-Conte API paths, optional Memoman-versus-rlsf controls, and instrumented Memoman churn. Matched API and edge records retain raw `samples_ns` arrays alongside summaries; the WCET-style core records retain aggregate distributions. Conte TLSF scene-stream records go to `build/scene-stream/latest.jsonl`, with four per-scene capacity/fragmentation snapshots for each backend. `metadata.txt` records compiler, flags, machine, source hashes, and working-tree state. Scene-stream tests application-style lifetimes rather than every internal allocator path.

### Smoke-run evidence

On 2026-12-13, the integrated `make tlsf-bench RUNS=5` pass completed successfully. All five Conte scene-stream records reported `all_ok: true`, zero allocation failures for both allocators, matching state fingerprints, and identical allocation/reallocation/free counts. All Memoman path and edge fixtures passed. The matched Conte API suite emitted 22 records across 11 operations; every backend sample passed allocator validation and payload/alignment checks. Raw samples are present for all 110,000 matched API calls and 35,000 edge cases. Each scene-stream backend emitted 32 phase snapshots (eight scenes × four phases). The churn profile completed as versioned diagnostic JSONL. The optional Memoman-versus-rlsf run was skipped because Cargo is not installed; the output records the skip.

Five-run scene-stream p50 medians from this host:

| Metric | Memoman | Conte TLSF |
| --- | ---: | ---: |
| Frame work | 2,640 ns | 2,660 ns |
| Allocator call | 130 ns | 150 ns |
| Scene load | 233,110 ns | 233,660 ns |
| Scene unload | 1,770 ns | 1,730 ns |
| Pool add/remove cycle | 380 ns | 740 ns |
| Peak requested live bytes | 236,285 B | 236,285 B |
| Peak allocator block bytes | 238,528 B | 237,992 B |
| Control structure bytes | 3,520 B | 13,072 B |

Matched API microbench p50, in nanoseconds per call (64 operations per batch):

| Operation | Memoman | Conte TLSF | Paired p50 delta, TLSF − Memoman |
| --- | ---: | ---: | ---: |
| malloc 64 B | 11 | 18 | +7 ns |
| malloc failure | 5 | 6 | +1 ns |
| free, no free neighbors | 6 | 10 | +4 ns |
| free, left neighbor | 9 | 9 | 0 ns |
| free, right neighbor | 9 | 9 | 0 ns |
| free, both neighbors | 11 | 10 | −1 ns |
| memalign 32 B | 14 | 23 | +9 ns |
| realloc shrink | 8 | 10 | +2 ns |
| realloc grow | 27 | 32 | +5 ns |
| realloc move | 30 | 31 | +2 ns |
| realloc failure | 8 | 7 | −1 ns |

These are host-specific observations, not a general speed claim. The single-operation WCET-style samples often sit at the 20 ns timer-pair p50; the matched measurements reduce that cost by batching but still include scheduler and clock effects. Conte is slightly faster in the two coalescing cases here, while Memoman is lower on several other micro-path medians. More raw samples and another machine are needed before treating the small deltas as an optimization target.

This verifies that the layered run is executable and its workload correctness checks pass. It is not evidence of a speed win: focused single-operation p50 values are often near the timer's 20 ns p50 / 30 ns p99 overhead, and the five application runs contain visible scheduler outliers. Use batch timing and paired-run distributions for performance conclusions.

Completed benchmark setup:

- Retain raw per-operation samples for paired API and internal edge fixtures.
- Record scene-stream capacity and fragmentation at load, mid-churn, late-churn, and pre-unload; the dashboard plots the mean largest-free / free-bytes ratio by phase.

Remaining optional extension: add engine-trace phase snapshots if a decision depends on that workload; current phase snapshots are in the bounded scene-stream benchmark. Keep rlsf distinct from Conte TLSF in any comparisons.

### rlsf and o1heap controls

The shell initially reported Cargo missing because rustup's `~/.cargo/bin` was not on `PATH`; Cargo 1.100.1 and Rust 1.100.1 were already installed. The Makefile now detects that standard rustup location, and `bench/run.sh` already had the same fallback. `bench/run.sh` also accepts `BUILD_DIR` so a comparison can keep compiler outputs outside the repository's existing benchmark build directory.

On 2026-12-13, `REPEATS=7 BATCHES=2000 bench/run.sh` completed its mixed, natural-alignment, fixed-alignment, capacity, and tail workloads with Memoman, rlsf 0.2.3, o1heap 3.0.0, and the existing controls. Timing ran pinned to CPU 2 on the Ryzen 7 3800X. The seven allocator positions rotate once per independent process, balancing each allocator across all positions. There are 14,000 measured batch samples per range and alignment. The timing table reports the mean of ten per-range medians computed from the pooled 14,000 samples, in TSC ticks (not nanoseconds); brackets show the observed min–max of the seven per-run means across those ranges.

| Workload | Memoman | rlsf | o1heap |
| --- | ---: | ---: | ---: |
| Mixed sizes/alignments | 95.1 [94.6–96.5] | 122.3 [121.6–124.8] | 83.7 [82.7–103.6] |
| Natural alignment | 77.8 [76.5–84.2] | 104.6 [103.6–109.9] | 84.2 [82.4–89.7] |
| Fixed 8-byte alignment | 77.8 [77.0–87.7] | 103.8 [100.7–105.8] | 83.1 [80.9–87.7] |
| Fixed 16-byte alignment | 76.3 [73.0–77.6] | 104.2 [102.8–105.5] | 83.5 [79.8–91.5] |
| Fixed 32-byte alignment | 102.5 [99.8–113.3] | 104.2 [99.3–115.7] | 84.6 [79.5–99.2]* |
| Mean arena fill before failure | 74.1% | 69.9% | 53.6% |
| Allocate p99 / p99.9 | 195 / 234 ticks | 156 / 195 ticks | 117 / 195 ticks |

`*` o1heap's adapter does not implement requested alignment (`honors_align: false`), so its 32-byte result is not a valid aligned-allocation comparison. The harness now reports misaligned live slots; o1heap had 15,540 mismatches in the 32-byte runs and 4,305 in mixed alignment, while all supported allocators had zero. Capacity is deterministic: mean fill before first failure was 74.09% for Memoman, 69.93% for rlsf, and 53.62% for o1heap, identical across all seven repetitions. Tail entries are medians of per-run percentiles after an untimed 16,384-operation warm-up; the TSC step is 39 ticks and p99 varied by at most one step. Treat those quantized tail values as directional. The broad suite is a matched workload control, not a universal ranking. The focused API path harness currently compares Memoman directly with Conte TLSF and rlsf; o1heap's fixed API and alignment contract make that TLSF path matrix a different comparison.

The separate focused Memoman-vs-rlsf run passed. For 256-byte allocations, p50 was 9.22 ns vs 10.78 ns at 16-byte alignment and 11.88 ns vs 10.78 ns at 32-byte alignment. For frees with 0/left/right/both free neighbors, Memoman p50 was 6.09/9.53/9.06/11.56 ns; rlsf was 4.84/5.16/5.62/6.25 ns. These results are path-focused, host-specific, and keep rlsf's control memory accounted for within the same 71,680-byte budget.

Full raw five-mode process outputs are retained under `build/allocator-comparison/raw/repeat7-validated-20261213/`; summary JSON and charts are under `build/allocator-comparison/`. The published chart JSON keeps 2,000 representative samples per range while preserving aggregate statistics from all 14,000 samples; raw run files retain every sample. The isolated compiler output is under `/tmp/memoman-allocator-build-accurate/`.


### Allocation tail attribution

Run `make --no-print-directory allocation-tail-profile CPU=2` to emit three
JSONL records (choose a CPU available on your machine). The profiler uses the
first 128,000 measured requests from the mixed-alignment tail workload, with
the same seed, arena, live slots, and warm-up. It collects path labels on one
pass and times allocator calls on a second pass. Heap validation, operation
counts, and an arena-relative placement hash check replay consistency.
Each record cross-tabulates search tier, alignment and padding, split outcome,
and preceding free neighbor count. It reports calls equal to and above the
observed p99 separately because timer quantization creates ties.

In three pinned runs, requests above natural alignment were 25.1% of calls
and 68–78% of calls strictly above replay p99. Higher-tier searches were
52.3% of calls and 64–70% of calls above p99. Splits were 88.9% of all calls
and 98–99% above p99. A preceding free with two free neighbors was 1.2% of
calls and 1.0–1.4% above p99. These categories overlap. Replay ticks include
timer overhead and are for attribution within Memoman. Use the uninstrumented
stress suite for comparisons with rlsf.

The replay also reports p50 and p95 within each joint path group. Across
three pinned runs, among requests that split after a free with one free
neighbor, over-aligned p95 was one 39-tick timer step above natural p95
within both search tiers. Padded and unpadded over-aligned groups had the
same p95. Request sizes and exact heap states can still differ between groups.

For a controlled check, build `make extras/bin/memoman_path_edges` and run
`taskset -c 2 extras/bin/memoman_path_edges --alignment-matrix`. It measures
64 allocations per batch across independent heaps, rotates the four case
positions, and validates each result outside timing. Each allocation asks for
64 bytes and splits the only available block. Each tier uses identical pool
setup for both alignments. The two tiers use different source block sizes.

In three runs, same-tier p50 was 8.59 ns at 16-byte alignment and 8.75–8.91 ns
at 32 bytes. Higher-tier p50 was 10.94 ns and 11.41–11.56 ns, respectively.
This fixture reproduces a small alignment cost. The larger difference between
tiers includes a change in source block size. The replay and fixture together
point toward checking how 32-byte requests change block selection in a
fragmented heap.

Run both experiments with `make alignment-experiments CPU=2`. It saves the
three churn replays in `build/tlsf-path-bench/allocation-tail.jsonl` and the
three controlled fixture runs in `alignment-matrix.txt` in the same directory.
The profiler lives in `bench/churn_profile.c` and the fixture lives in
`extras/memoman_path_edges.c`.

For each request in the existing mixed churn trace, the profiler evaluates
both 16-byte and 32-byte candidate searches against the same heap state.
It checks the prediction for the actual request against the allocated block.
At 32 bytes, 12,887 of 128,000 requests selected a different, larger block
(10.1%), and 5,485 selected a higher tier (4.3% of all requests). Both
alignments found a candidate at every measured state. The three runs replay
the same trace, so the selection counts are identical by design. These are
comparisons of individual decisions. A workload running entirely at one
alignment could evolve a different heap layout.

### Aligned free-list head experiment

Run `make alignment-head-ab CPU=2 RUNS=8` for the paired comparison. Set
`BENCH_AB_EXTRA_MODES=tail` to include single-call tails. Results go to
`build/alignment-head-ab/`. The candidate checks the request's natural
size bin head for a fitting, already aligned block before doing the normal
padded search. The experiment is disabled in default builds.

In eight pairs, the candidate reduced the mean of range medians by 2.6%
at fixed 32-byte alignment (seven of eight pairs) and by 3.7% in mixed
alignment (eight of eight pairs). Allocation failure and final live-slot
alignment checks passed for both variants. These figures measure batched
free plus allocate cost.

Six separate pinned tail runs (four candidate first, two baseline first)
showed candidate allocation p99 at 195 ticks in every run. Baseline p99 was
156 ticks in five runs and 195 in one. The candidate had zero failures and
alignment mismatches in these runs. Keep the candidate disabled by default
because it did not improve the tail.

### Allocation split bookkeeping

`make fused-split-ab CPU=2 RUNS=6` compares the former split bookkeeping
with the default implementation and records alignment, mixed churn, and
tail results under `build/fused-split-ab/`. Both builds use the same block
selection. The allocation path now writes the used block and free remainder
headers directly. Realloc continues to use the general split helper.

In six alternating-order pairs, the fixed 32-byte free-plus-allocate score
improved by a median 2.4%, with all six pairs faster. Allocation p99 improved
from 195 to 156 ticks in two pairs and tied in four. The rlsf control's p99
matched the new implementation in all six pairs in this harness. The timer
step was 39 ticks. The 128,000-request replay produced identical allocation
placement hashes, and all seven internal edge fixtures passed.

### Higher-tier class boundary experiment

`make class-start-ab CPU=2 RUNS=6` compares the default allocator with a
build that skips the exact-class-start check when allocator alignment exceeds
the block header size. In that layout, rounded search sizes are alignment
multiples minus the header size. A higher-tier class boundary is an alignment
multiple. The candidate retains the original check for other layouts.

The replay matched the baseline allocation placement hash across 128,000
requests. In six alternating-order pairs, the candidate increased the fixed
32-byte score by a median 0.7% and was slower in all six pairs. Mixed churn
cost increased by a median 1.2%. Allocation p99 improved twice, regressed
twice, and tied twice at 39-tick timer resolution. The candidate remains
disabled by default. Raw results are in `build/class-start-ab/`.

### Equal arena budgets and free-list unlinking

Set `BENCH_EQUAL_TOTAL_BUDGET=1` when running `bench/run.sh` to charge
rlsf's 1,568 bytes of external control storage against the same 70 KiB
budget used by Memoman and Conte TLSF. Stress records identify this mode.
Existing results used the original pool-size convention. In the equal-budget
capacity run, Memoman led Conte in all six request bands and rlsf in five,
with a tie at 1,024–4,095 bytes. The raw record is
`build/unlink-validation/equal-budget-capacity.json`. The existing focused
rlsf comparison already accounts for the control storage.

`make unlink-head-ab CPU=2 RUNS=6` measures a candidate that skips size-class
mapping when unlinking a non-head free block. Both variants passed all seven
internal edge cases. In six alternating-order pairs, free p99 fell from
156 to 117 ticks three times and tied three times. Mixed pair cost improved
by a median 2.0%, while fixed 32-byte pair cost regressed by a median 0.7%
and was slower in five pairs. These trials used the original budget mode.
The candidate remains off by default. Results are in `build/unlink-head-ab/`.

The remaining footprint gap is substantial. The local linked init/alloc/free
probe measured 1,987 bytes on x86-64 and 1,703 bytes on wasm32 for Memoman,
against historical rlsf results of 1,346 and 1,153 bytes. A temporary native
build that outlined free-list removal saved 112 bytes. It needs an equivalent
timing run before adoption.

### Fused free and coalescing

`make fused-free-ab CPU=2 RUNS=6` compares the previous free path with the
default implementation. The new path unlinks free neighbors in the same
order, then writes the merged header and successor backlink once.

Six alternating-order pairs showed a median 1.8% reduction in fixed 32-byte
alloc/free cost and 1.0% in mixed churn. Median allocation p99 moved from
195 to 156 ticks and free p99 from 156 to 117 ticks. Each improved in three
pairs. The timer step was 39 ticks. Both builds produced the same placement
hash on 128,000 requests. All seven edge fixtures and the existing coalescing,
realloc, alignment, pools, and deterministic stress tests passed.

The linked probe fell from 1,987 to 1,891 bytes on x86-64 and from 1,703 to
1,639 bytes on wasm32. Outlining unlink alone saved 112 native bytes but
increased mixed churn cost by 3.6%, so it remains experimental.
Raw pairs are in `build/fused-free-ab/` and `build/outline-unlink-ab/`.
The paired runner fetches pinned dependencies, records compiler settings
and source hashes, and reports tail percentiles when requested.

### Linked footprint and first-pool initialization

`make footprint-compare` measures the linked init/allocate/free workload
under the existing performance build settings and with both compilers asked
to optimize for size with LTO. Output goes under `build/footprint-compare/`.
The C and Rust toolchains use different optimization passes and API shims.
The probe includes reachable adapter code.

`mm_create_with_pool` now registers its known adjacent first pool directly.
It shares the span check and registration helper with `mm_add_pool`.
The linked performance build dropped from 1,891 to 1,747 bytes on x86-64 and
from 1,639 to 1,557 on wasm32. Fresh rlsf probes measured 1,346 and 1,153
bytes. In the size builds, Memoman measured 1,306 and 1,462 bytes against
rlsf's 1,101 and 1,293. The existing pool, pool registry, alignment, realloc,
and deterministic stress tests passed after the initialization change.

`make size-build-ab` tests GCC `-Os -flto` against the current speed flags.
In six pairs it improved fixed 32-byte churn by a median 3.4%, with the same
median allocation and free p99. These compiler settings are optional.

`make shared-alloc-ab` tests a shared implementation of malloc and memalign.
It saved 176 native and 60 wasm bytes in a probe before the initialization
change. In six pairs it improved mixed churn by 5.2% and fixed 32-byte churn
by 4.5%, but slowed natural-alignment churn by 3.5%. It remains experimental.

`make lazy-bin-head-ab` compares the former eager bin-head load with the
default lookup, which loads only the head chosen by bitmap search or fallback.
Six paired runs showed 2.1% lower mixed churn cost, effectively flat fixed
32-byte churn and allocation p99, and improved free p99 in four pairs
(medians 156 to 117 ticks). The 128,000-call replay retained the same
placement hash. With both default changes, the performance-build footprint
is 1,715 native and 1,554 wasm bytes. With both compilers using size-oriented
LTO, it is 1,301 native and 1,459 wasm bytes, versus rlsf's 1,101 and 1,293.

### Dashboard snapshot

After refreshing the local experiment outputs, run
`python3 bench/export_experiments.py` to update the published snapshot.
The dashboard shows linked footprint, equal-budget capacity, paired
optimization results, alignment choices, tail attribution, and focused
fixtures. The Pages workflow publishes the snapshot alongside CI history.
