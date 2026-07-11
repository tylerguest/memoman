# memoman Roadmap

## Free Speed

- **Free speed pass**: make `mm_free` closer to Conte TLSF’s strategy while keeping memoman’s always-on pool safety.
  - **Default fast path (Conte-style)**: resolve the user pointer once, mark free, merge prev/next, and insert into the free list with no redundant pool lookups.
  - **Pool boundaries**: keep pool-safe coalescing in the single allocator mode.
    - reject invalid pointers without mutating allocator state
    - use a per-pool range table sorted by start and binary-search for the pool once per free, then pass the pool descriptor into coalesce
  - **Coalesce structure**:
    - follow Conte’s sequence: mark free → merge prev → merge next → insert
    - use `PREV_FREE`/`prev_phys` as the sole required invariants in release
    - reuse a single `block_next_safe` result; avoid repeated calls
  - **Safety preserved**: keep pointer validation in the default allocator behavior and add tests to confirm
    - invalid pointer rejected
    - double free handled per config
  - **Performance target**: add a microbench that reports p50/p99 `mm_free` vs Conte TLSF and gate on parity.
