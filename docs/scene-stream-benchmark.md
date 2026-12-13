# Bounded scene-stream benchmark

## Goal

Exercise allocator behavior in a realistic game-style memory lifecycle: long-lived CPU assets stay resident while separately allocated scenes load, churn, unload, and release their entire pool. Compare Memoman with Matthew Conte's TLSF using the same pre-reserved memory budget and deterministic operation sequence.

This is a headless allocator workload, not a full game or a claim that allocator speed alone improves rendered FPS. The Raylib tests remain integration checks; this is the primary fixed-budget application workload.

## Workload

- Reserve 802,816 bytes total for each allocator: a 256 KiB persistent pool, a 512 KiB scene pool, and two 8 KiB control buffers. Each allocator only uses the bytes it needs in its equal-sized control reservations.
- Allocate 48 varied CPU-side asset buffers from the persistent pool and keep them live across all transitions.
- Run eight deterministic scene transitions. Each scene allocates 96 variable-sized, variably aligned objects, grows selected objects with `realloc`, frees a distributed subset, refills only some holes, and runs 120 frames.
- Each frame allocates and frees two transient command/scratch buffers while updating the live scene objects.
- At scene unload, release all scene objects, verify the scene pool is one free block, remove it, and attach the same memory for the next scene. The persistent allocator and its assets remain live.
- Verify matching state fingerprints, successful pool lifecycle, zero allocation failures, valid heaps, and empty pools at shutdown.

The persistent heap and scene heap are separate allocator instances. This keeps scene allocations inside the scene pool so the benchmark can safely remove that pool while assets remain resident. The benchmark tests pool lifecycle and isolation directly; it does not treat `mm_add_pool` as a mechanism for pinning allocations to a particular pool within one Memoman instance.

## Measurements

The JSONL records include frame p50/p95/p99/p99.9/max, the per-frame allocation section percentiles, scene load/unload and pool add/remove timing, peak requested and allocator block bytes, the worst observed largest-free/total-free ratio after churn, call counts, and the workload fingerprint. Timing fields are observations from this run and are excluded from deterministic commit-to-commit comparisons. Memory use, operation counts, and correctness metrics should remain deterministic for a fixed build.

## Run

```bash
make scene-stream-bench RUNS=5
```

The script fetches the pinned TLSF source if needed, builds both allocators with the same optimization flags, and alternates which allocator runs first across paired runs. Results are written to `build/scene-stream/latest.jsonl`; load that JSONL with **Load local benchmark** in `dashboard/index.html`.

CI runs three pairs and publishes the records to the dashboard. For repeatable local timing, pin the process to a quiet CPU if available. The workload intentionally keeps its arrays and telemetry outside the benchmark pools; that bookkeeping is fixed-size and identical between backends.

## Interpretation

The main comparison is frame and allocation-section tail latency under identical bounded memory, alongside scene reload success and fragmentation. The test may show Memoman using more or fewer block bytes than TLSF due to different block layouts. Do not interpret whole-frame deltas as a game-wide FPS prediction: the workload is headless and contains no rendering, graphics-driver memory, or third-party engine allocations.
