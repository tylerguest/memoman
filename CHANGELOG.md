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
- Each pool spends 2 words on a header: `mm_pool_overhead()` is 4 words (32 B on 64-bit).

Fixes and improvements:

- No global state. Pools are tracked in a list inside the allocator's own memory, so dropping or
  re-creating an arena without `mm_destroy` is safe, separate instances can be used from separate threads,
  and there is no limit on the number of pools (was 32). `mm_destroy` does nothing.
- The control structure is 1,528 B smaller (6,544 B on 64-bit).
- `mm_validate` uses 56 B of stack (was ~13 KB).
- Pools whose block would exceed `mm_block_size_max()` are rejected (they corrupted the control structure).
- `mm_memalign` rejects sizes and alignments near `SIZE_MAX` (they returned a corrupt block).
