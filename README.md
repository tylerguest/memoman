<img src="memoman.png" alt="Memoman memory allocator" width=100% />

# Memoman: a fixed-pool TLSF allocator for C

[![CI](https://github.com/tylerguest/memoman/actions/workflows/examples.yml/badge.svg)](https://github.com/tylerguest/memoman/actions/workflows/examples.yml)

Memoman is a deterministic C memory allocator for embedded and real-time software. It uses the
Two-Level Segregated Fit (TLSF) design and allocates from memory supplied by your application, with
O(1) `malloc`, `free`, `memalign`, and in-place `realloc` operations.

**Best fit:** an embedded or game subsystem with a fixed memory arena and serialized access.
Memoman has no OS allocations or internal locking; each instance is not thread-safe. A moving
`realloc` copies data and takes time proportional to the amount copied.

[Quick start](#quick-start) · [API](src/memoman.h) · [Benchmarks](#performance) · [Memory Lab](#diagnostics-and-examples) · [Roadmap](ROADMAP.md)

## Quick Start

Add `src/memoman.c` and `src/memoman.h` to your project:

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
  mm_destroy(mm); /* no-op; the arena is caller-owned */
  return valid ? 0 : 1;
}
```

```sh
cc -std=c99 -Isrc example.c src/memoman.c -o example
```

## Build and Install

```sh
make run                                      # unit tests
make check                                    # full build and test gate
make check-wasm                               # wasm32 tests and fuzzing
make install PREFIX="$HOME/.local"            # install library and header
PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig" pkg-config --cflags --libs memoman
```

Memoman builds with GCC, Clang, and MSVC. Configure alignment and heap layout with
`MEMOMAN_ALIGN`, `MEMOMAN_SL_LOG2`, and `MEMOMAN_MAX_BLOCK_LOG2`.

## Is It a Fit?

- **Good fit:** embedded firmware, game subsystems, and C applications with a fixed arena and variable-sized allocations.
- **Poor fit:** shared multithreaded heaps without caller-side locking, or heaps that need to grow from the OS.

## API Contract

- The caller owns the control memory and pools; their base addresses must be `sizeof(size_t)`-aligned.
- `mm_malloc(mm, 0)` returns `NULL`. `mm_realloc(mm, NULL, n)` allocates; `mm_realloc(mm, p, 0)` frees.
- `mm_realloc` preserves the original allocation on failure. A moved allocation has base alignment only.
- `mm_memalign` requires a power-of-two alignment below the configured block limit.
- A request can fail if a fitting block is deeper in its size-class list.
- An allocator can manage multiple discontiguous pools; a pool must be empty before it can be removed.
- Pointers passed to `mm_free`, `mm_realloc`, or `mm_block_size` must be live allocations from the same allocator; other pointers are undefined behavior.
- `mm_validate*` returns 1 when valid; `mm_check*` returns 0. `mm_walk_pool` reports block span, possibly with alignment padding.

See [`src/memoman.h`](src/memoman.h) for all API details.

## Performance

The benchmark compares Memoman with Conte TLSF, RLSF, O1Heap, and system allocators. Results depend
on workload and configuration; there is no universal winner. Compare throughput, memory capacity,
latency tails, and code size:

- [Natural alignment](docs/bench/time_natural.svg) · [Mixed alignment](docs/bench/time_mixed.svg) · [Alignment](docs/bench/align.svg)
- [Capacity](docs/bench/capacity.svg) · [Latency tails](docs/bench/tail.svg) · [Code size](docs/bench/size.svg)
- [Benchmark method and limits](docs/tlsf-benchmark-plan.md) · [CI history](https://tylerguest.github.io/memoman/)

## Diagnostics and Examples

```sh
make examples
make raylib-arena-game
make memoman-lab
make raylib-room-stream-bench RUNS=20
```

The **Memory Lab** is a desktop visual stress test; the room benchmark replays the same workload
against five allocator backends. Export and replay a saved trace with:

```sh
TRACE_EXPORT=build/traces/room RUNS=1 make raylib-room-stream-bench
build/raylib-room-stream/raylib_room_stream_benchmark --replay-trace build/traces/room.campaign.jsonl
```

The current trace covers natural-alignment allocation and free calls, not general application capture
or `realloc`. See [Memory Lab scope](docs/memoman-lab.md) and the [Raylib benchmark plan](docs/raylib-game-plan.md).

## More

- [API reference](src/memoman.h)
- [Roadmap](ROADMAP.md)
- [Change history](CHANGELOG.md)
- [License](LICENSE)
