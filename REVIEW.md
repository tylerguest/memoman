# memoman review: path to a competitive, usable TLSF

The working plan for turning memoman into a TLSF people pick over rlsf, Conte's TLSF and o1heap.

How to use this file:

- **Status** says where we are. **Scorecard** defines "better" with measured targets (goals G1–G6).
- **Plan** is the order of work. Each step lists its items, the tests it needs and what it must hit.
- **Items** (#1–#40) are the detailed findings, in number order. Numbers are stable IDs used in commits;
  each item names the step that does it. Merged items point to the item that carries them.
- Every step follows the **Testing policy**. Measurements and history are in the appendices.
- `[x]` done, `[~]` partly done (the remainder is named), `[ ]` open. **Confirmed** means reproduced with a
  probe program.

## Status

- Branch `review-fixes`. Steps 0–6 and 6a are complete; step 7 is under way.
- No open memory-safety bugs: #1, #2 and #3 are fixed with regression tests.
- Gate: `make check` passes (391 checks, no expected failures): the default layout, four other configurations
  (`scripts/layouts.sh`) and native 32-bit x86 under ASan+UBSan (`m32`; needs gcc-multilib, which CI installs).
  Branch coverage of `memoman.c` by the default unit suite: 254/288 branches taken (88.2%, GCC 15).
  CI publishes the annotated coverage report.
  `make check-wasm` runs the unit tests and fuzzer in every configuration as 32-bit wasm32 (224 checks), in CI too.
  CI runs `make check` and the comparison on every push, and publishes the results dashboard
  (<https://tylerguest.github.io/memoman/>).
- The latest hosted comparison meets the small-arena footprint target. The consistent timing gaps versus
  rlsf are 32 B alignment and single-call allocation tails. See the live dashboard review below.

## Live dashboard review (2026-12-12)

Reviewed the published `review-fixes` run at `17b215b` and its two predecessors.
[Live dashboard](https://tylerguest.github.io/memoman/) ·
[Published run](https://github.com/tylerguest/memoman/actions/runs/49018396542)

| Signal | Latest published result | Roadmap decision |
| --- | --- | --- |
| Correctness | `make check` passed, all `multi_heap` scenarios passed, and the workloads reported zero integrity or validation errors. `17b215b` and `a663d97` have the same allocator source hash and no deterministic metric changes. | Keep the current gates. |
| Capacity and search | The 64 KiB `mcu_queue` uses 1,232 B of control memory and starts with 98.1% usable. It reports 17,049 failures in 1,004,516 attempts, with only one marked as having a large enough free block. | Split the current failure counts by cause before changing TLSF search policy. The current largest-block check groups capacity exhaustion and fragmentation together. |
| Same-run pair timings | Plain and mixed alignment are each about 4% faster than rlsf in the latest run. At 32 B alignment, memoman takes 71.2 vs 59.2 ticks and is 19–22% slower across the three runs. | Investigate the padded path first. Compare 16 and 32 classes per tier on the same arena and report the RAM cost along with timing. |
| Allocation tails | p99.9 is 144 vs 124 ticks in the latest run and 16–50% higher across the three runs. | Improve measurement before tuning. Measure known allocator paths with repeated pinned runs and timer overhead reported separately. |
| Linked code size | x86-64 CI reports 1,827 vs 1,346 B (1.36×), and wasm32 reports 1,710 vs 1,153 B (1.48×). The local GCC 15 x86-64 reference is 1,891 B. | Keep G3 open. wasm32 is 96 B over the target. Defer further shrinking until the path timings can catch regressions. |

Absolute CI timings vary with the runner even for the same allocator source. Use same-run ratios to
choose experiments and a quiet, pinned A/B run to judge proposed changes. The hosted timings and the
README reference charts are separate measurements.

### Pinned alignment comparison (2026-12-12)

Both memoman builds use the same source, a 70 KiB arena, and a maximum block setting of
`2^17`. Seven interleaved runs on CPU 2 of a Ryzen 7 3800X alternate build order. Pair timings
use batches of 64 with a harness baseline subtracted. Tails are measured on single calls.

| Metric | 16 classes per tier | 32 classes per tier |
| --- | ---: | ---: |
| Plain pair cost (ticks) | 81.7 | 74.1 |
| Mixed pair cost (ticks) | 98.0 | 89.8 |
| 32 B aligned pair cost (ticks) | 109.3 | 99.2 |
| 32 B cost relative to rlsf (median of same-run ratios) | 1.03× | 0.94× |
| Allocation p99.9 (ticks) | 234 | 234 |
| Control structure | 1,368 B | 2,384 B |
| Fill before first failure, 256–1023 B requests | 95.39% | 93.99% |
| Fill before first failure, 1024–4095 B requests | 94.90% | 94.90% |
| Linked init/alloc/free code, x86-64 / wasm32 | 1,891 / 1,710 B | 1,891 / 1,722 B |

Keep 16 classes for small arenas. The 32-class build beats the same-run rlsf control on 32 B
alignment in all seven pairs, but exceeds the 2 KiB control budget by 336 B and gives up
1.40 percentage points of fill for 256–1023 B requests. Both builds have the same observed
p99.9 median, and the individual tail ratios vary enough that this run cannot establish tail parity.
Use this result as a layout tradeoff and keep G1 open for the small layout.

Reproduce from the repository root on a checkout with no allocator changes:

```sh
RUNS=7 CPU=2 NEW_MEMOMAN_CFLAGS='-DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=5' bench/ab.sh
```

## Scorecard

Measured with `make bench-compare` (Ryzen 7 3800X, 70 KiB arena, TSC ticks; lower is better unless stated).
Each row comes from one bench mode: `docs/bench/stress_<mode>.json` and `codesize.json`. Code size includes the #41 control-buffer overlap guard. Timing rows retain the baseline measured before
#41, which only changes pool registration.

Each allocator runs in a configuration sized for the arena: rlsf as `Tlsf<u16, u16, 12, 16>` (its own
benchmark's), memoman with the matching layout (max block 2^17, 16 classes per tier). Until #10 the
comparison ran memoman's default layout (4 GiB blocks, 32 classes), which inflated its control structure and
cut its capacity; those numbers are in parentheses. The dashboard's "Against rlsf" sections chart every row
per CI run, timings as memoman/rlsf ratios from the same run.

Competitors' timings move up to ~10% between runs (rlsf's 8 B cost has read 94–106); memoman's stay within
~2%. Judge a timing target against the rlsf number from the same run, not this table.

| Metric | memoman now | rlsf | best other | Target | Goal |
| --- | ---: | ---: | ---: | ---: | --- |
| pair cost, plain malloc/free (`natural`: mean of range medians) | 81 (default 76) | 103 | dlmalloc ~37 | ≤ rlsf | keep |
| pair cost, mixed alignment (`mixed`) | 100 (default 95) | 121 | | ≤ rlsf | G1 |
| pair cost at 8 B alignment (`align`) | 82 (76) | 104 | dlmalloc 37 | ≤ 82 | keep |
| pair cost at 16 B alignment (`align`) | 82 (76) | 103 | o1heap 85 | ≤ 82 | G1 |
| pair cost at 32 B alignment (`align`) | 110 (102) | 102 | o1heap 83 | ≤ rlsf | G1 |
| arena filled before first failure, 256–4095 B requests (`capacity`; higher is better) | 94.9–95.4% (87.1–88.8%) | 94.0–94.9% | umm 98.5–98.9% | ≥ 94% | G2 |
| control structure, 64-bit | 1,368 B (6,288 B) | 1,568 B | o1heap/umm ~0 | ≤ 2 KiB | G2 |
| code linked for init/alloc/free (`codesize.json`) | 1,891 B (2,131 B at 5011f28) | 1,346 B | umm 860 B | ≤ 1.4× rlsf, no speed loss | G3 |
| the same on wasm32 (`codesize_wasm.json`) | 1,710 B (2,617 B at 5011f28) | 1,153 B | umm 1,202 B | ≤ 1.4× rlsf, no speed loss | G3 |
| single-call allocate p99.9 (`tail`) | 195 (195–234) | 156 | o1heap/glibc 117–156 | ≤ rlsf | G4 |

Already ahead: faster than Conte's TLSF in every size range, and faster than rlsf at natural alignment
(76 vs ~100 ticks per pair; allocate 65 vs 68, free 48 vs 50 in the split experiment). Single-call tails beat
umm_malloc and dlmalloc and tie Conte; rlsf and o1heap are better (G4). p99.99 is ~40 calls per run and swings
between builds (memoman 620–1,170), so the scorecard tracks p99.9.

### Goals

- [~] **G1. Aligned allocation is the biggest speed gap.** Step 5, via #34 and #35. Met in the default layout
  except 32 B ≤ 92; in the matched layout 32 B is ~8% behind rlsf (110 vs 102): 16 classes per tier put the
  padded search (`size + align − 16`) a class higher more often. Next lever for 32 B: step 7.
  History:
  memoman costs 76 ticks per pair at 8 B alignment, **126 at 16 B (+66%) and 132 at 32 B**; rlsf is flat
  (~100 at all three). With mixed alignment memoman's allocate is 94.5 vs rlsf 72.5 ticks and free 67.0 vs 56.1,
  because every `mm_memalign` splits off a gap block that a later free merges back.
  #34 makes 16 B the natural alignment (16 B requests become plain `mm_malloc`); #35 pads instead of
  splitting for 32 B and up.
  *Done when:* 16 B ≤ 82 ticks, 32 B ≤ rlsf in the same run, mixed-alignment medians ≤ rlsf in every range, and `doc_store`
  `memalign_cost.free_blocks_per_call` ≈ 0.
  After step 5: 8/16/32 B 76/75/102 (rlsf 104/103/102; 32 B read 101–105 over five runs, rlsf 101–103);
  mixed medians below rlsf in all ten ranges (75–110 vs 88–149); `free_blocks_per_call` 0.264 → −0.147.
  32 B ties rlsf rather than reaching step 5's 92: both now do one padded search.
- [x] **G2. Usable capacity is lost to the control structure.** Done in step 5 (#20 with #36), helped by #19.
  Arena filled before the first failure: memoman 83.6/86.6/87.1% (128–255 B / 256–1023 B / 1–4 KiB), rlsf
  85.7/94.0/94.9%, dlmalloc 91.1/95.4/94.9%. The 8,072 B control structure is **11.5% of the arena**; adding
  it back gives ~98.6%, so nearly the whole gap is the control structure. That is the bucket table sized for
  4 GiB blocks, plus `pools[32]` (~1.5 KB).
  After #19 (step 4): 6,544 B (9.1%), fill 85.5/88.8/87.1%; the rest is the bucket table (#20).
  *Done when:* a small-pool configuration (max block ≤ 64 KiB) has a control structure ≤ 2 KiB and fills
  ≥ 94% at 256–4095 B; the default configuration still passes everything.
  *Done:* max block 2^16 with 16 classes per tier: 1,232 B; the bench's 70 KiB arena needs 2^17: 1,368 B,
  fill 90.6/95.4/94.9% (rlsf 85.7/94.0/94.9%). `mcu_queue` builds with it: control 12.3% → 1.9%, usable
  87.5% → 96.9%.
- [ ] **G3. Code size.** Steps 4, 5 and 6a (#19, #35, #17).
  2,371 B vs rlsf 1,346 B. Largest pieces:
  - `mm_memalign` 458 B (#35 removes most of it);
  - the init path, 614 B (`mm_add_pool` 323 + `control_construct` 164 + `mm_create_with_pool` 127) vs
    rlsf's whole init at 297 B (#19 removes the registry and descriptor table);
  - `block_locate_free` 275 B.

  On wasm32 the gap is wider: 3,319 B vs rlsf 1,153 B (2.9x, against 1.75x on x86-64).
  After #19 (step 4): 2,179 B, wasm32 3,077 B; `mm_add_pool` 363 → 200 B.
  After #35 (step 5): 2,067 B, wasm32 2,728 B. After #6 (step 6): 2,131 B, wasm32 2,786 B (2,617 B in the
  matched layout). CI's GCC 13 measured #6 at +112 B against +64 B locally (GCC 15).
  Now, linked (x86-64): `block_locate_free` 347, `mm_free` 289, `mm_memalign` 259, init 511 (`mm_add_pool`
  220, `control_construct` 164, `mm_create_with_pool` 127) vs rlsf's 297, free-list `remove` 155 plus a second
  inlined copy in `block_locate_free`, `insert` 135, `block_prepare_used` 141, `mm_malloc` 115.
  *Done when:* within 1.4× rlsf on x86-64 `-O2` and wasm32 (≤ 1,884 / 1,614 B), never slower (step 6a's
  rule). Matching rlsf exactly means taking its trade-offs (step 6a research), so the target is the gap
  that is left once those are excluded. One memoman: no size-optimized variant or second code path.
  Step 6a: 1,891 / 1,689 B (1.40× / 1.46×), faster than before. x86-64 is at the line; wasm32 is 75 B over,
  and what is left there is hot-path code whose smaller forms cost x86-64 speed.
  Plan: step 6a, before the debug mode (which hooks the same functions).
  Where the gap is (step 6a measurements, matched layout, after its first change: 2,035 / 2,540 B): allocation
  945 B (`mm_malloc`, `mm_memalign`, the adapter's branch between them, search, setup) vs rlsf's one
  `allocate` 510 B; free ~520 vs 473 B; init ~355 vs 297 B. Removing a feature saves (x86 / wasm32): argument
  checks 176 / 87, the #6 fallback 112 / 77, `mm_free`'s tag check 32 / 15, `mm_add_pool`'s overlap check
  16 / 54. Tried and slower: NULL-ended free lists −112 / −247 B but +3.7% plain cost; one allocation path
  −272 / −413 B (adapter calling only `mm_memalign`) but +6%; a branch-free size mapping +25%.
- [ ] **G4. Worst case is our pitch but not yet shown.** Step 7 (#22).
  `tail` mode, allocate p50/p99/p99.9: memoman 117/195/234, rlsf 78/156/156, o1heap 78/117/156, Conte
  117–156/234/273, dlmalloc 117/273/351. Our slow calls were the memalign gap split; after step 5,
  117/195/195–234 (it moves between runs).
  Zen 2's TSC advances in steps of 39 ticks (~10 ns), so single calls are coarse, and random churn doesn't hit
  worst-case paths.
  *Done when:* adversarial workloads force each allocator's longest path, an analytical per-operation bound
  is documented, and the README shows worst cases next to the averages.
- [x] **G5. The comparison shows average speed only.** Done in step 2.
  TLSF is chosen for bounded time and low fragmentation, and the charts showed neither.
  *Done:* `bench/stress.c` has permanent modes and charts for per-alignment cost (8/16/32 B), capacity
  (fill before first failure per size range) and per-call tails (p99/p99.9/p99.99). The deterministic bench
  metrics (code bytes, control bytes, fill %) go on the dashboard ("Against the competition") and into the
  CI metric diff.
- [ ] **G6. Raw speed vs dlmalloc** (research). Optional in step 8.
  dlmalloc allocates in 28 ticks vs our 65 on plain malloc; its exact-size small bins usually avoid a split.
  This isn't a TLSF goal on its own (dlmalloc's tails are 2x ours). Try two experiments: rlsf's branchless
  mapping (no small-block linear region), and skipping the split when the remainder would land in the same
  bucket. Keep only measured wins.

## Plan

Ordered by dependency: safety net first, then measurement, then fixes, with API breaks batched into one step.
Every step follows the Testing policy and ends with `make check` green, the examples rerun, and the
scorecard updated.

- [x] **Step 0. Baseline example programs.** `examples/multi_heap.c`, `frame_loop.c`, `mcu_queue.c`,
  `doc_store.c`; `scripts/run_examples.sh` writes `results/<commit>.jsonl`. The CI dashboard publishes them on
  every push. Results: Appendix A.
- [x] **Step 1. Safety net.** Done:
  - #16 shared internal header, #31 Makefile dependencies;
  - #32 test hygiene (all but the parts moved to steps 3 and 4);
  - #18 fuzzer in `tests/fuzz/`;
  - #11 `make check` gate, including ThreadSanitizer, with CI running it;
  - new dashboard metrics: 16 B alignment share, footprint, `malloc`/`memalign` fragmentation cost;
  - CI flags any change in the deterministic metrics.

  Added after step 3, the 32-bit gate:
  - `make check-wasm`: the unit tests (`-O0`, `-O2`) and the fuzzer as wasm32 under wasmtime, also in CI.
    wasm32 is ILP32, so this is memoman's first run with a 4-byte `size_t` and alignment. wasi-sdk and
    wasmtime are fetched pinned and checksummed (`scripts/wasm_tools.sh`).
  - The allocator passed unchanged. Fixed on the way: two never-called helpers clang flagged (#17), and two
    tests with 64-bit sizes baked in (`test_pools`, `test_derived_constraints`).
  - `bench-compare` measures code size on wasm32 too, as rlsf's README does (`size_wasm.svg`). The probe
    stubs `printf`: Conte's TLSF calls it on errors, which with a static libc adds ~14 KB of stdio.

  Found on the way: `test_pool_handles` leaked six stack allocators whose dangling registry entries hung
  `mm_validate` on other heaps (#3).
- [x] **Step 2. Comparison modes and README (G5, #40).**
  - `bench/stress.c` modes `align`, `capacity` and `tail`, with charts in `docs/bench/` and the README;
  - `bench_metrics.json` (code bytes, control bytes, fill %) published to the dashboard: the `examples` CI job
    now waits for `bench-compare` and appends it to its results;
  - README "How It Works" (bitmap diagram) and "Drawbacks" (#40).

  Checked: `capacity` reproduces the scratch experiment exactly, and `align` within noise. The scratch `tail`
  (p99.99 351) was one short run; over 2M calls p99.99 reads 620–1,170 depending on the build, which is why the
  scorecard moved to p99.9. CI requires all seven allocators in every mode.
- [x] **Step 3. Quick memory-safety fixes.**
  - #1: `mm_add_pool` rejects a pool whose main block exceeds `mm_block_size_max()`
    (`test_regress_pool_size` segfaulted before the fix).
  - #2: `mm_memalign` bounds `bytes` and `align` below `BLOCK_SIZE_MAX` before any arithmetic, so nothing can
    overflow; its three overflow guards became dead and were removed. `mm_malloc` and `mm_realloc` use the same
    bound-first order (`test_regress_memalign_overflow` failed before the fix).
  - `test_guards_edge`: every argument guard of the public entry points at its edges, plus `mm_memalign` from
    every start offset for 16 B–4 KiB.
  - `test_validate_corruption`: 35 injected corruptions; each must be rejected, and the restored heap must
    validate.

  Branch coverage 74% → 85% taken. The rest is code later steps replace: the registry (step 4), `mm_validate`
  checks shadowed by earlier ones (drop them in the #13 rewrite; the corruption test keeps it honest),
  `mm_validate_pool`'s descriptor checks and `mm_remove_pool`'s walks (#19, #7), and two dead checks after
  `mm_memalign`'s gap adjustment (#35, step 5).
- [x] **Step 4. Pool design and API-break batch.** The pool design:
  - per-allocator pool list in a 2-word header at the start of each pool; the global registry and the 32-entry
    table are gone (#3, #19). `mm_destroy` is a no-op. The control structure shrinks 1,528 B, and `mm_add_pool`
    363 → 200 B;
  - `mm_reset` drops every allocation in O(pools) and returns `void` (#14);
  - `mm_remove_pool` returns 1/0; a pool is removable when it is one free block, an O(1) check (#7);
  - `mm_validate` walks the pool list and compares free blocks by count and an address hash instead of
    per-bucket tables: stack 12,960 → 64 B (#13);
  - `test_regress_pool_registry` (both probes failed before: overwritten dropped arena, hang); 40 pools in
    `test_guards_edge`; the fuzzer checks `mm_remove_pool`'s result and resets mid-run; `multi_heap` all-ok and
    the TSan XFAIL removed.

  Each pool costs 16 B more (its header): `mm_pool_overhead()` is 32 B on 64-bit, and the examples' layouts shift
  slightly.

  Then the API batch:
  - typed handles `mm_t` / `mm_pool_t` replace `tlsf_t` / `pool_t` (#9);
  - dead code gone: `mm_init_in_place`, the `TLSF_*` aliases, the unused `ctrl` parameters, the unrolled
    realloc copy (realloc medians unchanged), the `DEBUG_OUTPUT` default walker; object code 6,433 → 5,505 B
    (#17);
  - `memoman.h` states each function's results, failure cases and complexity (#28); the README links to it
    instead of copying the prototypes;
  - `MEMOMAN_VERSION*` macros, 0.1.0, and `CHANGELOG.md` with the breaking changes (#27);
  - tests call the real API on an explicit `test_heap`; the one-argument shims are gone (#32). The test
    internals header folded into `memoman.c`, which the tests now compile directly (#16).

  *Tests:* first port the confirmed probes (registry use-after-free, re-create hang) as failing regression
  tests. Then: more than 32 pools; independent instances on separate threads; arenas dropped or re-created
  without `mm_destroy`; reset with live allocations; `mm_validate` stack usage under a limit;
  `mm_remove_pool` failure reporting.
  *Must hit:*
  - `multi_heap` all-ok (drop_arena, recreate, 2/4/8 threads);
  - the `tsan:multi_heap` XFAIL removed from `scripts/check.sh`;
  - `footprint.stack_mm_validate` well below 12,960 B;
  - control structure −1.5 KB (pool table gone);
  - init path shrinks toward G3.
- [x] **Step 5. Layout and alignment (G1, G2).** Done: everything below except 32 B ≤ 92 ticks (it ties rlsf).
  - 16 B natural alignment via block granularity (#5, #34);
  - padded aligned allocation (#35); prototyped behind an option, then made the only `mm_memalign`;
  - configurable control structure (#20, #36);
  - max block size (#12, #15);
  - pool size rounding (#4).

  *Tests:* the full suite under every configuration (alignment 8/16, SL 16/32, small-pool); alignment of
  every returned pointer; the reported max size equals the largest that succeeds (#15); odd-sized buffers are
  accepted.
  *Must hit:*
  - G1 (16/32 B cost ≤ 82/92 ticks, mixed medians ≤ rlsf);
  - G2 (small-pool control ≤ 2 KiB, fill ≥ 94%);
  - `malloc_align16_pct` 100;
  - `mcu_queue` control share well below 12.3%.

  This is the step where memoman should overtake rlsf.

  Result: `MEMOMAN_ALIGN`, `MEMOMAN_SL_LOG2` and `MEMOMAN_MAX_BLOCK_LOG2` in `memoman.c`; `make check` and
  `make check-wasm` run the suite and fuzzer under word alignment, 16 classes/tier and a 64 KiB max block
  (`scripts/layouts.sh`). The small layout skips 15 tests that need 64 KiB pools or requests (#37 would lift
  that); the test heap is built from several pools when the max block is small. `malloc_align16_pct` 100 in
  `frame_loop` and `doc_store`. Padding costs memory: `doc_store` peak +1.4%. Numbers: G1, G2, scorecard.
- [x] **Step 6a. Code size toward rlsf's level without losing speed (G3).** Done: 2,131 → 1,891 B
  (x86-64), 2,617 → 1,689 B (wasm32), every timing equal or faster; see *Progress* and the research below.
  *Rule:* a change stays only if it shrinks code and plain, mixed, 8/16/32 B and the allocate tails stay
  within 1% of the step's baseline: medians of 5 interleaved runs, with rlsf linked into the same binary as a
  control. Then `make check` and `make check-wasm`.
  0. Tools: a code-size script (x86-64 and wasm32 totals as `bench/run.sh` measures them, plus bytes per
     function) and a speed A/B script (two `memoman.c` builds against rlsf).
  1. Changes that should cost no speed:
     a. a cheaper `control_construct` (one flat loop; `mm_create` stops zeroing twice): −96 / −77 B;
     b. merged argument checks, same contract (`bytes - 1 >= ALLOC_SIZE_MAX` rejects 0 and oversize): ≤ −176 / −87;
     c. a more compact #6 fallback, same behaviour: ≤ −112 / −77;
     d. wasm32: clang inlines the class search into `mm_memalign` (600 B); tune inlining per target.
  2. Make the two slower ideas free:
     e. NULL-ended free lists with back links (no init loop, removal without the size class): GCC computes
        the class twice in `insert_free_block` and adds vector moves; −112 / −247 B if it reaches parity;
     f. one allocation path, `mm_malloc` handing off to `mm_memalign` and the adapter calling only it: part of
        the 6% is the checks (1b), the rest the padding arithmetic at 16 B; −272 / −413 B if free.
  3. Features rlsf lacks, decided with numbers only if 1–2 fall short: several pools and their overlap check,
     the tag word, the #6 fallback.

  *Expected:* step 1 to ~1,650–1,750 B on x86-64; with 2e and 2f free, ~1,350–1,450 (x86-64) and
  ~1,500–1,700 (wasm32). If 2e or 2f can't be made free, the speed/bytes choice is the user's.

  *Progress* (`bench/ab.sh` against HEAD 5011f28, 7 runs): **2,131 → 1,891 B x86-64, 2,617 → 2,485 B
  wasm32, and faster: plain 81.3 → 78.4, mixed 99.7 → 95.7, 32 B 108.9 → 104.4 ticks, p99 195 → 156.**
  - 0 done: `bench/ab.sh` (sizes, bytes per function, speed medians; `BASE_ADAPTER` for adapter changes).
  - 1a done: −96 / −77 B.
  - 1b done: one comparison per bound (`bytes - 1 >= ALLOC_SIZE_MAX`, `align - 1 >= BLOCK_SIZE_MAX - 1`), and
    the padded search's bound moved from `block_locate_free` into `mm_memalign`: −80 / −1 B, plain −1.5%.
  - 1c partly: `block_locate_free` pops the list head it found instead of a general removal, and
    `remove_free_block_direct` folded into `remove_free_block`: −0 / −24 B, slightly faster. Joining the
    fallback into the main path grew x86-64 by 48 B (GCC's layout); dropped.
  - New, the bench adapter: it chose between `mm_malloc` and `mm_memalign` by calling `mm_align_size()`, a
    call it could not inline. It now calls `mm_memalign` only, as rlsf's adapter calls its one `allocate`
    (`mm_memalign` hands alignments ≤ 16 B to `mm_malloc`): −64 / −30 B and 2–4% faster.
  - 2f as planned (`mm_malloc` forwarding to `mm_memalign`): −16 B out of line but +4% on every mode, even
    32 B whose path is unchanged; inlined, +48 B. Dropped.
  - 2e on the current code: −64 / −223 B but +4–7%. The layout of the control structure is not the cause
    (padding it back changes nothing); plain branches instead of the scratch writes are worse (+8–10%), so
    the neighbour test is unpredictable and the sentinel's branch-free writes matter. `perf`: same IPC and
    branch misses, ~6% more instructions, most in `insert_free_block` (38 → 47 per call: the head slot's
    address and the `next ? next : &scratch` select are inherent to NULL ends). Indexing the head linearly:
    −80 / −239 B, still +5%.
  - Sentinel lists with heads stored XOR `&block_null` (all-zero memory is empty, no init loop): −96 / −108 B,
    +2–4% in `ab.sh`. The profiler can't resolve that: memoman is a small share of a stress run, and sampling
    varies ±5% per function (rlsf's own swings 7% between identical builds).
  - 1d done, as rlsf does (`inline(never)` on wasm32): clang inlined the free-list insert and removal into
    every caller (`mm_free` 700 B). `MM_WASM_NOINLINE` on both, and no unrolling of the once-per-create head
    loop: wasm32 2,485 → 1,841 B; x86-64 byte-identical. The split (`block_prepare_used`) too: → 1,701 B (out
    of line on x86-64 as well it costs 16 B and ~1%, so wasm32 only). Out-of-line size mapping: worse.
  - `mm_add_pool`'s two size bounds as one comparison: wasm32 −12 B (x86-64 unchanged: its functions are
    padded to 16 B, so savings under that often vanish).
  - Found: memoman was slow at `-Os` (122 ticks, slower than rlsf) because GCC calls the 13-byte helpers
    (`block_next`, `block_mark_as_used`, `mapping_insert` ...) there. `MM_INLINE` (always_inline): `-Os`
    1,761 → 1,500 B and 122 → 79 ticks, the speed of `-O2`; `-O2` unchanged.

  *Research: why rlsf is smaller* (its `src/tlsf.rs`, 0.2.3). Same settings on both sides, x86-64 / wasm32
  bytes and plain ticks:

  | | `-O2` / `opt-level=3` | `-Os` / `opt-level="s"` |
  |---|---|---|
  | memoman | 1,891 / 1,841, 77 | 1,500 / 1,727, 79 |
  | rlsf | 1,346 / 1,153, 101 | 1,015 / 1,122, 112 |

  The ~45% gap holds at both levels, so it is design, not flags. rlsf's choices and their price:
  1. every block keeps its size and prev-phys pointer (16 B): no PREV_FREE upkeep in the next block; costs
     8 B per allocation (capacity, `doc_store`);
  2. 32 B granularity and one branch-free size mapping (`map_floor`/`map_ceil`), always rounding the search
     up: no linear small region, no fallback. Measured here: a branch-free mapping is +25%;
  3. NULL-ended lists with branches, zero init: measured +5–7% here (2e);
  4. one `allocate(size, align)` with search, split and insert inlined once, and `deallocate(ptr, align)`
     told the alignment (no tag test): fused here, `-Os` neutral (−69 / −123 B), `-O2` +6% (GCC saves six
     registers on entry of the larger function);
  5. no argument checks, no pool list or overlap check;
  6. `inline(never)` on wasm32 (done, 1d).
  Copying 1–3 and 5 would trade away what memoman leads on (speed, memory per block, a checked API). 4 costs
  6% at `-O2`; a variant only for `-Os` builds was declined: one memoman, one build.
- [x] **Step 6. Correctness, API contract and CI.**
  - reject pools overlapping the allocator's control buffer (#41) and test adjacent ranges;
  - clarify moving `mm_realloc` complexity and match the dashboard's code-size target to G3;
  - CI reports branch coverage (#11), runs the short soak, and includes the native 32-bit build.
  - already shipped on this branch: library target (#10) and exact-fit fallback (#6).
- [ ] **Step 7. Worst-case paths and fragmentation (G4).**
  - `make wcet` exercises and checks higher-tier search, same-bin fallback, padded alignment, and
    two-neighbor coalescing. The README gives operation bounds separately from measured latency (#22).
  - `mcu_queue` now reports the seed, operation count and separate failure counts (#30). The default
    local run recorded 10,919 capacity failures, 6,129 fragmentation failures, and one search miss
    in 1,004,516 packet allocation attempts. The adjusted size and physical heap walk are evaluated
    outside the timed call. The dashboard can chart the split for new runs.
  - The pinned 16 vs 32 class A/B met the 32 B speed target with 32 classes but exceeded the
    small-arena control budget. Keep 16 classes for the small layout.
  - Matched batched cases now time allocation and free separately on the 16-class layout (G1).
    On the 70 KiB arena, both 256 B requests split identical holes and their frees coalesce with
    the remainder. Across three pinned runs, batched allocation p50 was 9 ns natural and 10 ns
    padded. Natural free was 8 ns and padded free was 8–12 ns. This isolates the padding path on
    fixed heap shapes. Churn can also change which blocks the two searches find.
  - **Next:** compare natural and padded paths over the same churn workload. Count the chosen
    bin, splits, padding, and coalesces outside timing runs to see whether differences in heap
    shape explain the 32 B gap before changing the allocator.
  - Extend path-based timing to the comparison allocators before closing G4. Use the results to decide
    whether a wasm32 code-size pass can proceed without a timing regression.
- [ ] **Step 8. Optional diagnostics, integration and performance work.**
  - debug mode and sanitizer/Valgrind hooks (#7, #24, #29), stats and lock hooks (#8, #25), and
    header annotations and a libFuzzer entry point (#18), prioritized by integration needs;
  - Cortex-M tests and linked ARM code size when a target is selected (#23);
  - raw speed experiments (G6), oversized pool splitting (#37), in-place growth (#38), and
    allocator wrappers (#39) when a workload justifies them.

## Items

### Memory safety

- [x] **1. Pools ≥ 4 GiB corrupt the control structure.** Fixed in step 3 (`test_regress_pool_size`). Confirmed: segfault.
  `mm_add_pool` never checks the pool against `BLOCK_SIZE_MAX` (4 GiB on 64-bit). A 5 GiB pool maps to
  `fl == FL_INDEX_COUNT`, so `insert_free_block` writes past `blocks[][]` / `sl_bitmap[]`.
  Fix: reject pools whose main block exceeds `mm_block_size_max()`. Splitting them instead is #37 (later).
- [x] **2. `mm_memalign` accepts sizes near `SIZE_MAX`.** Fixed in step 3 (`test_regress_memalign_overflow`).
  Confirmed: returns non-NULL, then the heap fails `mm_validate`.
  `mm_memalign` rounds `bytes` up without an overflow guard. `SIZE_MAX` wraps to 0, a 0-byte block is carved
  out of the heap, and the size-0 block looks like an epilogue. `mm_malloc` has the guard; memalign doesn't.
- [x] **3. Global pool registry (`g_pool_list`).** Fixed in step 4 by #19 (`test_regress_pool_registry`).
  Every pool from every allocator is linked into one process-wide list, only so `mm_validate_pool` /
  `mm_walk_pool` can find a pool by address. Consequences:
  - Dropping an arena without `mm_destroy` leaves dangling nodes. That's normal for TLSF (stack buffers,
    freed heap memory). The next `mm_add_pool` anywhere writes into freed memory (confirmed: ASan
    heap-use-after-free).
  - Re-creating an allocator on the same arena without `mm_destroy` creates a self-loop, and lookups of
    unknown pools then spin forever (confirmed: `mm_validate_pool` hang). A leaked allocator also hangs
    `mm_validate` on unrelated heaps (found in `test_pool_handles`, step 1).
  - Independent per-thread instances race on the shared list (confirmed: ThreadSanitizer reports
    `pool_registry_add` on every run; the `tsan:multi_heap` XFAIL in `make check`).

- [x] **41. A pool can overlap its allocator's control buffer.** Step 6. The existing pool-list
  check only covers registered pools. Reject control-buffer overlap before writing pool metadata.
  The regression in `test_pools` covers both ends of the control buffer and accepts adjacent pools. The
  guard leaves x86-64 linked code size at 1,891 B and adds 21 B on wasm32 (1,689 → 1,710 B).

### Correctness and usability

- [x] **4. Pool sizes are not rounded down.** Fixed in step 5: any size, end rounded down; start word-aligned.
  `mm_create_with_pool(arena, 1000003)` fails instead of aligning the size down. `mm_pool_overhead()` claims
  alignment slack that is never used.
- [x] **5. `malloc` alignment is only 8 bytes on 64-bit.** Fixed in step 5 (#34): 16 B. Confirmed: about
  50% of results are not 16-aligned (`malloc_align16_pct`: frame_loop 50.1%, doc_store 46.2%).
  That's unsafe as a malloc replacement for SSE types and `long double` (`max_align_t` = 16). Default to
  16 on 64-bit, with 8 as a configuration option (#20).
- [x] **6. Good-fit rounding fails requests that would fit.** Fixed in step 6: when good fit finds nothing,
  `block_locate_free` takes the head of the request's own class if it fits. The search now maps the size once
  (`mapping_insert`, then one class up unless the size is its class's smallest); `mapping_search` is gone.
  Code +64 B (wasm32 +58 B), speed unchanged; `mcu_queue` failures with a big-enough block 214 → 1, usable
  96.9% → 98.1%. `test_regress_exact_fit` (every block size to 8 KiB, 5168 among them) failed before. Confirmed:
  With one 5168-byte free block, `malloc(5168)` fails and `malloc(5048)` succeeds. This is a standard TLSF
  trait. Optional O(1) fix: on search failure, check the head of the exact `mapping_insert` bucket.
  *Measured:* at pool saturation only ~0.6% of failed requests had a big-enough block (3,625 of 636,587
  uniform; 329 of 46,563 mixed; 0 for power-of-two sizes); in `mcu_queue` it's 59 of 26,566. Low priority.
- [~] **7. Silent failures and no debug mode.** Return value done in step 4; debug mode is optional in step 8 (with #24).
  ~~`mm_remove_pool` returns `void`, so a refused removal is invisible.~~ It returns 1/0. Add an opt-in debug build with O(1)
  checks: double free ("block already free" in `mm_free`), and realloc/free of a block that isn't in use.
- [ ] **8. API gaps.** Step 8, with #25.
  `mm_calloc`; `posix_memalign` / `aligned_alloc`-style wrappers; stats (free bytes, and the largest free
  block, which is O(1) from the bitmaps); optional lock hooks for shared instances.
- [x] **9. Symbol hygiene.** Done in step 4: typed `mm_t` / `mm_pool_t`; the test hooks are gone.
  ~~`mm_get_mapping_indices` / `mm_get_mapping_search_indices` are exported for tests but not declared in the
  public header.~~ Deleted in step 4: the tests call the static functions. `tlsf_t` / `pool_t` clash with any other TLSF header in the same project; the comparison
  harness had to isolate memoman from Conte's TLSF for exactly this reason.
- [x] **12. Max block size is a fixed 4 GiB** (`FL_INDEX_MAX = 32`). Fixed in step 5: `MEMOMAN_MAX_BLOCK_LOG2`.
- [x] **13. `mm_validate` needs ~13 KB of stack.** Fixed in step 4: 64 B, free blocks matched by count and
  address hash. Confirmed: `-fstack-usage` reports 12,960 bytes,
  tracked as `footprint.stack_mm_validate`.
  The two per-bucket count tables (`phys_counts`, `list_counts`: 25×32 `size_t` each) live on the stack. That
  overflows typical RTOS task stacks (2–8 KB), which is exactly the target audience, and `mm_reset` calls it
  twice. Fix: walk the pools through #19's list and compare per bucket without full tables, or use narrower
  counters.
- [x] **14. `mm_reset` doesn't reset.** Fixed in step 4: it drops every allocation, O(pools). Merged with #21.
  It refuses to run if any allocation is live, so it only works when the heap is already empty. With
  immediate coalescing each pool is then already one free block, so it's effectively a leak check that costs
  two O(n) validations. A whole-heap reset only helps a heap that holds nothing persistent (`frame_loop` mixes
  persistent and per-frame data, and a per-frame heap is better served by a bump allocator). Low priority:
  a real O(pools) reset if it falls out of #19 for free, otherwise rename it to `mm_is_empty`.
- [x] **15. `mm_block_size_max()` overstates the largest allocation.** Fixed in step 5; `test_regress_pool_size`
  checks that max succeeds on a max-size pool and max + 1 fails. Confirmed:
  it reported 4,294,967,288, but the largest `mm_malloc` that succeeds (4 GiB pool, binary search) is
  4,227,858,432 (2^32 − 2^26), because good-fit rounding pushes anything above that past the last tier.
  Report the real limit.
- [x] **28. Behaviour and complexity contract is undocumented.** Done in step 4, in `memoman.h`.
  - O(1): `mm_malloc`, `mm_free`, `mm_memalign`.
  - Not O(1): `mm_realloc` when it moves (O(n) copy), `mm_add_pool`, `mm_remove_pool` and `mm_reset`
    (O(pools) since step 4), `mm_validate` (O(blocks)).
  - Edge cases: `mm_malloc(0)` returns NULL; `mm_realloc(p, 0)` frees and returns NULL; a moving
    `mm_realloc` of an `mm_memalign` block returns default alignment only.

  Document per function in the header: return values, failure cases, complexity. G4's WCET claims depend on it.

### Code quality and testing

- [x] **16. Test header duplicated the internal layout.** Done: the definitions live only in `memoman.c`, and
  the tests compile it into their own translation unit (`tests/test_framework.h`). Step 1 had shared a
  `src/memoman_internal.h`; step 4 folded it back.
- [x] **17. Dead and redundant code.** Done in step 4; fed G3.
  Deleted: `mm_block_header_sane` and `mm_block_ptr_in_pool` (never called), the registry helpers and
  `block_next_safe` (#19), the unused `ctrl` parameters, `copy_realloc_payload`'s hand-unrolled memcpys,
  `mm_init_in_place` (an alias of `mm_create_with_pool`), the `TLSF_SLI*` / `TLSF_FLI*` alias macros and
  `_GNU_SOURCE`.
- [~] **18. Fuzzing, coverage and compiler annotations.** Done in step 1: `tests/fuzz/fuzz_ops.c` (random
  ops, payload patterns, `mm_validate` every 64 ops, seed replay), run under ASan+UBSan and at `-O2` by
  `make check`.
  Remaining (step 8):
  - a libFuzzer/AFL entry point;
  - `__attribute__((malloc, alloc_size, alloc_align, warn_unused_result))` behind a portability macro, plus
    an export/visibility macro.
- [x] **31. Makefile didn't track headers or flags.** Done: `src/*.h` dependencies, `-MMD` for test headers,
  and a `tests/bin/.cflags` stamp, so header or flag changes rebuild.
- [~] **32. Test suite hygiene.** Done:
  - step 1: removed the fake `test_pure_allocation` test and the dead magic-number tests;
  - step 1: `RUN_TEST` validates the shared heap after every test, and own-instance tests validate their heaps;
  - step 1: suites that run 0 tests fail, and the framework self-tests are in `tests/selftest/`;
  - step 3: branch coverage 73% → 85% taken (`test_guards_edge`, `test_validate_corruption`; see step 3).

  - step 4: the one-argument API shims are gone; tests call the real API on an explicit `test_heap`.

  CI tracks branch coverage with `make coverage` (#11).

### Packaging

- [x] **10. Library build.** Done in step 6: `make lib` / `make install` (`PREFIX`, `DESTDIR`, `LIB_CFLAGS`
  for layout options) with a pkg-config file; MSVC intrinsics and portable C bit scans (`MEMOMAN_NO_BUILTINS`,
  run as a configuration in both gates). `make check` installs, builds a program with pkg-config, builds the
  library with clang `-Werror` (it failed before: `fls_u32` unused on 64-bit) and compiles memoman.c in MSVC
  mode with clang-cl. No CMake: one source file is simpler to add to a CMake build than a package. Was:
  There's no `libmemoman.a` target (though `.gitignore` expects one), no install, and no CMake or
  pkg-config. `__builtin_clz*` blocks MSVC builds.
- [x] **11. CI.** 32-bit build done in step 6 (`m32` in `make check`, plus wasm32). Done in step 1:
  - `make check` (unit tests at `-O0`/`-O2`/`-O3 -flto`, ASan+UBSan, TSan, fuzz, framework self-tests,
    examples) locally and in GitHub Actions on every push;
  - the results dashboard, which flags deterministic-metric changes;
  - the `bench-compare` job (all seven allocators must build and run).

  - `make check-wasm` (32-bit wasm32) job.

  A 10-second soak now runs in `make check` and writes `build/check/soak.log`.
  CI runs `make coverage` and uploads the allocator branch report without a minimum coverage threshold.
- [x] **27. License and version.** MIT (`LICENSE`), SPDX lines, README section; step 4 added
  `MEMOMAN_VERSION*` (0.1.0) and `CHANGELOG.md`.

### Architecture and direction

The core algorithm stays: TLSF 3.1 block layout (8-byte header, prev-phys link in the previous free block),
two-level bitmaps, immediate coalescing and good-fit rounding are proven and implemented correctly. What
changes structurally: pool tracking (#19), layout configuration (#20, #36), alignment (#5, #34, #35).

- [x] **19. Per-allocator pool list.** Done in step 4; fixed #3.
  No global state and no fixed pool table. Each pool carries a small header in its own memory with an
  intrusive link to the allocator's next pool, so the allocator can enumerate its pools without a cap.
  - `mm_destroy` becomes a true no-op. Dropping or re-creating an arena can no longer corrupt anything, and
    independent instances become thread-safe.
  - Removes the 32-pool cap and ~1.5 KB of control structure (G2), plus most of the init-path code (G3).
  - `mm_validate(alloc)` walks every pool through the list, which also removes the big count tables (#13).
  - It's the list, not Conte-style self-describing pools, because `mm_validate(alloc)` and
    `mm_get_pool_for_ptr` need to enumerate the allocator's pools.
- [x] **20. Compile-time layout configuration.** Done in step 5 (word or 16 B alignment, 16/32 classes,
  max block); every layout runs in both gates.
  Alignment, second-level classes per tier and the maximum block size are hard-coded. The control structure
  is 8,072 B on 64-bit and 3,956 B on Cortex-M, where code is only ~3.8 KB, so it dominates the footprint.
  Expose:
  - alignment: 8 or 16, with 16 the default on 64-bit (#5);
  - `SL_INDEX_COUNT_LOG2`: 4 or 5, i.e. 16 or 32 classes per tier;
  - maximum pool/block size, which derives `FL_INDEX_MAX`, shrinks the bucket table and fixes #12.

  A 64 KiB max pool needs ~10 first-level classes instead of 25.
- **21.** Merged into #14.
- [ ] **22. Measured, documented WCET bounds.** Step 7; goal G4.
  The memoman harness checks the intended path before timing and validates the heap afterward. The README
  gives source-level bounds. Remaining: comparable path-based measurements for the other allocators.
  Measurement notes:
  - `clock_gettime` costs ~20 ns, so it measures the timer rather than the allocator.
  - Zen 2's TSC has a 39-tick step, so time batches, or count cycles with `perf` where permitted.
  - For CI, instruction counts (`valgrind --tool=cachegrind`) give a stable per-op signal on noisy runners.
- [~] **23. Small configurable footprint, verified on 32-bit and a Cortex-M class target.** Step 8.
  32-bit runs on wasm32 (`make check-wasm`). It compiles cleanly for Cortex-M4 and M0 (no libgcc
  calls for clz/ctz). Remaining: the tests under QEMU on Cortex-M, `arm-none-eabi` code size in the
  comparison, and a cycle-timed run on hardware (rlsf's published numbers are from an STM32F401).
- [ ] **24. Opt-in debug mode.** Step 8, carried by #7, with #29.
- [ ] **25. Statistics and lock hooks for ISR/RTOS integration.** Step 8, carried by #8.
- [x] **26. External comparison.** Done as `bench/` (#33): Conte TLSF, rlsf, o1heap, umm_malloc, dlmalloc
  (mspace) and glibc malloc, downloaded at build time from pinned, checksummed versions. The remaining
  modes are G5; Cortex-M is #23.
- [ ] **29. Sanitizer and Valgrind integration.** Step 8, part of the debug mode.
  User pools are one big buffer, so ASan and Valgrind can't see heap overflows or use-after-free in the
  caller's code. With debug support built in, poison free blocks and headers (`ASAN_POISON_MEMORY_REGION`)
  and annotate allocations (`VALGRIND_MALLOCLIKE_BLOCK` / `FREELIKE_BLOCK`).
- [~] **30. Fragmentation metrics.** Capacity done in step 2 (`capacity` mode); churn metrics in step 7.
  The `mcu_queue` split uses the adjusted request and physical heap shape: insufficient total free
  payload, sufficient total with no physical fit, or a physical fit missed by the search. Fragmentation
  accounted for about 36% of packet allocation failures in the local 64 KiB run. The single search miss
  gives little reason to change the fallback on this workload. Remaining: compare heap shape and
  failure rates across allocators on a fixed trace. The reported workload seed and iteration count
  reproduce a run with the same layout and allocator. Single-allocator baseline: Appendix A.

### From rlsf

Ideas taken from reading rlsf (Appendix C), each tied to the item it changes.

- [x] **33. rlsf-style benchmark and README charts.** Done: `bench/stress.c` (a C port of rlsf's stress
  benchmark, plus a natural-alignment mode), violin and code-size SVGs in `docs/bench/`, `make bench-compare`,
  and a CI job. Results: Appendix B. The `align`, `capacity` and `tail` modes followed in step 2 (G5).
- [x] **34. Alignment by block granularity, not header size.** Done in step 5: 16 B cost 129 → 77 ticks.
  Cost, seen on the dashboard afterwards: `doc_store` consumes 1.262 bytes per byte requested by `mm_malloc`,
  up from 1.195 (+5.6%), because small blocks step by 16 B; `MEMOMAN_ALIGN=8` gives 1.178 (README Drawbacks).
  rlsf makes every block a multiple of `GRANULARITY` (4 words) with a half-granularity header, so payloads
  come out aligned. For us: keep the 8-byte header, make block sizes multiples of 16 and start blocks at
  8 mod 16. Every payload is then 16-byte aligned with no extra header bytes.
  Target: `malloc_align16_pct` 100, 16 B cost ≤ 82 ticks, capacity unchanged.
- [x] **35. Aligned allocation without a gap block.** Done in step 5: 32 B 120 → 101–105 (rlsf 101–103), code
  −112 B (wasm32 −406 B), `free_blocks_per_call` 0.264 → −0.147, `doc_store` peak +1.4%. The tag is the
  word before the result, holding the block address with the FREE bit set.
  Instead of splitting off a leading free block, rlsf pads the payload and stores a back-pointer to the
  header just before it (`UsedBlockPad`). That's one bucket search sized `size + align − granularity/2`, with
  no fragment per call (today: +0.37 free blocks per `memalign`), at the cost of up to `align − 16` bytes of
  padding. `mm_free` must then find the header from the pointer, via a flag bit or a fixed pad slot.
  Keep it only if 32 B cost ≤ 92 ticks and `memalign_cost` improves on the dashboard.
- [x] **36. Small configurable control structure.** Done in step 5: 1,232 B for a 64 KiB max block.
  rlsf takes `FLLEN`, `SLLEN` and the bitmap integer widths as parameters (`Tlsf<u16, u16, 12, 16>` is about
  800 B on 32-bit, against our 3,956 B on Cortex-M). It keeps no pool table: a permanently used sentinel
  block ends each pool. Ours spends ~1.5 KB on `pools[32]`, which #19 removes.
- [ ] **37. Split pools larger than the maximum block.** Step 8, optional; an alternative fix for #1.
  rlsf splits a pool bigger than the largest block into several blocks, each ending in a sentinel, so any
  pool size works. Step 3 rejects oversized pools first, as the smaller and safer fix.
- [ ] **38. Grow a pool in place.** Step 8, optional; extends `mm_add_pool`.
  rlsf's `append_free_block_ptr` merges memory that starts right at the end of an existing pool into that
  pool, so a growing arena stays one region.
- [ ] **39. Layers on top of the core.** Step 8.
  rlsf builds up in layers: core `Tlsf` (no locks, no OS) → `FlexTlsf` (pulls new pools from a source
  callback, grows in place) → `GlobalTlsf` (OS pages + lock) → `rlsf_override` (replaces `malloc`/`free`).
  For memoman: an optional `mm_source` callback for auto-growth and an `LD_PRELOAD` shim, both outside
  `src/memoman.c`.
- [x] **40. README honesty and structure.** Done in step 2: a "Drawbacks" section (no concurrency, size-class
  rounding, no small-object fast path, control structure, aligned allocation, code size; each linked to its
  goal), a "How It Works" diagram of the FL/SL bitmaps, and the measured charts. Keep Drawbacks current
  as goals close.

## Testing policy

Every change ships with tests in the same commit. No item is checked off without them.

- **Bugs: test first.** Write a regression test that reproduces the bug and fails on the current code, then
  fix it. The test stays in the suite permanently (e.g. `tests/test_regress_pool_size.c`).
- **New behaviour or API:** unit tests for the normal path, every documented failure case (NULL returns,
  rejected arguments) and edge sizes (0, minimum block, max block, max − 1, `SIZE_MAX`).
- **Refactors (no behaviour change):** existing tests must pass unchanged. If a test has to change, explain
  the change in the commit message. Add tests first for any path the refactor touches that has no coverage.
- **Every allocator-state change** is checked with `mm_validate` in tests (heap stays consistent after the
  operation), not just the return value. `RUN_TEST` does this for the shared heap; own instances validate
  their heaps explicitly.
- **Layout or config changes (#5, #20):** run the full suite under every supported configuration
  (`scripts/layouts.sh`: alignment, SL 16/32, small-pool, portable bit scans), on 64-bit (`make check`) and
  32-bit (`m32` in `make check`, and `make check-wasm`).
- **Before marking an item done:** `make check` and `make check-wasm` pass. They cover the unit tests at
  `-O0`/`-O2`/`-O3 -flto`, ASan+UBSan, TSan, fuzz, framework self-tests and examples, and the unit tests and
  fuzz as 32-bit wasm32. An XFAIL that starts passing fails the gate
  until its entry is removed together with the fix.
- **Example workloads:** after every step run `scripts/run_examples.sh` and diff with the previous results
  (`scripts/compare_results.py`). Integrity and validate errors must stay 0. Explain deterministic-metric
  changes and latency changes beyond noise in the commit message, and name the expected improvements per step.
- **Competitive scorecard:** after every step that touches the allocator, run `make bench-compare` (plus the
  G5 modes once they exist), regenerate the README charts, and update the Scorecard's "now" column. A step
  that makes a scorecard metric worse needs a written reason in its plan entry.
- **Docs claims are tested:** any number or guarantee in the README or header (max sizes, alignment,
  complexity) has a test or benchmark that checks it.

## Appendix A: baseline measurements and history

**Initial review baseline** (`30e26c8` + license; x86-64, Ryzen 7 3800X, GCC 15.2):

| Check | Result |
| --- | --- |
| Unit tests: `-O0`, `-O2`, `-O3 -flto`, ASan+UBSan (also under LTO) | all pass |
| Line / branch coverage of `memoman.c` (unit tests) | 98.8% lines, 99.1% branches executed, **73% taken** |
| Random-op fuzz with payload patterns, alignment checks, `mm_validate` every 64 ops, pool add/remove | clean: 2.06M ops under ASan+UBSan, 14.1M ops at `-O2` |
| Soak, 30 s | clean: 236.7M ops, 57,789 validations, 0 failures |
| Latency, single op (p50 / p99) | 20–40 / 30–50 ns, but the timer itself costs ~20 ns |
| Latency, batched (real cost) | malloc+free small ~20 ns, free 4–11 ns |
| Code size x86-64 (whole library) | 6.2 KB `-Os`, 7.8 KB `-O2`, 10.6 KB `-O3` |
| Cortex-M4 / M0, `-Os` (compile only) | 3.8 / 3.9 KB code, **3,956 B control struct**, no libcalls |

Within normal size ranges the core is correct. Every defect is at the edges (size limits, pool registry,
API). The untaken branches are almost all size/overflow guards and `mm_validate`'s corruption checks, the
same places #1 and #2 live.

**Fragmentation at saturation** (8 MiB pool, churn to saturation, 2M ops; #30):

| Size mix | Payload in use | Free | Free blocks | Largest / free |
| --- | ---: | ---: | ---: | ---: |
| uniform 1–4096 B | 96.3% | 2.7% | 1,892 | 0.01 |
| power of two 16 B–8 KiB | 97.0% | 1.8% | 186 | 0.02 |
| 90% ≤128 B, 10% ≤64 KiB | 84.3% | 14.4% | 454 | 0.02 |

**Step 0 examples** (`results/baseline.jsonl`; allocator source unchanged since `f035b1b`):

- `multi_heap`: per-thread allocators plus arenas dropped/re-created without `mm_destroy`. `drop_arena`
  crashes (SIGSEGV), `recreate` hangs, and 2/4/8 threads fail `mm_validate` with payloads intact. Tracks #3,
  #19, #25.
- `frame_loop`: persistent objects plus per-frame transients, 10k frames. 0 failures, realloc in place 99.8%.
  Tracks #14, #22, #30.
- `mcu_queue`: 64 KiB arena, packet buffers. Control structure 8,072 B (12.3%), usable 87.5%, 2.62% failed
  (59 where a block existed). Tracks #20, #6, #13, #23.
- `doc_store`: realloc-grown records and 64 B aligned buffers. Realloc in place 13.6%. Tracks #5, #2, #28, #30.

**First CI run** (`6fd9230`, GitHub runner, AMD EPYC, GCC 13.3): every deterministic metric is
byte-identical to the local baseline, so changes in them are real. p50/p99 latency agrees within ~10 ns;
p999/max are noisy. The thread race is intermittent (CI: only 4 threads failed), hence TSan as the signal.

**Step 1 metric additions:** `doc_store` `malloc_cost` / `memalign_cost`: free blocks per call (memalign
+0.37, malloc −0.90) and bytes consumed per byte requested (1.006 / 1.194). `malloc_align16_pct` (frame_loop
50.1%, doc_store 46.2%), and a `footprint` line (text 7,801 B, bss 8 B, `mm_validate` stack 12,960 B at
`-O2`).

## Appendix B: comparison results

**`make bench-compare`, `075a1f7`** (Ryzen 7 3800X, GCC 15.2, rustc 1.100). The table gives the range of
median TSC ticks per free+allocate pair across the 10 size ranges; run-to-run variation is a few ticks.

| Allocator | plain malloc/free | mixed alignment | code bytes |
| --- | ---: | ---: | ---: |
| memoman | 36–104 | 85–155 | 2,371 |
| Conte TLSF | 46–122 | 101–185 | 2,122 |
| rlsf | 35–127 | 70–144 | 1,346 |
| o1heap | 40–114 | 28–117 (ignores alignment) | 1,811 |
| umm_malloc | 85–202 | 74–206 (ignores alignment) | 876 |
| dlmalloc (mspace) | 20–88 | 46–152 | 9,026 |
| glibc malloc | 13–26 | 12–45 | n/a |

**Scratch experiments before step 2** (now the `align`, `capacity` and `tail` modes; the scorecard uses the
modes' numbers):

- **Per alignment, mean of range medians** (8 / 16 / 32 B): memoman 78/123/128, Conte 96/159/168, rlsf
  94/93/92, o1heap 81/80/80, umm 141/141/141, dlmalloc 34/33/94, glibc 17/17/109.
- **Batched split, 16–255 B, ticks** (allocate / free):

  | Allocator | natural | mixed |
  | --- | ---: | ---: |
  | memoman | 65.2 / 48.1 | 94.5 / 67.0 |
  | rlsf | 68.2 / 50.0 | 72.5 / 56.1 |
  | Conte TLSF | 84.1 / 52.4 | 118.8 / 71.9 |
  | dlmalloc | 28.0 / 43.9 | 79.8 / 79.2 |
- **Capacity** (70 KiB arena filled before the first failure):

  | Allocator | 1–64 B | 128–255 B | 256–1023 B | 1–4 KiB |
  | --- | ---: | ---: | ---: | ---: |
  | memoman | 59.8% | 83.6% | 86.6% | 87.1% |
  | Conte TLSF | 61.3% | 85.5% | 88.8% | 87.1% |
  | rlsf | 50.1% | 85.7% | 94.0% | 94.9% |
  | o1heap | 44.2% | 65.2% | 68.7% | 68.5% |
  | umm_malloc | 80.7% | 96.1% | 98.5% | 98.9% |
  | dlmalloc | 62.8% | 91.1% | 95.4% | 94.9% |
- **Single-call tails** (16–1023 B, mixed alignment, ~50% full; ticks with a 39-tick step), allocate
  p50 / p99.99:

  | Allocator | p50 | p99.99 |
  | --- | ---: | ---: |
  | memoman | 117 | 351 |
  | rlsf | 78 | 195 |
  | Conte TLSF | 156 | 1,131 |
  | o1heap | 78 | 585 |
  | umm_malloc | 156 | 468 |
  | dlmalloc | 117 | 780 |
  | glibc | 39 | 546 |
- **Code size, largest functions** (init/alloc/free probe):
  - memoman: `mm_memalign` 458, `mm_add_pool` 323, `block_locate_free` 275, `mm_free` 270,
    `control_construct` 164.
  - rlsf: alloc 500, free 473, init 297.

## Appendix C: notes from rlsf

rlsf (github.com/yvt/rlsf, read 2026-12-01) is a Rust TLSF that bills itself as "smaller and faster than
most `no_std` allocators" and backs that up with charts.

- **Its benchmark:** a 70 KiB arena with up to 256 live blocks; steady-state free+allocate pairs with
  random size and alignment (4–32 B); 10 size ranges; measured in cycles on an STM32F401 (Cortex-M4) with
  FarCri.rs.
- **Its charts:** a violin plot (one row per allocator, one colour per size range) and a code-size bar
  chart.
- **Design differences** captured above as #34–#39:
  - 4-word granularity with a half-granularity header;
  - padded over-aligned allocations;
  - `FLLEN`/`SLLEN` and bitmap types as parameters;
  - a sentinel block at the end of each pool and no pool table;
  - oversized pools split into max-size blocks;
  - in-place pool growth;
  - layered allocators.
- **Mapping:** it maps sizes to size classes without branches, using a bit rotation, and has no linear
  small-block region; tried under G6.
- **Its README** states its drawbacks plainly: no concurrency, size-class fragmentation, no small-object
  fast path. That's #40.
