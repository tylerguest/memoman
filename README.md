<img src="memoman.png" alt="Memoman" width=100% />

# memoman

`memoman` is a deterministic, pool-based allocator inspired by TLSF (Matthew Conte’s TLSF 3.1).
It targets real-time and embedded workloads where predictability matters more than peak throughput.

## Design Goals

- O(1) malloc/free/memalign/realloc on the hot path (bounded by FL/SL bitmap sizes).
- Caller-owned memory only; no OS allocations in the core allocator.
- TLSF-style block layout with immediate coalescing and correct `prev_phys` linkage.

## Features

- TLSF-style two-level bitmaps and segregated free lists.
- Multiple discontiguous pools via `mm_add_pool` (max 32 pools).
- Conte-style gap handling in `mm_memalign`.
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

## Quick Build & Test

```bash
make run                    # build + run all tests (summary output)
make run DEBUG=1            # stream full per-test output
make run TIMING=1           # show per-test timing
make run DEBUG=1 TIMING=1   # full output + timing
make benchmark              # optimized build (for benchmark suite)
make extras                 # build extras (latency histogram demo)
make wcet                   # build paper-style worst-case timing benchmark
./extras/bin/latency_histogram
./extras/bin/wcet_benchmark
```

Additional soak/benchmark targets are documented in [COMMANDS.md](COMMANDS.md); benchmark methodology and results are in
[BENCHMARKS.md](BENCHMARKS.md). Conte’s TLSF 3.1 is vendored under `examples/matt_conte` for side-by-side comparisons.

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
├── Makefile
├── README.md
├── COMMANDS.md               # make targets + soak environment variables
├── BENCHMARKS.md             # methodology and results
├── src/
│   ├── memoman.c
│   └── memoman.h
├── tests/
│   ├── test_*.c              # unit/regression tests (test_soak.c is the long-running soak harness)
│   ├── benchmark_suite.c     # throughput vs glibc malloc
│   ├── memoman_test_internal.h
│   └── bin/                  # compiled test binaries
├── extras/
│   ├── wcet_benchmark.c      # per-operation latency, memoman vs Conte TLSF
│   ├── latency_histogram.c   # frame-loop latency histogram
│   └── bin/
├── examples/
│   ├── frame_loop.c, realtime_loop.c, particle_demo.c
│   └── matt_conte/           # vendored Conte TLSF 3.1 (comparison only)
└── benchmarks/
    └── compare_glibc.sh      # pinned, alternating soak comparison
```
