<img src="memoman.png" alt="Memoman" width=100% />

# memoman

`memoman` is a deterministic, pool-based allocator implementing TLSF 3.1 semantics.
It targets real-time and embedded workloads where predictability matters more than peak throughput.

## Design Goals

- O(1) malloc, free, memalign, and in-place realloc. A moving realloc takes time proportional to the
  number of bytes copied.
- Caller-owned memory only; no OS allocations in the core allocator.
- TLSF-style block layout with immediate coalescing and correct `prev_phys` linkage.

## Features

- TLSF-style two-level bitmaps and segregated free lists.
- Any number of discontiguous pools via `mm_add_pool`; each allocator keeps its pool list in its own memory
  (no global state).
- 16-byte aligned results on 64-bit (`max_align_t`); `mm_memalign` pads inside one block, as rlsf does.
- Compile-time layout: alignment, size classes per power of two and largest block (`MEMOMAN_ALIGN`,
  `MEMOMAN_SL_LOG2`, `MEMOMAN_MAX_BLOCK_LOG2`). A 64 KiB heap fits a 1.2 KiB control structure.
- Validation helpers: `mm_validate`, `mm_validate_pool`, `mm_check`, `mm_check_pool`.
- Debug helpers: `mm_walk_pool`, `mm_block_size`, `mm_get_pool_for_ptr`.
- Overhead helpers: `mm_size`, `mm_align_size`, `mm_block_size_min`, `mm_block_size_max`, `mm_pool_overhead`, `mm_alloc_overhead`.

## Constraints

- `mm_create()` and `mm_create_with_pool()` require control buffers aligned to `sizeof(size_t)`.
- `mm_add_pool()` requires `mem` aligned to `sizeof(size_t)` and rounds the end down. Pools must fit the
  configured size limit and leave room for overhead and a minimum block. The supplied range must be
  disjoint from the control buffer, and the rounded range must be disjoint from registered pools.
- All state lives in the caller's memory: the control structure and a 2-word header at the start of each pool.
  `mm_destroy()` does nothing, and an arena can be dropped or re-created at any time.
- Not thread-safe per instance: there is no internal locking. Separate instances are independent and can be used
  from separate threads.
- TLSF pointer contract: non-NULL pointers passed to `mm_free()` and `mm_realloc()` must be live pointers returned by the same allocator. Invalid pointers, interior pointers, stale pointers, and double frees are undefined behavior.

## How It Works

Free blocks sit in segregated lists, one per size class. A request is mapped to its class with two
bit scans: the first level (FL) is the power of two below the size, the second level (SL) splits each
power of two into 32 linear steps. Two bitmaps record which classes are non-empty, so finding a free
block that is big enough takes a fixed number of operations whatever the heap holds.

```text
 fl_bitmap  1 0 1 1 0 ...          one bit per power of two: "some class in this range is free"
            | | | |
            v v v v
 sl_bitmap[fl]   32 bits each      one bit per class inside the power of two
            |
            v
 blocks[fl][sl] -> [free] <-> [free] <-> ...   doubly linked free list per class

 In the pool, blocks are laid out back to back:
 | hdr | payload    | hdr | free ... | hdr | payload | 0 |
   size + 2 flags     prev_phys link    (epilogue, size 0)
```

`malloc` looks from the next class boundary up ("good fit"), so any block in the class it finds fits without
searching the list; if there is none, it tries the first block of the request's own class. `free` merges with both physical neighbours at once (immediate
coalescing) and pushes the result onto its class list.

## Drawbacks

Measured against the alternatives (see below); the review tracks each one with a target
([REVIEW.md](REVIEW.md), scorecard).

- **No concurrency.** One allocator per thread, or locking by the caller.
- **Size-class rounding.** Good fit can split a larger block than needed, and a request can still fail while
  a block of its size is free behind another in its class list (rare: 1 in 17,000 failures in `mcu_queue`). There is no small-object fast path: on plain malloc/free dlmalloc is
  about 2x faster and glibc about 4x (glibc uses its own heap and thread cache).
