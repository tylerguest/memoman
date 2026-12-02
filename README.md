<img src="memoman.png" alt="Memoman" width=100% />

# memoman

`memoman` is a deterministic, pool-based allocator implementing TLSF 3.1 semantics.
It targets real-time and embedded workloads where predictability matters more than peak throughput.

## Design Goals

- O(1) malloc/free/memalign/realloc on the hot path (bounded by FL/SL bitmap sizes).
- Caller-owned memory only; no OS allocations in the core allocator.
- TLSF-style block layout with immediate coalescing and correct `prev_phys` linkage.

## Features

- TLSF-style two-level bitmaps and segregated free lists.
- Multiple discontiguous pools via `mm_add_pool` (max 32 pools).
- TLSF 3.1-style gap handling in `mm_memalign`.
- Validation helpers: `mm_validate`, `mm_validate_pool`, `mm_check`, `mm_check_pool`.
- Debug helpers: `mm_walk_pool`, `mm_block_size`, `mm_get_pool_for_ptr`.
- Overhead helpers: `mm_size`, `mm_align_size`, `mm_block_size_min`, `mm_block_size_max`, `mm_pool_overhead`, `mm_alloc_overhead`.

## Constraints

- `mm_create()` and `mm_create_with_pool()` require control buffers aligned to `sizeof(size_t)`.
- `mm_add_pool()` requires `mem` and `bytes` aligned to `sizeof(size_t)`; misaligned pools are rejected.
- Pools must be large enough for allocator overhead and at least one minimum block.
- `mm_destroy()` unregisters the allocator's pools from internal tracking but does not free memory; the caller owns all memory and must release it. Call `mm_destroy` before reclaiming a pool's storage so internal bookkeeping never references freed memory.
- Not thread-safe. There is no internal locking, and pool tracking uses a process-wide registry shared by all
  allocator instances, so creating/destroying allocators or adding/removing pools must be serialized by the caller.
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

`malloc` rounds the request up to the next class boundary ("good fit"), so any block in the class it finds
fits without searching the list. `free` merges with both physical neighbours at once (immediate
coalescing) and pushes the result onto its class list.

## Drawbacks

Measured against the alternatives (see below); the review tracks each one with a target
([REVIEW.md](REVIEW.md), scorecard).

