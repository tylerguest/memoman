# memoman review — path to a competitive, usable TLSF

Review of `src/memoman.c` / `src/memoman.h` at `30e26c8` (2026-12-01).
All 36 unit tests pass under ASan + UBSan; hot paths (malloc/free/realloc/memalign) match TLSF 3.1.
Items marked **confirmed** were reproduced with a probe program.

## Baseline measurements (2026-12-01, `30e26c8` + license)

x86-64, Ryzen 7 3800X, GCC 15.2. The fuzz and fragmentation harnesses were scratch programs (the fuzz harness
moves into `tests/` in step 1). Workload results from the step-0 examples are in `results/baseline.jsonl`.

| Check | Result |
| --- | --- |
| Unit tests: `-O0`, `-O2`, `-O3 -flto`, ASan+UBSan (also under LTO) | all pass |
| Line / branch coverage of `memoman.c` (unit tests) | 98.8% lines, 99.1% branches executed, **73% taken** |
| Random-op fuzz with payload patterns, alignment checks, `mm_validate` every 64 ops, pool add/remove | clean: 2.06M ops under ASan+UBSan, 14.1M ops at `-O2` |
| Soak, 30 s | clean: 236.7M ops, 57,789 validations, 0 failures |
| Latency, single op (p50 / p99) | 20–40 / 30–50 ns, but the timer itself costs ~20 ns |
| Latency, batched (real cost) | malloc+free small ~20 ns, free 4–11 ns |
| Code size x86-64 | 6.2 KB `-Os`, 7.8 KB `-O2`, 10.6 KB `-O3` |
| Cortex-M4 / M0, `-Os` (compile only) | 3.8 / 3.9 KB code, **3,956 B control struct**, no libcalls |
| Fragmentation at pool saturation (8 MiB, 2M ops) | see #30 |

**Conclusion:** within normal size ranges the core is correct. No new bugs found; every defect is at the edges
(size limits, pool registry, API), which matches the review. The untaken branches are almost all the
size/overflow guards and `mm_validate`'s corruption checks, the same places bugs #1 and #2 live.

## Must fix: memory safety

- [ ] **1. Pools ≥ 4 GiB corrupt the control structure** (confirmed: segfault)
  `mm_add_pool` never checks the pool against `BLOCK_SIZE_MAX` (4 GiB on 64-bit). A 5 GiB pool maps to
  `fl == FL_INDEX_COUNT`, so `insert_free_block` writes past `blocks[][]` / `sl_bitmap[]`.
  Fix: reject pools whose main block exceeds `mm_block_size_max()`, or split them into ≤4 GiB chunks.

- [ ] **2. `mm_memalign` accepts sizes near `SIZE_MAX`** (confirmed: returns non-NULL, heap fails `mm_validate`)
  `memoman.c:1122-1123` rounds `bytes` up without an overflow guard. `SIZE_MAX` wraps to 0, a 0-byte block
  is carved out of the heap, and the size-0 block looks like an epilogue. `mm_malloc` has the guard; memalign doesn't.