- **Large default control structure.** 6,288 B on 64-bit, sized for 4 GiB blocks: on a 70 KiB arena that
  leaves ~88% usable. Small heaps should set `MEMOMAN_MAX_BLOCK_LOG2` (and `MEMOMAN_SL_LOG2=4`), as the
  charts below do: at 2^17 the control structure is 1,368 B and ~95% is usable (REVIEW G2).
- **Alignment costs memory.** Blocks step by 16 B on 64-bit, so small records use more than with 8 B steps
  (`doc_store`: 1.26 bytes consumed per byte requested; 1.18 with `MEMOMAN_ALIGN=8`).
  Alignments above 16 B pad inside the block, up to the alignment minus 16 bytes per allocation.
- **32 B alignment is slower than rlsf** with 16 classes per tier (~110 vs ~102 ticks; level with 32 classes).
- **Code size** is larger than rlsf (1.4× on x86-64, 1.5× on wasm32), o1heap and umm_malloc (REVIEW G3).

## Measured Performance

Cost of one free + allocate pair at steady state on a 70 KiB arena (up to 256 live blocks), for ten
request-size ranges. Lower is better; each violin shows a representative 2,000-sample subset from
14,000 batch means pooled across seven independent process runs. Allocator order rotates through all
seven positions; the tick is the median computed from all 14,000 batch means.
The methodology follows [rlsf](https://github.com/yvt/rlsf)'s benchmark (`bench/stress.c`). Each allocator
runs in a configuration sized for this arena: rlsf as `Tlsf<u16, u16, 12, 16>` (its own benchmark's), memoman
with the matching layout (`MEMOMAN_MAX_BLOCK_LOG2=17`, `MEMOMAN_SL_LOG2=4`; `MEMOMAN_CFLAGS=` for the default).

**Plain malloc/free** (natural alignment):

![Cost per free + allocate pair with natural alignment, memoman vs Conte TLSF, rlsf, o1heap, umm_malloc, dlmalloc and glibc malloc](docs/bench/time_natural.svg)

**Mixed alignment** (random 4/8/16/32 B, as in rlsf's benchmark; 16/32 B requests take the memalign path):

![Cost per free + allocate pair with mixed alignment](docs/bench/time_mixed.svg)

**Cost by alignment:** the mean of the range medians with every request at 8, 16 or 32 B alignment. 8 and 16 B
requests are plain `mm_malloc` for memoman; 32 B ones pad inside the block:

![Cost per free + allocate pair at 8, 16 and 32 B alignment](docs/bench/align.svg)

**Usable capacity:** random sizes allocated into a fresh 70 KiB arena until the first failure. The control
structure and per-block overhead count against the allocator:

![Percent of the arena handed out before the first failed allocation, per request-size range](docs/bench/capacity.svg)

**Single-call tails:** percentiles of individual allocate calls during churn. Batches hide the slow calls
that a real-time system cares about:

![Single allocate call percentiles p50, p99, p99.9 and p99.99 per allocator](docs/bench/tail.svg)

**Code size** linked for init + allocate + free (x86-64, `-O2`, unused code removed):

![Code bytes linked for init, allocate and free per allocator](docs/bench/size.svg)

The same on **WebAssembly** (wasm32, wasi-sdk), where libc is linked statically as on most embedded targets:

![Code bytes linked for init, allocate and free per allocator on wasm32](docs/bench/size_wasm.svg)

Competitors are downloaded at build time from pinned, checksummed versions (`bench/fetch.sh`); none are
kept in this repo. Regenerate everything with `make bench-compare` (needs Cargo for rlsf, and
`rustup target add wasm32-wasip1` for its wasm size). The default run does seven repetitions and keeps
each full raw process result under `build/bench-runs/<run-id>/`; `REPEATS`, `BATCHES`, `RAW_DIR`, and
`SAMPLE_LIMIT` can be set when invoking `bench/run.sh` directly.
Times are TSC ticks on the machine named under each chart; compare allocators within a chart, not across
machines.

## Build & Test

```bash
make run                    # build + run the unit tests
make run DEBUG=1 TIMING=1   # full per-test output + per-test timing
make check                  # pre-push gate: -O0/-O2/-O3 -flto, ASan+UBSan, TSan, every layout, 32-bit x86, fuzz, examples, install (~3 min)
make check-wasm             # unit tests + fuzz in every layout as 32-bit wasm32 (fetches wasi-sdk, wasmtime)
make debug                  # tests with debug symbols (no separate allocator mode)
make soak                   # long-running randomized soak (MM_SOAK_SECONDS=N for time mode)
```

Run `make coverage` with GCC, gcov, Python 3, and gcovr available on your path
(CI uses gcovr 8.8). It reports branch coverage of `src/memoman.c` across the
default unit suite. Open `build/coverage/report/index.html` for the annotated
source. CI publishes the report as a coverage artifact and shows the summary
on the run page.

## Using It

memoman is one file: add `src/memoman.c` and `src/memoman.h` to your build. Or install a static library and a
pkg-config file (`pkg-config --cflags --libs memoman`):

```bash
make install PREFIX=$HOME/.local                                     # default layout
make install PREFIX=$HOME/.local LIB_CFLAGS="-O2 -DNDEBUG -DMEMOMAN_MAX_BLOCK_LOG2=16"   # a layout option
```

It builds with GCC, Clang and MSVC (bit scans use their builtins or intrinsics); other C99 compilers get
portable C (`MEMOMAN_NO_BUILTINS` forces it).

## Benchmarks & Examples

```bash
make bench && ./extras/bin/benchmark_suite      # throughput (bulk, random churn, binary tree)
make bench-compare                              # comparison charts in docs/bench (see Measured Performance)
make wcet && ./extras/bin/wcet_benchmark        # per-operation latency (p50/p99/max)
make extras && ./extras/bin/latency_histogram   # frame-loop latency histogram
make examples                                   # all examples, built into examples/bin/
./scripts/run_examples.sh                       # baseline workloads -> results/<commit>.jsonl
make scene-stream-bench RUNS=5                  # fixed-budget scene load/churn/unload vs Conte TLSF
make raylib-arena-game                           # play the Raylib room-streaming demo (Memoman)
ALLOCATOR=system make raylib-arena-game          # same game with libc for comparison
make raylib-room-stream-bench RUNS=5             # libc, Memoman, Conte TLSF, O1Heap room-stream comparison
```

The Raylib game requires the checkout in `../raylib` by default; set `RAYLIB_DIR` to override it. It is a
four-room platforming prototype with authored room files, persistent enemy/relic state, and a relic-gated
dash route. Room source, parsed geometry, tile/collision grids, and retained decoded PNG pixels use the
selected backend; Raylib's decoder scratch, window, and GPU allocations stay on libc/graphics APIs.
`make raylib-room-stream-bench RUNS=5` automatically runs campaign, backtracking, and large-room churn
routes headlessly and writes dashboard-loadable records
to `build/raylib-room-stream/latest.jsonl`; load it with the dashboard's **Load local benchmark** control.
The three pool allocators receive the same fresh 16 MiB arena by default; libc is the unbounded system reference.
Set `ARENA_MB=8` to run a tighter capacity check (O1Heap may fail this route due to simultaneous large room images).
See
[`docs/raylib-game-plan.md`](docs/raylib-game-plan.md) for the scope and measurement plan.

Pin benchmark runs to one CPU (`taskset -c N`) for stable numbers.

### Bounded allocator paths

`make wcet` builds a Memoman-only harness that checks higher-tier search, own-bin fallback and
too-small-head failure, padded alignment, coalescing, and realloc growth, movement, shrink, and
failure preservation. It times the allocator call and checks the resulting heap outside the timed
interval. On the 16 B natural alignment build it also reports batched 256 B allocation and free
timings for matched natural and padded 32 B requests. The reported percentiles and maxima include
timer overhead and can vary with scheduling. A measured maximum is an observation for that run.

Run the full local benchmark pass with:

```bash
make tlsf-bench RUNS=5
# Optional: pin the focused path runs to an available CPU.
make tlsf-bench RUNS=5 CPU=2
```

It saves controlled Memoman paths, Memoman-only split/free-list/pool edge fixtures, matched
Memoman-versus-Conte TLSF API paths for malloc success/failure, free with zero/one/two neighbors,
alignment, and realloc shrink/grow/move/failure, optional matched Memoman-versus-rlsf controls,
and separately instrumented Memoman churn under `build/tlsf-path-bench/`. `CPU=N` optionally pins those focused
runs with `taskset`. The rlsf control is not Conte TLSF, and profiled churn data must not be merged
with unprofiled timing output. Conte TLSF is also compared in the bounded scene-stream workload,
which writes `build/scene-stream/latest.jsonl`. `RUNS=5` repeats that workload five times by default.
If Cargo is unavailable, the rlsf subrun is marked skipped while the other layers still complete.
Focused timing and profile records are versioned JSONL (`memoman-paths.jsonl`,
`memoman-path-edges.jsonl`, `memoman-vs-conte-paths.jsonl`, and `memoman-churn-profile.jsonl`);
build details and source hashes are in `metadata.txt`. Load the JSONL files together using the
dashboard's multi-file local benchmark picker. Run just the path suite with `make tlsf-path-bench`
(or pass `CPU=2` to pin it).

The source gives these bounds on work for a fixed build, independent of the number of pools or
live blocks:

| Operation | Work bound |
| --- | --- |
| `mm_malloc` | Map the request once, scan at most two bitmap words for set bits, and remove one list head. Split at most once and insert the remainder. The fallback inspects only the request bin head. |
| `mm_memalign` | At natural alignment, use `mm_malloc`. Otherwise search once with worst-case padding included, split at most once, and store a back-pointer if padding was needed. |
| `mm_free` | Inspect both physical neighbors, remove and merge at most two free blocks, and insert one block. |
| `mm_realloc` in place | Inspect the next block, absorb it if needed, and split at most once. A new remainder can merge with its next neighbor once before insertion. |
| Moving `mm_realloc` | Allocate and free with the bounds above, plus a copy of up to the smaller of the old usable size and new request. |

To build only the matched 256 B cases with rlsf, run `make wcet-compare` with Cargo
available, then `taskset -c 2 ./build/wcet/compare` (choose an available CPU). Or use
`make tlsf-path-bench` to run it and save the output with the other focused results.
Both allocators get the same total memory budget. The harness checks returned
addresses, reuse of the original holes, and guard contents outside the timed
region. A second table compares free with zero, left, right, and two free
neighbors. Its refill checks the merged size and starting address while
checking the surviving neighbors. A memoman-only table isolates bin-head
removal when the bin stays populated, empties, or also empties its tier.
The reported p99 describes batch averages.

To see how churn changes the allocator's work, run `make churn-profile`. It reports
JSON lines for 16 B and 32 B requests, with selected size classes, padding, splits,
and coalesces. Build with `make build/churn-profile`, then run
`./build/churn-profile churn > build/churn-profile.jsonl` to save the report.

### Results dashboard

Every push runs the unit tests and the example workloads in GitHub Actions
(`.github/workflows/examples.yml`) and appends the results to `data/runs.jsonl` on the `gh-pages` branch.
The charts (`dashboard/index.html`) are served at <https://tylerguest.github.io/memoman/>, one point per
push, per branch. Footprint and fragmentation metrics are deterministic; latency comes from shared runners
and is noisy. Each run lists the deterministic metrics that changed since the previous run on its branch
(`scripts/compare_results.py OLD NEW` does the same locally, e.g. against `results/baseline.jsonl`).

## Minimal Example

```c
#include "memoman.h"
#include <stdint.h>

int main(void) {
  static uint8_t arena[1024 * 1024] __attribute__((aligned(16)));

  mm_t mm = mm_create_with_pool(arena, sizeof(arena));
  if (!mm) return 1;

  void* p = mm_malloc(mm, 128);
  if (!p) return 1;

  p = mm_realloc(mm, p, 256);
  mm_free(mm, p);

  if (!mm_validate(mm)) return 1;
  mm_destroy(mm); /* a no-op: memory stays caller-owned */
  return 0;
}
```

## Multiple Pools

```c
uint8_t pool1[64 * 1024] __attribute__((aligned(16)));
uint8_t pool2[64 * 1024] __attribute__((aligned(16)));

mm_t mm = mm_create_with_pool(pool1, sizeof(pool1));
mm_pool_t pool = mm_add_pool(mm, pool2, sizeof(pool2));
```

## API

[`src/memoman.h`](src/memoman.h) documents every function: what it returns, when it fails and what it costs.
In short:

| Group | Functions |
| --- | --- |
| allocator | `mm_create`, `mm_create_with_pool`, `mm_destroy` (a no-op), `mm_reset` (drops every allocation) |
| pools | `mm_add_pool`, `mm_remove_pool`, `mm_get_pool`, `mm_get_pool_for_ptr` |
| allocation | `mm_malloc`, `mm_memalign`, `mm_realloc`, `mm_free`, `mm_block_size` |
| sizes | `mm_size`, `mm_align_size`, `mm_block_size_min`, `mm_block_size_max`, `mm_pool_overhead`, `mm_alloc_overhead` |
| diagnostics | `mm_validate`, `mm_validate_pool`, `mm_check`, `mm_check_pool`, `mm_walk_pool` |

Handles are typed: `mm_t` for an allocator, `mm_pool_t` for a pool. `MEMOMAN_VERSION` and
`MEMOMAN_VERSION_MAJOR`/`_MINOR`/`_PATCH` give the version; changes are in [CHANGELOG.md](CHANGELOG.md).

## Validation

- memoman follows the TLSF trusted-pointer contract on hot paths.
- `mm_validate`, `mm_validate_pool`, `mm_check`, and `mm_check_pool` are explicit validation tools for tests and diagnostics.
- `make debug` builds with debug symbols; it does not enable a separate allocator mode.

## Repository Layout

```
.
├── LICENSE
├── Makefile
├── README.md
├── REVIEW.md                 # review findings, testing policy and plan
├── src/
│   ├── memoman.c
│   └── memoman.h
├── tests/
│   ├── test_*.c              # unit/regression tests (test_soak.c is the long-running soak harness)
│   ├── fuzz/fuzz_ops.c       # random-op fuzzer with payload patterns (replay: fuzz_ops 0 <seed>)
│   ├── selftest/             # framework self-tests: must fail, proving broken tests are caught
│   └── test_framework.h      # assertions; includes memoman.c, so tests see its internals
├── extras/
│   ├── benchmark_suite.c     # throughput benchmark
│   ├── wcet_benchmark.c      # per-operation latency
│   └── latency_histogram.c   # frame-loop latency histogram
├── examples/
│   ├── multi_heap.c, frame_loop.c, mcu_queue.c, doc_store.c   # baseline workloads (JSON result line)
│   ├── ex_common.h           # timing, stats, heap-shape helpers for the examples
│   └── realtime_loop.c, particle_demo.c                       # demos
├── scripts/
│   ├── run_examples.sh       # build + run baseline workloads, write results/<commit>.jsonl
│   ├── check.sh              # `make check` gate
│   ├── layouts.sh            # layout configurations both gates run
│   ├── wasm.sh               # `make check-wasm`: the tests as 32-bit wasm32
│   ├── wasm_tools.sh         # fetches pinned wasi-sdk and wasmtime into toolchains/
│   └── compare_results.py    # diff the deterministic metrics of two runs
├── bench/                    # comparison benchmark: harness, adapters, rlsf shim, fetch/run/plot scripts
├── docs/bench/               # comparison results and the README charts
├── dashboard/
│   └── index.html            # results charts, published to GitHub Pages by the workflow
├── .github/workflows/
│   └── examples.yml          # on push: tests + example workloads -> gh-pages data
└── results/
    └── baseline.jsonl        # pre-fix baseline (allocator at f035b1b)
```

## License

MIT. See [LICENSE](LICENSE).
