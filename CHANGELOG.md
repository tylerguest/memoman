# Changelog

memoman follows [semantic versioning](https://semver.org/); before 1.0 a minor version may break the API.
The version is in `src/memoman.h` (`MEMOMAN_VERSION`).

## 0.1.0 (unreleased)

First versioned release.

Breaking changes:

- Handle types are `mm_t` (allocator) and `mm_pool_t` (pool), replacing `tlsf_t` and `pool_t`, which clashed
  with other TLSF headers. They are typed, so passing a pool where an allocator is expected no longer compiles.
- `mm_remove_pool` returns `int`: 1 if the pool was removed, 0 if it has live allocations or isn't one of the
  allocator's pools.
- `mm_reset` returns `void` and drops every allocation, live or not. It used to refuse while anything was live.
- `mm_init_in_place` is removed; use `mm_create_with_pool`.
- `mm_walk_pool` with a NULL walker does nothing (it used to print in `DEBUG_OUTPUT` builds).
- Each pool spends a 2-word header and up to an alignment unit: `mm_pool_overhead()` is 40 B on 64-bit, 20 B on
  32-bit.
- `mm_malloc` results are aligned to 2 words (16 B on 64-bit, like `max_align_t`) and `mm_align_size()`
  returns that. Block sizes step by 16 B on 64-bit, so small requests can use up to 8 B more.
- `mm_memalign` with an alignment above `mm_align_size()` pads inside the block instead of splitting off a
  free gap block: faster and smaller code, but up to `align` - 16 bytes of padding per allocation.
- `mm_block_size_max()` is the largest request that can succeed (it was the size-class limit, which no request
  reached).

Fixes and improvements:

- `mm_add_pool` rejects ranges that overlap the allocator’s control buffer.

- Smaller and slightly faster: init + allocate + free link to 1,891 B on x86-64 (was 2,131) and 1,689 B on
  wasm32 (was 2,617). Small helpers are always inlined, so `-Os` builds are as fast as `-O2` (they ran ~50%
  slower).
- No global state. Pools are tracked in a list inside the allocator's own memory, so dropping or
  re-creating an arena without `mm_destroy` is safe, separate instances can be used from separate threads,
  and there is no limit on the number of pools (was 32). `mm_destroy` does nothing.
- The control structure is 1,784 B smaller (6,288 B on 64-bit).
- `mm_validate` uses 56 B of stack (was ~13 KB).
- Pools whose block would exceed `mm_block_size_max()` are rejected (they corrupted the control structure).
- `mm_memalign` rejects sizes and alignments near `SIZE_MAX` (they returned a corrupt block).
- A request no longer fails while the first free block of its own size class is big enough (good fit used to
  skip that class): the confirmed case, one 5,168-byte free block and `mm_malloc(5168)`, succeeds.
- `make lib` and `make install` (static library, header, pkg-config file). Builds with MSVC, and with
  other C99 compilers through portable bit scans; clang `-Wall -Werror` no longer rejects `memoman.c`.
- Pools may have any size (the end is rounded down to the alignment); only the start must be word-aligned.
- Compile-time layout options `MEMOMAN_ALIGN`, `MEMOMAN_SL_LOG2` and `MEMOMAN_MAX_BLOCK_LOG2`. For a 64 KiB
  heap the control structure shrinks from 6,288 B to 1,232 B.
