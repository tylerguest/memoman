# memoman Roadmap

## Free Speed

- **Free speed pass**: make `mm_free` closer to Conte TLSF’s strategy under the TLSF trusted-pointer contract.
  - **Default fast path (Conte-style)**: convert user pointer directly to block, mark free, merge prev/next, and insert into the free list.
  - **Pool boundaries**: keep pool-safe coalescing in the single allocator mode.
    - non-NULL invalid pointers, stale pointers, interior pointers, and double frees are undefined behavior
    - use pool descriptors only for pool-boundary checks and live-allocation tracking
  - **Coalesce structure**:
    - follow Conte’s sequence: mark free → merge prev → merge next → insert
    - use `PREV_FREE`/`prev_phys` as the sole required invariants in release
    - reuse a single `block_next_safe` result; avoid repeated calls
  - **Validation explicit**: keep `mm_validate`/`mm_check` as diagnostic tools, not hot-path invalid-pointer defense
  - **Performance target**: add a microbench that reports p50/p99 `mm_free` vs Conte TLSF and gate on parity.