- [ ] **3. Global pool registry (`g_pool_list`)**
  Every pool from every allocator is linked into one process-wide list, only so `mm_validate_pool` /
  `mm_walk_pool` can find a pool by address. Consequences:
  - Dropping an arena without `mm_destroy` (normal for TLSF: stack buffers, freed heap memory) leaves dangling
    nodes. The next `mm_add_pool` anywhere writes into freed memory (confirmed: ASan heap-use-after-free WRITE at
    `memoman.c:131`).
  - Re-creating an allocator on the same arena without `mm_destroy` creates a self-loop. Lookups of unknown
    pools then spin forever (confirmed: `mm_validate_pool` hang).
  - Independent per-thread instances race on the shared list, which breaks the standard lock-free TLSF usage.

  Fix: delete the registry. Pools describe themselves: the first block is at the pool address and the walk
  ends at the size-0 epilogue (Conte's approach). The 32-slot descriptor table can go too, removing the
  32-pool cap and ~1.5 KB of control structure. `mm_destroy` then becomes a true no-op.

## Should fix: usability

- [ ] **4. Pool sizes are not rounded down** (confirmed)
  `mm_create_with_pool(arena, 1000003)` fails. It should align the size down. `mm_pool_overhead()` claims
  alignment slack that is never used.

- [ ] **5. `malloc` alignment is only 8 bytes on 64-bit** (confirmed: 50/100 results not 16-aligned)
  This is unsafe as a malloc replacement for SSE types / `long double` (`max_align_t` = 16).
  Make the alignment configurable, defaulting to 16 on 64-bit.

- [ ] **6. Good-fit rounding fails requests that would fit** (confirmed)
  With one 5168-byte free block, `malloc(5168)` fails and `malloc(5048)` succeeds: up to ~3% of capacity is
  unusable near a full pool. This is a standard TLSF trait. Optional O(1) fix: on search failure, check the
  head of the exact `mapping_insert` bucket.
  *Measured:* at pool saturation only ~0.6% of failed requests had a big-enough block (3,625 of 636,587
  uniform; 329 of 46,563 mixed; 0 for power-of-two sizes). Real but small; low priority.

- [ ] **7. Silent failures and no debug mode**
  `mm_remove_pool` returns `void`, so a refused removal is invisible. Add an opt-in debug build with O(1)
  checks: double free ("block already free" in `mm_free`), and realloc/free of a non-used block.

- [ ] **8. API gaps**
  `mm_calloc`, `posix_memalign`/`aligned_alloc`-style wrappers, stats (free bytes, largest free block, which
  is O(1) from the bitmaps), optional lock hooks for shared instances.

- [ ] **9. Symbol hygiene**
  `mm_get_mapping_indices` / `mm_get_mapping_search_indices` are exported but not in the header (test-only).
  `tlsf_t` / `pool_t` clash with any other TLSF header in the same project.

- [ ] **13. `mm_validate` needs ~13 KB of stack** (confirmed: `-fstack-usage` reports 12,960 bytes)
  The two per-bucket count tables (`phys_counts`, `list_counts`: 25×32 `size_t` each) live on the stack. That
  overflows typical RTOS task stacks (2–8 KB), which is exactly the target audience. `mm_reset` calls it twice.
  Fix: compare per bucket without full tables (walk each list, count matching physical blocks), or use
  narrower counters / a caller-provided scratch buffer.

- [ ] **14. `mm_reset` doesn't reset**
  It refuses to run if any allocation is live, so it only works when the heap is already empty. With
  immediate coalescing each pool is then already one free block, so it is effectively a leak check that
  costs two O(n) validations. The examples use it exactly that way ("reset failed: live allocations remain").
  Decide: either make it a real O(pools) "discard all allocations" (useful for frame/arena patterns), or
  rename it to what it is (e.g. `mm_is_empty`).

- [ ] **15. `mm_block_size_max()` overstates the largest allocation** (confirmed)
  It reports 4,294,967,288, but the largest `mm_malloc` that succeeds (4 GiB pool, binary search) is
  4,227,858,432 (2^32 − 2^26). Good-fit rounding pushes anything above that into a size class past the last
  tier. Report the real limit, or document it alongside #12.

- [ ] **28. Behaviour and complexity contract is undocumented**
  The header doesn't say which operations are O(1) or what edge cases do:
  - O(1): `mm_malloc`, `mm_free`, `mm_memalign`. Not O(1): `mm_realloc` when it moves (O(n) copy),
    `mm_add_pool` (O(pools) overlap check), `mm_remove_pool` (O(blocks) walk), `mm_validate`/`mm_reset` (O(n)).
  - `mm_malloc(0)` returns NULL; `mm_realloc(p, 0)` frees and returns NULL.
  - Moving `mm_realloc` of an `mm_memalign` block returns default alignment only.
  Document per function in the header (return values, failure cases, complexity). WCET claims (#22) depend on it.

## Code quality & testing

- [x] **16. Test header duplicates internal layout** (done: `src/memoman_internal.h`, shared by `memoman.c`
  and `tests/memoman_test_internal.h`; machine code unchanged)
  `tests/memoman_test_internal.h` copies the block struct, flag bits, pool descriptor and mapping constants by
  hand ("must match src/memoman.c"). #3 and #5 both change these, and a silent mismatch makes tests check the
  wrong layout. Fix: move internals into `src/memoman_internal.h`, included by both. Do this before #3/#5.

- [ ] **17. Dead and redundant code**
  - `mm_block_header_sane` and `mm_block_ptr_in_pool` are never called.
  - Several functions take an unused `ctrl` (`block_next_safe`, `split_block`, `block_mark_as_free`).
  - `copy_realloc_payload` hand-unrolls fixed-size memcpys, which compilers already do.
  - `mm_init_in_place` is an exact alias of `mm_create_with_pool`.
  - The `TLSF_SLI*` / `TLSF_FLI*` alias macros duplicate the real names.

- [ ] **18. No fuzz test, coverage or compiler annotations**
  - Done: `tests/fuzz/fuzz_ops.c` (random ops, payload patterns, `mm_validate` every 64 ops, seed replay)
    runs under ASan+UBSan and at -O2 in `make check`. Remaining: a libFuzzer/AFL entry point, coverage in CI,
    the header annotations below.
  - Add a libFuzzer/AFL harness driving random op sequences with `mm_validate` after each step, plus gcov
    coverage in CI.
  - Header: add `__attribute__((malloc, alloc_size, alloc_align, warn_unused_result))` (behind a portability
    macro) and an export/visibility macro so compilers can optimize and warn.

- [x] **31. Makefile doesn't track headers or flags** (confirmed; fixed: `src/*.h` deps, `-MMD` for test
  headers, `tests/bin/.cflags` stamp)
  Test binaries depend only on their `.c` file and `src/memoman.c`. After touching `src/memoman.h`,
  `tests/test_framework.h` or `tests/memoman_test_internal.h`, `make run` rebuilds 0 binaries and runs stale
  ones. After `make benchmark`, `make run` silently reruns the `-O3` binaries instead of rebuilding. Both give
  false passes, and step 1 (#16) moves internals into a header. Fix: header dependencies (`-MMD -MP`) and a
  per-flavour build dir (or a flags stamp file) so a flag change forces a rebuild.

- [ ] **32. Test suite hygiene** (done in step 1: fake test and dead code removed, every test now ends with
  `mm_validate` of the shared heap via `RUN_TEST`, own-instance tests validate their heaps, 0-test suites
  fail, framework self-tests in `tests/selftest/`. Remaining: shim migration (step 3) and the branch-coverage
  tests below.)
  - Found while doing it: `test_pool_handles` never destroyed its six stack allocators. Their dangling
    registry entries made `mm_validate` on the *shared* test heap hang (#3: one leaked allocator breaks
    others). Fixed in the test by calling `mm_destroy`.
  - `tests/test_pure_allocation.c` is a memoman-vs-`malloc` timing comparison, not a test: it asserts
    nothing and always passes. It was missed when comparisons were removed. Delete it, or turn it into a
    real test.
  - `tests/test_validation.c` has a dead `#if 0` block testing header magic numbers that no longer exist.
  - 17 of 36 test files never call `mm_validate` (including coalescing, fragmentation, realloc and stress
    tests), so they check return values but not heap consistency. The testing policy requires it.
  - `test_framework.h` redefines the public API as one-argument shims (`mm_malloc(s)`, `mm_destroy()`), so
    half the tests exercise a fake global API and the real `mm_destroy(alloc)` can't be called by name. New
    tests use the real API; migrate the old ones with the #9 renames.
  - Coverage: 98.8% of lines but only 73% of branches are taken. The never-taken ones are the size/overflow
    guards in `mm_malloc`, `mm_realloc`, `mm_memalign` and `mm_add_pool`, plus `mm_validate`'s corruption
    checks. Add edge-size tests for every guard and corruption-injection tests for `mm_validate`, and track
    branch coverage in CI.
  - The scratch fuzz harness used for the baseline (random ops with payload patterns and `mm_validate`) is
    the starting point for #18.
  - Smaller: `_test_init` doesn't check `malloc`, the `TEST_LARGE_SIZES` comment mentions an "mmap bypass"
    that doesn't exist, and a suite that runs 0 tests exits successfully.

## Packaging

- [ ] **10. Library build**: no `libmemoman.a` target (`.gitignore` expects one), no install, CMake or pkg-config.
  `__builtin_clz*` blocks MSVC builds. The `#define _GNU_SOURCE` in `memoman.c` is unneeded.
- [ ] **11. CI**: none. The 32-bit configuration is never built. Run ASan/UBSan and a short soak automatically.
  The repo has a GitHub remote, but CI only runs on push, so the gate before pushing is a local
  `make check`: unit tests at `-O0`/`-O2`/`-O3 -flto`, ASan+UBSan, a short fuzz run and the example
  workloads, plus a ThreadSanitizer build. `.github/workflows/examples.yml` already runs the unit tests and example workloads on every
  push and publishes the results dashboard (`dashboard/index.html` on GitHub Pages); switch it to
  `make check` once that target exists.
  `make run` normally builds tests unoptimized. Also run them at `-O2` and `-O3 -flto` (all pass today,
  checked 2026-12-01), because aliasing or UB bugs in allocator code often appear only under optimization.
- [ ] **12. Max block size**: 4 GiB (`FL_INDEX_MAX = 32`). Document it, or make it configurable.

- [ ] **27. License and version**
  - [x] License: MIT (`LICENSE`), SPDX line in `src/memoman.c` and `src/memoman.h`, README section.
  - [ ] `MEMOMAN_VERSION_*` macros in the header and a CHANGELOG once the API stabilizes (after step 3).

## Architecture & direction

The core algorithm stays: TLSF 3.1 block layout (8-byte header, prev-phys link in the previous free block),
two-level bitmaps, immediate coalescing and good-fit rounding are proven and implemented correctly.
Three things change structurally:

- [ ] **19. Per-allocator pool list** (architectural side of #3)
  No global state and no fixed pool table. Each pool carries a small header in its own memory with an
  intrusive link to the allocator's next pool, so the allocator can enumerate its pools without a cap.
  - Needed by: a real `mm_reset` (#21), `mm_validate(alloc)` walking every pool, `mm_get_pool_for_ptr`.
  - Removes the 32-pool cap and ~1.5 KB of control structure; independent instances become thread-safe.
  - `mm_destroy` becomes a true no-op. Dropping or re-creating an arena can no longer corrupt anything.
  - Validation can walk pools through this list, which should also remove the big count tables (#13).

  The list is justified without #21: `mm_validate(alloc)` and `mm_get_pool_for_ptr` need to enumerate the
  allocator's pools either way. (A pure Conte-style design with no pool list would lose both.)

- [ ] **20. Compile-time layout configuration**
  Alignment, second-level classes per tier and the maximum block size are hard-coded today. The control
  structure is 8,072 bytes on 64-bit and 3,956 bytes on Cortex-M (measured), which is heavy for small MCUs.
  Code is only ~3.8 KB there, so the control struct dominates the footprint. Expose:
  - alignment (8 or 16; 16 default on 64-bit, see #5)
  - `SL_INDEX_COUNT_LOG2` (e.g. 4 or 5 → 16 or 32 classes per tier)
  - maximum pool/block size (derives `FL_INDEX_MAX`; shrinks the bucket table and fixes #12)

  Do this together with #5, since alignment already changes the layout.
  *Baseline:* `mcu_queue` loses 12.3% of a 64 KiB arena to the control structure (8,072 B), the largest
  measurable embedded cost. A 64 KiB max pool needs ~10 first-level classes instead of 25.

- [ ] **21. Decide `mm_reset` semantics** (see #14)
  Baseline correction: a whole-heap reset only helps when a heap holds nothing persistent. `frame_loop` mixes
  persistent entities and per-frame data on one heap, so it can't use one, and a dedicated per-frame heap is
  better served by a bump allocator than by TLSF. Low priority: pick the simplest honest behaviour (a real
  O(pools) reset if it falls out of #19 for free, otherwise rename to `mm_is_empty`).

### Positioning: verifiable real-time / embedded TLSF

Fixing items 1–18 reaches parity with Conte's TLSF and tlsf-bsd. To be the one people pick, lean into the
niche memoman is already closest to:

- [ ] **22. Measured, documented WCET bounds** per operation from the WCET benchmark, reproducible.
  *Baseline finding:* single-op timings (p50 20–40 ns) sit at the `clock_gettime` floor (~20 ns), so they
  measure the timer, not the allocator. Batched runs show ~4–20 ns per op. Use a cycle counter (`rdtsc`, or
  DWT `CYCCNT` on Cortex-M) and report worst-case paths in cycles, plus an analytical bound
  (bitmap ops + list ops) that doesn't depend on the machine. For the CI dashboard, where shared runners
  make wall-clock timing noisy, consider instruction counts (e.g. `valgrind --tool=cachegrind`) as a stable
  per-op cost signal.
- [ ] **30. Fragmentation metrics** in the new benchmarks: largest free block vs total free under
  realistic churn, and failed-allocation rate near a full pool (good-fit rounding, #6). Low fragmentation is
  half of TLSF's pitch and is not measured today.
  *Baseline* (8 MiB pool, churn to saturation, 2M ops):

  | Size mix | Payload in use | Free | Free blocks | Largest / free |
  | --- | ---: | ---: | ---: | ---: |
  | uniform 1–4096 B | 96.3% | 2.7% | 1,892 | 0.01 |
  | power of two 16 B–8 KiB | 97.0% | 1.8% | 186 | 0.02 |
  | 90% ≤128 B, 10% ≤64 KiB | 84.3% | 14.4% | 454 | 0.02 |
- [ ] **23. Small configurable footprint** verified on 32-bit and a Cortex-M class target (#11, #20).
  *Baseline:* compiles cleanly for Cortex-M4 and M0 (no libgcc calls for clz/ctz). Running 32-bit needs
  `gcc-multilib` or QEMU, since nothing 32-bit has been executed yet.
- [ ] **24. Opt-in debug mode** (#7) next to trusted hot paths: double-free and consistency checks.
- [ ] **29. Sanitizer and Valgrind integration** (part of debug mode)
  User pools are one big buffer, so ASan/Valgrind can't see heap overflows or use-after-free in the caller's
  code. Poison free blocks and headers (`ASAN_POISON_MEMORY_REGION`) and annotate allocations
  (`VALGRIND_MALLOCLIKE_BLOCK` / `FREELIKE_BLOCK`) when built with debug support. This catches user bugs
  that would otherwise corrupt the allocator.
- [ ] **25. Statistics and lock hooks** (#8) for ISR/RTOS integration.
- [ ] **26. External comparison** against at least one established allocator, kept as a separate harness
  outside the core, once the new benchmarks exist. A "competitive" claim needs it.
  *Now in progress (pulled forward, see #33):* `bench/` compares memoman with Conte's TLSF, rlsf, o1heap,
  umm_malloc, dlmalloc (mspace) and glibc malloc. Competitors are downloaded at build time from pinned
  versions (checksummed), never kept in the repo.

### Ideas from rlsf (yvt/rlsf, read 2026-12-01)

rlsf is a Rust TLSF that is "smaller and faster than most `no_std` allocators" and shows it with charts.
What we take from it, each mapped to the item it changes:

- [ ] **33. rlsf-style benchmark and README charts** (#22, #26). Same methodology: a fixed ~70 KiB arena
  filled to a steady state (up to 256 live blocks), then timed *free one + allocate one* pairs with random
  size and alignment (4–32 B), for 10 size ranges from 1–8 B to 128–256 B. Report cycles per pair as a
  violin plot (one row per allocator, one colour per size range) and code size (bytes linked for
  init/alloc/free) as a bar chart, both as SVGs in `docs/` embedded in the README. Measured with the TSC on
  x86-64 (rlsf used a Cortex-M4; add that when #23 has hardware).
  *First results (`bench/`, Ryzen 7 3800X, GCC 15.2, rustc 1.100; range of median TSC ticks per pair
  across the 10 size ranges; run-to-run variation is a few ticks):*

  | Allocator | plain malloc/free | mixed alignment | code bytes |
  | --- | ---: | ---: | ---: |
  | memoman | 36–104 | 85–155 | 2,371 |
  | Conte TLSF | 46–122 | 101–185 | 2,122 |
  | rlsf | 35–127 | 70–144 | 1,346 |
  | o1heap | 40–114 | 28–117 (ignores alignment) | 1,811 |
  | umm_malloc | 85–202 | 74–206 (ignores alignment) | 876 |
  | dlmalloc (mspace) | 20–88 | 46–152 | 9,026 |
  | glibc malloc | 13–26 | 12–45 | n/a |

  memoman beats Conte's TLSF in every range and beats rlsf on plain malloc/free from 1–64 B upward (rlsf ties
  at 1–16 B). With mixed alignment rlsf wins the small ranges (70 vs 85 ticks at 1–16 B): its padded
  aligned allocation (#35) is cheaper than our gap split, the main gap to close. dlmalloc stays faster on
  plain malloc/free, and memoman has the largest code of the constant-time allocators (2,371 B vs rlsf
  1,346 B, #17). rlsf's control structure (1,568 B, outside the arena) is 5x smaller than ours (8,072 B, #36).
- [ ] **34. Alignment by block granularity, not header size** (shapes #5). rlsf makes every block a multiple
  of `GRANULARITY` (4 words) with a half-granularity header, so payloads are naturally aligned. For us:
  keep the 8-byte header, make block sizes multiples of 16 and start blocks at 8 mod 16. Every payload is
  then 16-byte aligned with no extra header bytes. Target: `malloc_align16_pct` 100 with `usable_pct`
  unchanged.
- [ ] **35. Over-aligned allocations without a gap block** (alternative to today's `mm_memalign`). rlsf pads
  the payload and stores a back-pointer to the header just before it (`UsedBlockPad`) instead of splitting
  off a leading free block. One bucket search sized `size + align - granularity/2`; no fragment per call
  (today: +0.37 free blocks per `memalign`), at the cost of up to `align - 16` padding. `mm_free` must then
  find the header from the pointer: a flag bit or a fixed pad slot. Prototype behind a build option and
  compare `memalign_cost` on the dashboard before choosing.
- [ ] **36. Tiny configurable control structure** (concrete design for #20). rlsf takes `FLLEN`, `SLLEN`
  and the bitmap integer widths as parameters (`Tlsf<u16, u16, 12, 16>` is ~800 B on 32-bit, vs our 3,956 B
  on Cortex-M) and keeps no pool table: a permanently-used sentinel block ends each pool. Ours spends
  ~1.5 KB on `pools[32]`; #19 moves pool links into the pools, which removes that table too.
- [ ] **37. Large pools split into max-size blocks** (alternative fix for #1). rlsf splits a pool bigger
  than the largest block into several blocks, each ending in a sentinel, so any pool size works. Step 2
  rejects oversized pools first (smaller, safe fix); splitting can follow.
- [ ] **38. Growing a pool in place** (extends `mm_add_pool`). rlsf's `append_free_block_ptr` merges memory
  that starts right at the end of an existing pool into that pool, so a growing arena stays one region.
- [ ] **39. Layers on top of the core** (shapes #23/#26 direction). rlsf: core `Tlsf` (no locks, no OS) ->
  `FlexTlsf` (pulls new pools from a source callback, grows in place) -> `GlobalTlsf` (OS pages + lock) ->
  `rlsf_override` (replaces `malloc`/`free`). memoman's equivalent: an optional `mm_source` callback for
  auto-growth and an `LD_PRELOAD` shim, both outside `src/memoman.c`.
- [ ] **40. README honesty and structure.** A "Drawbacks" section (no concurrency, size-class internal
  fragmentation proportional to block size, no small-object fast path), a data-structure diagram of the
  FL/SL bitmaps, and the measured charts up front.
- Branchless mapping (rlsf uses a rotate instead of TLSF's linear small-block region) is worth trying when
  #33 exists to measure it; not an item until it shows a win.

## Testing policy

Every change ships with tests in the same commit. No item is checked off without them.

- **Bugs: test first.** Write a regression test that reproduces the bug and fails on the current code, then
  fix it. The test stays in the suite permanently (e.g. `tests/test_regress_pool_size.c`).
- **New behaviour or API:** unit tests for the normal path, every documented failure case (NULL returns,
  rejected arguments) and edge sizes (0, minimum block, max block, max − 1, `SIZE_MAX`).
- **Refactors (no behaviour change):** existing tests must pass unchanged. If a test has to change, the change
  is explained in the commit message. Add tests first for any path the refactor touches that has no coverage.
- **Every allocator-state change** is checked with `mm_validate` in tests (heap stays consistent after the
  operation), not just the return value.
- **Layout or config changes (#5, #20):** run the full suite under every supported configuration
  (alignment 8/16, SL 16/32, 32-/64-bit).
- **Before marking an item done:** `make run` passes, the suite passes under ASan/UBSan and at
  `-O2`/`-O3 -flto`, and a short soak/fuzz run is clean. Once CI exists (#11), CI enforces this.
- **Example workloads:** after every step run `scripts/run_examples.sh` and compare with the previous
  results file. Integrity and validate errors must stay 0. Latency or fragmentation changes beyond
  run-to-run noise are explained in the commit message, and expected improvements are named per step.
- **Docs claims are tested:** any number or guarantee written in the README or header (max sizes,
  alignment, complexity) has a test or benchmark that checks it.

## Suggested order

Ordered by dependency: build the safety net before the big refactors, batch API breaks into one step, and
measure timing only after the hot paths stop changing. Every step follows the testing policy above.

0. **Baseline example programs (before any fixes).** Realistic workloads that run today, print one JSON
   result line each, and are rerun after every step so improvements show up as a diff:
   - `examples/multi_heap.c`: per-thread allocators plus arenas dropped/re-created without `mm_destroy`.
     Expected baseline: crash/hang (registry). Tracks #3, #19, #25.
   - `examples/frame_loop.c` (evolved): persistent objects + per-frame transient allocations over many
     frames; worst-case cycles, fragmentation drift, end-of-frame cleanup cost. Tracks #21, #22, #30.
   - `examples/mcu_queue.c`: 64 KiB arena, interrupt-style packet buffers; control overhead, usable bytes,
     failure rate under pressure, worst-case cycles. Tracks #20, #6, #13, #23.
   - `examples/doc_store.c`: record store with `realloc`-grown strings/arrays and 64-byte-aligned SIMD
     buffers; in-place realloc rate, alignment waste, fragmentation, integrity. Tracks #5, #2, #28, #30.
   - `scripts/run_examples.sh` builds and runs them and writes `results/<commit>.jsonl`.
   - **Dashboard:** the `examples` GitHub Actions workflow runs them on every push and appends the results to
     `gh-pages:data/runs.jsonl`; `dashboard/index.html` charts them per branch on GitHub Pages
     (<https://tylerguest.github.io/memoman/>). Runner timing is noisy; footprint/fragmentation are exact.
   - Later milestone (after steps 3–5): `malloc` drop-in preload shim; count real programs that run.
   - **Recorded:** `results/baseline.jsonl` (allocator source unchanged since `f035b1b`). Headlines:
     multi_heap `drop_arena` crash (SIGSEGV), `recreate` hang, 2/4/8 threads fail `mm_validate` +
     `mm_validate_pool` (payloads intact); mcu_queue control struct 12.3% of a 64 KiB arena; doc_store
     realloc in place only 13.6% (frame_loop 99.8%). No integrity errors in any workload.
   - **First CI run (`6fd9230`, GitHub runner, AMD EPYC, GCC 13.3):** every deterministic metric (control %,
     usable %, failure counts, heap shapes, realloc in-place %) is byte-identical to the local baseline
     (Ryzen, GCC 15.2), so changes in them are real. p50/p99 latency agrees within ~10 ns; p999/max are noisy.
     multi_heap `drop_arena`/`recreate` fail deterministically, but the thread race is intermittent (CI:
     only 4 threads failed; local: 2/4/8 failed). Thread scaling plateaus at ~2 effective cores on the runner.
   - Follow-up (done in step 1): doc_store's `memalign_waste_pct` was always 0 (sizes are multiples of 64 and
     the alignment gap goes back to the free list). Replaced by sampled `malloc_cost` / `memalign_cost`:
     free blocks created per call (memalign +0.37, malloc -0.90) and free bytes consumed per byte requested
     (memalign 1.006, malloc 1.194). Also new: `malloc_align16_pct` (frame_loop 50.1%, doc_store 46.2%) and a
     `footprint` line (text 7,801 B, bss 8 B, `mm_validate` stack 12,960 B at -O2).
   *Tests:* every example verifies its own data (pattern/checksum) and `mm_validate`; an integrity failure
   is reported in the result line, never silently skipped.
1. **Safety net.** *(Done, except the branch-coverage tests in #32, which move to step 2 with the guards
   they cover.)* Test hygiene (#32: remove the fake test and dead code, add `mm_validate` to the 17 files
   missing it), shared internal header (#16), fuzz harness moved from scratch into `tests/` (#18), local
   `make check` gate (#11), doc_store metric fix (step 0 follow-up). (#31 done.) Plus, from the dashboard:
   - **ThreadSanitizer** build of `multi_heap` and the unit tests in `make check` and CI. The thread race is
     timing-dependent, so a green threads row proves nothing; TSan flags the shared registry every run and
     is the real pass/fail signal for #3.
   - **Missing metrics** so every planned fix shows up on the dashboard: `%` of `mm_malloc` results 16-byte
     aligned (#5, ~50% today), and a footprint line (control-structure bytes, code size, `mm_validate`
     stack bytes from `-fstack-usage`) for #13, #17, #20.
   - **Deterministic-metric check:** CI compares the exact metrics with the previous run on the branch and
     flags any change, so an unexplained change can't slip by. Timing is shown, not checked.
   - Bump `actions/checkout` / `actions/upload-artifact` off the deprecated Node 20 runtime.
   *Tests:* the current suite must pass unchanged after moving internals to the shared header (#31 makes
   sure it is actually rebuilt). Any test that fails once `mm_validate` is added
   is a real bug: record it here before fixing.
2. **Quick memory-safety fixes.** #1 (pool size check) and #2 (memalign overflow guard), each with a
   regression test first. Both survive the later refactors. Plus the #32 branch-coverage tests: an edge-size
   test for every size/overflow guard in `mm_malloc`, `mm_realloc`, `mm_memalign`, `mm_add_pool`, and
   corruption-injection tests for each `mm_validate` check.
   *Tests:* `test_regress_pool_size` (5 GiB `MAP_NORESERVE` pool is rejected) and `test_regress_memalign_overflow`
   (`mm_memalign(64, SIZE_MAX)` and neighbours return NULL, heap still validates). Both fail before the fix.
3. **Pool design and API-break batch.** Per-allocator pool list (#3, #19, which also gives #36 its pool-table
   saving); `mm_reset` semantics (#14, #21);
   renames and cleanup (#9, #17); `mm_remove_pool` reports failure (#7); `mm_validate` rewrite over the pool
   list (#13); document the behaviour and complexity contract in the header (#28); then
   version macros and CHANGELOG (#27); migrate tests off the framework's API shims (#32).
   *Tests:* first port the confirmed probes (registry use-after-free and re-create hang) as failing
   regression tests. Then: many pools (>32), independent instances on separate threads, dropping/re-creating
   arenas without `mm_destroy`, reset with live allocations, `mm_validate` stack usage under a limit, and
   `mm_remove_pool` failure reporting.
   *Expected example change:* multi_heap goes all-ok (drop_arena, recreate, 2/4/8 threads).
4. **Layout configuration.** #20 with 16-byte alignment (#5), max block size (#12, #15), pool size
   rounding (#4). Use #34 for alignment and #36 for the configurable control structure; prototype #35
   (padded memalign) behind an option and keep it only if the dashboard shows it pays.
   *Tests:* full suite under every configuration; alignment of every returned pointer; reported max size
   equals the largest size that succeeds (#15); odd-sized buffers are accepted.
   *Expected example change:* mcu_queue control share drops well below 12.3% with a small-pool config.
5. **Packaging and features.** Library target (#10), GitHub Actions workflow running `make check` (#11),
   debug mode with sanitizer/Valgrind hooks (#7, #24, #29), stats and lock hooks (#8, #25), exact-fit
   fallback (#6), header annotations (rest of #18).
   *Tests:* debug mode catches double free and poisoned-memory access (expected-failure tests); stats match a
   physical walk; lock hooks are called in pairs; exact-fit succeeds on the confirmed 5168-byte case.
6. **Benchmarks, documented WCET bounds and fragmentation metrics (#22, #30),** once the malloc/free paths
   are final. The comparison harness (#33, #26) is built earlier, right after step 1, so every later step
   shows up against rlsf and the others; README charts are regenerated after each step.
7. **MCU footprint verification (#23) and external comparison harness (#26).**
