<img src="memoman.png" alt="Memoman" width=100% />

# MemoMan: a fixed-pool TLSF allocator for C

![CI](https://github.com/tylerguest/memoman/actions/workflows/examples.yml/badge.svg)

MemoMan is a deterministic C memory allocator for embedded and real-time software. It allocates from
memory supplied by the application, uses the Two-Level Segregated Fit (TLSF) design, and provides bounded-time `malloc`,
`free`, `memalign`, and in-place `realloc` operations. It makes no operating-system allocations and
has no internal locking.

Use it when an application owns a fixed memory arena and needs predictable variable-size allocation.
Each allocator instance is single-threaded; callers must serialize access. MemoMan is not a general
replacement for the system heap and does not claim to be the fastest allocator for every workload.

## Find What You Need

- [Quick start](#quick-start)
- [Is this a fit?](#is-memoman-a-fit)
- [API contract and usage rules](#api-contract-and-constraints)
- [Build and tests](#build-and-test)
- [Install and integrate](#install-and-integrate)
- [API reference](#api)
- [Performance comparisons](#measured-performance)
- [Benchmarks, examples, and diagnostics](#benchmarks-examples-diagnostics)
- [Allocator design](#how-it-works)
- [Current goals](ROADMAP.md)

## Quick Start

Add `src/memoman.c` and `src/memoman.h` to your C project, then build this minimal example:

```c
#include <stddef.h>
#include "memoman.h"

static union {
  size_t align;
  unsigned char bytes[64 * 1024];
} arena;

int main(void) {
  mm_t mm = mm_create_with_pool(arena.bytes, sizeof(arena.bytes));
  if (!mm) return 1;

  void *data = mm_malloc(mm, 128);
  if (!data) return 1;
  void *grown = mm_realloc(mm, data, 256);
  if (!grown) {
    mm_free(mm, data);
    return 1;
  }
  mm_free(mm, grown);

  int valid = mm_validate(mm);
  mm_destroy(mm); /* no-op; arena is caller-owned */
  return valid ? 0 : 1;
}
```

```sh
cc -std=c99 -Isrc example.c src/memoman.c -o example
```

## Build and Test

```sh
make run          # unit tests
make check        # full pre-push gate
make check-wasm   # wasm32 tests and fuzzing
```

For detailed output use `make run DEBUG=1 TIMING=1`; `make debug` adds symbols, `make soak` runs the
randomized soak, and `make coverage` creates `build/coverage/report/index.html` (GCC, gcov, Python,
and gcovr required).

## Install and Integrate

Add `src/memoman.c` and `src/memoman.h` to your build, or install a static library and pkg-config file:

```sh
make install PREFIX=$HOME/.local
PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig pkg-config --cflags --libs memoman
```

Set `LIB_CFLAGS` on `make install` to choose layout options such as `MEMOMAN_MAX_BLOCK_LOG2=16`.
MemoMan builds with GCC, Clang, and MSVC; other C99 compilers can use `MEMOMAN_NO_BUILTINS`.

## Is MemoMan a Fit?

- **Good fit:** embedded firmware, game subsystems, and other C applications with a fixed arena,
  variable-sized allocations, and serialized allocator access.
- **Poor fit:** shared multi-threaded heaps without caller-side locking, workloads that need the heap
  to grow from the operating system, or applications that already use fixed-size slabs effectively.

MemoMan is compared with Conte TLSF, RLSF, O1Heap, and system allocators. Results are workload- and
configuration-specific; the charts below show trade-offs rather than a universal ranking.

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
- Compile-time layout: alignment, size classes per power of two, and largest block (`MEMOMAN_ALIGN`,
  `MEMOMAN_SL_LOG2`, `MEMOMAN_MAX_BLOCK_LOG2`). Reduce the block limit for smaller control data.
- Validation helpers: `mm_validate`, `mm_validate_pool`, `mm_check`, `mm_check_pool`.
- Debug helpers: `mm_walk_pool`, `mm_block_size`, `mm_get_pool_for_ptr`.
- Overhead helpers: `mm_size`, `mm_align_size`, `mm_block_size_min`, `mm_block_size_max`, `mm_pool_overhead`, `mm_alloc_overhead`.

## API Contract and Constraints

- `mm_create()` and `mm_create_with_pool()` require control buffers aligned to `sizeof(size_t)`.
- `mm_add_pool()` requires `mem` aligned to `sizeof(size_t)` and rounds the end down. Pools must fit the
  configured size limit and leave room for overhead and a minimum block. The supplied range must be
  disjoint from the control buffer, and the rounded range must be disjoint from registered pools.
- `mm_create_with_pool()` leaves the supplied buffer untouched if it cannot create both the control
  structure and its first pool.
- `mm_malloc()` returns `NULL` for a zero-byte request. `mm_memalign()` requires a nonzero power-of-two
  alignment below the configured block-size limit; zero-byte requests and invalid alignments return
  `NULL`. Requests aligned above `mm_align_size()` use padding inside the allocated block.
- All state lives in the caller's memory: the control structure and a 2-word header at the start of each pool.
  `mm_destroy()` does nothing, and an arena can be dropped or re-created at any time.
- `mm_reset()` invalidates every outstanding allocation while keeping the pools registered. A successful
  `mm_remove_pool()` requires that pool to be empty; its handle becomes invalid and the caller may reuse its
  memory. `mm_block_size()` accepts only `NULL` or a live allocation pointer from Memo Man; other pointers
  have undefined behavior. Its result is usable payload capacity, which is at least the requested size.
- `mm_walk_pool()` reports each block's payload span, not the original request size. For an over-aligned
  allocation, that span can include leading alignment padding; use `mm_block_size()` for a live allocation's
  usable capacity. The walker reports whether each block is allocated or free.
- `mm_realloc(NULL, n)` behaves like `mm_malloc(n)`. `mm_realloc(p, 0)` frees `p` and returns `NULL`. An
  allocation that moves during realloc is guaranteed only the base `mm_align_size()` alignment; extra
  alignment from a previous `mm_memalign()` call is not preserved. If realloc fails, the original allocation
  and its contents remain valid.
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

Measured against the alternatives (see below); the [roadmap](ROADMAP.md) tracks current goals and decisions.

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

Cost of one free + allocate pair at steady state under a 70 KiB total memory budget (up to 256 live blocks), for ten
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

**Usable capacity:** random sizes allocated under the same 70 KiB total memory budget until the first failure.
Control structures count against that budget: Memoman and Conte TLSF store theirs in the pool; rlsf's external
control bytes are deducted from its pool allowance. Per-block overhead also counts:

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

## Benchmarks, Examples, Diagnostics

```bash
make bench-compare                         # regenerate the comparison charts above
make tlsf-bench RUNS=5 CPU=2               # focused paths and scene-stream trace
make wcet && ./extras/bin/wcet_benchmark   # controlled per-operation timing fixtures
make examples                              # build examples in examples/bin/
./scripts/run_examples.sh                  # run baseline examples into results/
make raylib-arena-game                      # play the Raylib room-streaming demo
make memoman-lab                            # interactive visual allocator stress test
ALLOCATOR=system make raylib-arena-game     # run that game with libc
make raylib-room-stream-bench RUNS=20       # paired campaign, backtrack, and large-room traces
```

The Raylib game uses the checkout in `../raylib` by default; set `RAYLIB_DIR` to override it. It is a
four-room campaign with authored rooms and persistent game state. Room data and retained image pixels use
the selected allocator; Raylib's decoder scratch, window, and GPU allocations stay on their normal APIs.
The headless benchmark compares MemoMan, pinned Conte TLSF, RLSF, and O1Heap on the same fresh 16 MiB
arena; libc is an unbounded system reference. It writes records to
`build/raylib-room-stream/latest.jsonl`, including paired MemoMan-minus-Conte allocation/free latency
deltas and 95% intervals when at least 20 runs per scenario are collected, plus host, CPU, compiler, and
build metadata. RLSF does not expose internal validation or heap-shape metrics, so those values are
reported as unavailable. Set `ARENA_MB=8` for a
tighter capacity check. `TRACE_EXPORT=build/traces/room RUNS=1 make raylib-room-stream-bench` exports
versioned per-scenario schema-v2 JSONL traces. To replay one saved trace against the same backends, run
`build/raylib-room-stream/raylib_room_stream_benchmark --replay-trace build/traces/room.campaign.jsonl`;
the optional backend-order argument rotates which backend runs first. Import validates completeness,
event ordering and IDs, allocation/free balance, alignment, and the canonical fingerprint before replay.
The importer accepts up to 32,768 events and reports how many allocator timing samples it used.
This format covers the game's natural-alignment allocate/free calls only; it is not yet a general application
capture adapter and does not represent realloc. Use the same build, hardware, and arena budget when comparing
replays. See the [Raylib plan](docs/raylib-game-plan.md) for workload scope and limits.

`make memoman-lab` opens a native Raylib comparison lab for Memoman, pinned Conte TLSF, rlsf, and
O1Heap. Each backend receives the same generated allocation/free/reallocation IDs and a 1 MiB total
budget; rlsf's external control bytes are deducted from its pool. The live panel compares requested
bytes, allocation failures, alignment misses, and rolling operation latency. O1Heap cannot honor
32-byte alignment, so those misses are shown as a limitation. The Memoman map shows address ordered
block occupancy and largest-free-block fragmentation. Its third profile allocates 1,880 492-byte
blocks, frees alternating allocations, probes a 96 KiB request at 16-byte alignment, releases the rest,
and retries the same request. It reports setup, probe, and recovery outcomes per backend; Memoman's exact free-space
walk confirms when the probe is fragmentation-limited. Per-operation checks run Memoman validation,
Conte TLSF's pool checks, and O1Heap's invariant checker; the pinned rlsf bridge has no structural
validator. The fourth profile sweeps boundary sizes and alignments, forces an expected OOM, checks live
payload preservation, and verifies recovery. Realloc is emulated as allocate-copy-free for all backends
so the operation semantics match.

Click the controls or use `1`–`4` to change scenarios, Space to pause, `N` to step, `V` to toggle
per-operation validation, `R` to reset with a new seed, `E` to export, and `+`/`-` to change speed.
Export writes `memoman-lab-run.json` with seed, profile, backend versions and metrics, plus the last
128 operations. Replay with the command in that file or directly with
`build/memoman-lab/memoman_lab --profile 0|1|2|3 --seed 0x1234 --steps 5000`.
Run the same seeded workload without opening a window with
`build/memoman-lab/memoman_lab --self-test --profile 2 --seed 0x1234 --steps 5000`; it prints JSON
with allocator correctness, workload completion, capacity failures, alignment misses, and the
fragmentation probe/recovery results. Profile 3 is the boundary/alignment gauntlet. Expected
capacity failures are reported separately from allocator integrity, and profile 2 reports whether
its fragmentation probe and recovery behaved as the setup predicted.

The headless traces also include game frames (`make memoman-lab-frame-campaign`), scene streaming
(`make memoman-lab-scene-campaign`), a 64 KiB packet queue (`make memoman-lab-mcu-queue-campaign`),
and a 128 KiB document store (`make memoman-lab-doc-store-campaign`). They replay identical seeded
requests across the four backends and preserve raw results; expected out-of-memory outcomes are
service misses, not automatic corruption. These workload timings are exploratory; use the paired
benchmark targets for allocator performance claims.

The live timings include timer overhead and are useful for spotting a path worth investigating. Use
the pinned repeated `make bench-compare` results for performance conclusions. Building the lab uses
the pinned TLSF/O1Heap sources and Cargo's locked rlsf dependencies. Raylib comes from `../raylib` by
default; set `RAYLIB_DIR` to override it. See the [Memory Lab diagnostic scope and limits](docs/memoman-lab.md).

For focused fixture coverage, output formats, equal-budget rules, and interpretation limits, see the
[TLSF benchmark plan](docs/tlsf-benchmark-plan.md). Load local JSONL results with the dashboard's
**Load local benchmark** control, or view CI history at <https://tylerguest.github.io/memoman/>.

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
├── ROADMAP.md
├── README.md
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