- **No concurrency.** One allocator per thread, or locking by the caller. Pool tracking is still a
  process-wide registry, so creating allocators and adding pools must be serialized too (REVIEW #3).
- **Size-class rounding.** Good fit wastes up to 1/32 of a block, and a request can fail although a block of
  exactly its size is free (REVIEW #6). There is no small-object fast path: on plain malloc/free dlmalloc is
  about 2x faster and glibc about 4x (glibc uses its own heap and thread cache).
- **Large control structure.** 8,072 B on 64-bit, sized for 4 GiB blocks and 32 pools. On a 70 KiB arena
  that is 11.5% of the memory, and usable capacity is ~87% vs ~95% for rlsf and dlmalloc (REVIEW G2).
- **Aligned allocation is slow.** `mm_malloc` returns 8-byte alignment on 64-bit, and 16/32 B aligned
  requests cost ~60% more than plain ones because they split off a gap block (REVIEW G1).
- **Code size** is larger than rlsf, o1heap and umm_malloc (REVIEW G3).

## Measured Performance

Cost of one free + allocate pair at steady state on a 70 KiB arena (up to 256 live blocks), for ten
request-size ranges. Lower is better; each violin is the spread of 2,000 batch means, the tick is the median.
The methodology follows [rlsf](https://github.com/yvt/rlsf)'s benchmark (`bench/stress.c`).

**Plain malloc/free** (natural alignment):

![Cost per free + allocate pair with natural alignment, memoman vs Conte TLSF, rlsf, o1heap, umm_malloc, dlmalloc and glibc malloc](docs/bench/time_natural.svg)

**Mixed alignment** (random 4/8/16/32 B, as in rlsf's benchmark; 16/32 B requests take the memalign path):

![Cost per free + allocate pair with mixed alignment](docs/bench/time_mixed.svg)

**Cost by alignment:** the mean of the range medians with every request at 8, 16 or 32 B alignment. memoman's
16/32 B path splits off a gap block; this is the gap to rlsf that the review is closing:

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
kept in this repo. Regenerate everything with `make bench-compare` (needs `cargo` for rlsf, and
`rustup target add wasm32-wasip1` for its wasm size).
Times are TSC ticks on the machine named under each chart; compare allocators within a chart, not across
machines.

## Build & Test

```bash
make run                    # build + run the unit tests
make run DEBUG=1 TIMING=1   # full per-test output + per-test timing
make check                  # pre-push gate: -O0/-O2/-O3 -flto, ASan+UBSan, TSan, fuzz, examples (~1.5 min)
make check-wasm             # unit tests + fuzz as 32-bit wasm32 under wasmtime (fetches wasi-sdk, wasmtime)
make debug                  # tests with debug symbols (no separate allocator mode)
make soak                   # long-running randomized soak (MM_SOAK_SECONDS=N for time mode)
```

## Benchmarks & Examples

```bash
make bench && ./extras/bin/benchmark_suite      # throughput (bulk, random churn, binary tree)
make bench-compare                              # comparison charts in docs/bench (see Measured Performance)
make wcet && ./extras/bin/wcet_benchmark        # per-operation latency (p50/p99/max)
make extras && ./extras/bin/latency_histogram   # frame-loop latency histogram
make examples                                   # all examples, built into examples/bin/
./scripts/run_examples.sh                       # baseline workloads -> results/<commit>.jsonl
```

Pin benchmark runs to one CPU (`taskset -c N`) for stable numbers.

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

  tlsf_t mm = mm_create_with_pool(arena, sizeof(arena));
  if (!mm) return 1;

  void* p = mm_malloc(mm, 128);
  if (!p) return 1;

  p = mm_realloc(mm, p, 256);
  mm_free(mm, p);

  if (!mm_validate(mm)) return 1;
  mm_destroy(mm); /* unregisters pools; memory stays caller-owned */
  return 0;
}
```

## Multiple Pools

```c
uint8_t pool1[64 * 1024] __attribute__((aligned(16)));
uint8_t pool2[64 * 1024] __attribute__((aligned(16)));

tlsf_t mm = mm_create_with_pool(pool1, sizeof(pool1));
pool_t pool = mm_add_pool(mm, pool2, sizeof(pool2));
```

## API

```c
#include "memoman.h"

/* Create/destroy. All memory is caller-owned. */
tlsf_t mm_create(void* mem);                         /* control-only (TLSF-style) */
tlsf_t mm_create_with_pool(void* mem, size_t bytes); /* convenience: create + add initial pool */
void mm_destroy(tlsf_t alloc);

/* Pools. */
pool_t mm_get_pool(tlsf_t alloc);
pool_t mm_add_pool(tlsf_t alloc, void* mem, size_t bytes);
void mm_remove_pool(tlsf_t alloc, pool_t pool);

/* malloc/memalign/realloc/free replacements. */
void* mm_malloc(tlsf_t alloc, size_t bytes);
void* mm_memalign(tlsf_t alloc, size_t align, size_t bytes);
void* mm_realloc(tlsf_t alloc, void* ptr, size_t size);
void  mm_free(tlsf_t alloc, void* ptr);

/* Returns internal block size, not original request size. */
size_t mm_block_size(void* ptr);

/* Overheads/limits of internal structures. */
size_t mm_size(void);
size_t mm_align_size(void);
size_t mm_block_size_min(void);
size_t mm_block_size_max(void);
size_t mm_pool_overhead(void);
size_t mm_alloc_overhead(void);

/* Debugging. */
typedef void (*mm_walker)(void* ptr, size_t size, int used, void* user);
void mm_walk_pool(pool_t pool, mm_walker walker, void* user);
int mm_validate(tlsf_t alloc);
int mm_validate_pool(pool_t pool);
int mm_check(tlsf_t alloc);      /* TLSF-style: returns nonzero on failure */
int mm_check_pool(pool_t pool);  /* TLSF-style: returns nonzero on failure */

/* Memoman extensions (TLSF does not define these). */
tlsf_t mm_init_in_place(void* mem, size_t bytes);
pool_t mm_get_pool_for_ptr(tlsf_t alloc, const void* ptr);
int mm_reset(tlsf_t alloc);
```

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
│   └── memoman_test_internal.h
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
