# Memoman Memory Lab

The Memory Lab is a native Raylib diagnostic view over four allocator backends: the working Memoman
tree, pinned Conte TLSF, rlsf 0.2.3, and O1Heap 3.0.0. It runs the same generated operation stream
against four independent arenas so each backend sees the same requested sizes, alignments, allocation
IDs, frees, and reallocations. Each backend has a 1 MiB total budget. Memoman, Conte TLSF, and O1Heap
keep their control data inside the arena; rlsf's external control size is deducted before its pool is
initialized.

UI text comes from Pango/Cairo font outlines at the requested on-screen size; Raylib composites the
result with the rest of the interface. It does not use Raylib's fixed-size bitmap font atlases. The
`tests/test_memoman_lab_text_renderer.sh` regression check protects that renderer path.

## What it checks

- Returned pointer alignment when the adapter promises to honor the request. Shared profiles use
  16-byte alignment; profile 3 tests over-alignment separately and counts O1Heap's unsupported cases
  as capability misses rather than allocator corruption.
- Whether each backend can satisfy the shared request stream within the fixed budget, including
  allocation failures and the live requested-byte count.
- Sampled payload patterns before frees and after realloc emulation, to expose overwritten contents
  as blocks are reused.
- Structural checks after each operation while validation is enabled: `mm_validate` for Memoman,
  `tlsf_check`/`tlsf_check_pool` for Conte TLSF, and `o1heapDoInvariantsHold` for O1Heap. rlsf has no
  structural-check API in the pinned bridge, so it is marked unavailable; its payload and request
  outcomes are still tracked.
- Memoman's address-ordered occupancy heatmap, free bytes, largest free block, and `mm_validate`
  result after every operation when validation is enabled. The largest-free/free ratio approaches
  1 when free space is less fragmented; heatmap bins can combine several physical blocks.
- A focused fragmentation sequence: allocate 1,880 blocks of 492 bytes, free alternating IDs, try a
  96 KiB, 16-byte-aligned allocation, free the remaining IDs, then retry the same request. The probe
  is below the pinned rlsf configuration's maximum single-block size. The report records setup misses,
  probe OOM/alignment outcome, and recovery OOM/alignment outcome separately for every backend.
- A cross-backend boundary and alignment gauntlet. Shared workloads use 16-byte alignment; stronger
  alignment requests are isolated as capability checks, so an allocator limitation is not labeled
  structural corruption.
- Rolling operation latency for allocations, free calls, and the lab's realloc emulation.

Realloc is implemented as allocate-copy-free for every backend because the shared benchmark adapter
does not expose a common realloc function. The latency series combines allocation and realloc calls;
it does not claim to measure Memoman's native in-place `mm_realloc` path. Conte TLSF, rlsf, and O1Heap
do not expose the same pool-walk diagnostics through the adapter, so only Memoman gets a physical
block map and largest-free-block measurement. The comparison panel reports requested bytes for every
backend, not allocator-consumed bytes.

For Memoman, the 96 KiB probe is classified as fragmentation-limited only when measured free bytes
are at least 96 KiB and the largest free block is smaller than 96 KiB. The other adapters report
whether the shared probe failed and whether it succeeded after release; their current adapters do not
expose exact total-free and largest-free values. The JSON keeps `allocator_correct` and
`workload_complete` independent from allocation failures, since the planned probe failure is an
expected stress result.

## Reading the live comparison

The operation driver generates each request once and applies it to each backend in a rotating order.
An allocation ID remains in the trace even if one backend fails; later operations for that ID are
skipped only for that backend. This preserves the shared trace while showing how each allocator's
state changes after capacity diverges.

The rolling p50 values are live diagnostics. They include timer overhead, and the UI is not a quiet,
pinned benchmark. Use `make bench-compare` and the paired benchmark protocol for performance claims.
The lab is intended to expose candidate issues and reproducible traces; it does not establish that
Memoman is faster than a competitor by itself.

## Turning a result into an allocator change

Treat each lab run as a reproducer. Keep the seed, profile, trace hash, budget, service result, and
integrity result together. If a trace shows capacity misses, compare those against Memoman's pool-walk
classification and live shape data; do not infer fragmentation from OOM alone. Then isolate the
suspected allocator path with `make tlsf-path-bench` and `make bench-compare` before changing search,
split, coalescing, alignment, or realloc logic. The paired benchmarks and existing path-edge fixtures
can show whether a change actually improved the implicated path without shifting the workload or
introducing a correctness regression. Keep the original lab seed as a regression reproducer after a
fix. A higher success count or lower live UI timing in one run is a clue, not a performance claim.

The game-frame, scene-stream, 64 KiB packet-queue, and 128 KiB document-store traces are separate
target workloads. Use the frame trace for mixed game-loop lifetimes, scene streaming for resident
assets plus repeated scene load/unload, the packet queue for tight-budget FIFO pressure with persistent
connections, and the document store for record churn, exact-growth strings, doubling arrays, and
replaceable buffers. Passing any one does not imply general allocator superiority. The scene stream
models scene unload as freeing an allocation group because the common adapter does not expose
allocator-specific pool lifecycle. Game-frame and document-store reallocations use allocate-copy-free
because that is the shared adapter contract.

## Reproducing a run

```sh
make memoman-lab
build/memoman-lab/memoman_lab --profile 2 --seed 0x4d454d4f --steps 5000
```

Profiles are `0` particle churn, `1` size spectrum, `2` the fragmentation sequence, and `3` the
boundary/alignment gauntlet. `--steps`
sets the operation budget; profile 2 stops early once its full sequence completes. The Export button or `E` writes
`memoman-lab-run.json` in the current working directory. It includes backend versions, counters,
latency summaries, the seed/profile/step replay command, and the final 128 operations (a recent tail,
not the complete trace).

`make memoman-lab-frame` runs a separate four-backend game-frame trace based on `examples/frame_loop.c`.
It models long-lived entities, short-lived frame allocations, and a growable command buffer. The same
seed is replayed against each 4 MiB budget; output separates integrity, request service, and peak
requested bytes and includes latency distributions. Realloc uses the shared allocate-copy-free adapter
path, so these results describe the workload rather than native realloc performance.

`make memoman-lab-mcu-queue` replays a deterministic 200,000-operation packet queue against all four
backends with a fixed 64 KiB budget. It combines a bounded FIFO of short-lived packets with pinned,
longer-lived connection buffers, checks every live payload before release, and periodically runs
available structural validators. OOMs are reported as service misses, separately from allocator
integrity; Memoman additionally classifies failures using measured free-space shape. This is an
embedded-capacity diagnostic, not a latency leaderboard. Shared alignment is `2*sizeof(void*)` so it
matches O1Heap's natural guarantee on both 32-bit and 64-bit builds. Set `SEED` for a one-off replay.

Run `make memoman-lab-mcu-queue-campaign` to record repeated seeds and runs with binary hash, source,
host, and raw per-backend results. Set `SEEDS`, `RUNS`, `WARMUPS`, or `QUEUE_OUTPUT` to change the
campaign. It is separate from the 4 MiB game trace because the two workloads answer different
questions: tight-budget capacity behavior versus a game frame's mixed lifetimes.

`make memoman-lab-scene-stream` replays eight scenes with resident assets, 96 scene objects, and 120
frames of short-lived scratch and command buffers per scene. It records the shared trace hash,
allocation/free latency distributions, frame context, integrity, and request service for the same
4 MiB budget. `BACKEND_ORDER=0..3` rotates which allocator runs first. Scene transitions release
each scene's allocation group while keeping shared assets resident; they do not call native pool
add/remove APIs. `make memoman-lab-scene-campaign` rotates backend order across repeated runs and
writes JSONL to `build/memoman-lab-scene-campaign.jsonl` by default.

`make memoman-lab-doc-store` runs a seeded 100,000-operation mixed record store with a 128 KiB
budget. It checks string/array/buffer contents before mutation and deletion, models geometric array
growth and exact string growth, and reports expected service OOM separately from corruption.
`BACKEND_ORDER=0..3` rotates execution order. It deliberately omits the example's optional 64-byte
SIMD alignment, uses O1Heap-compatible natural alignment (`2*sizeof(void*)`), and does not measure
native realloc latency; these differences are included in the JSON result. Use
`make memoman-lab-doc-store-campaign` to save repeated seeded runs.

`make memoman-lab` builds pinned TLSF and O1Heap sources, the locked rlsf C ABI bridge, and requires
Pango/Cairo development packages for text rendering. It uses the Raylib checkout in `../raylib`
unless `RAYLIB_DIR` overrides it.

Use `--self-test` to run the seeded workload without opening a window. It prints one JSON result with
the seed, requested and executed steps, allocator correctness, workload completion, per-backend
structural-check coverage, capacity/alignment/data counters, and fragmentation probe/recovery results.
It returns a failing exit status when a structural invariant, payload, supported-alignment, harness,
or workload-completion check fails. Unsupported alignment misses and expected capacity failures are
reported separately from allocator correctness; harness tracking exhaustion is separate too.

For repeatability across profiles, seeds, and process repetitions, run:

```sh
make memoman-lab-campaign
```

The campaign builds the lab and writes `build/memoman-lab-campaign.jsonl` with binary hash, source
revision, host metadata, and every headless result. Defaults are five runs for each of four seeds and
profiles 0–3, after one discarded warmup per profile. Override `PROFILES`, `SEEDS`, `RUNS`, `WARMUPS`,
`STEPS`, or `OUTPUT` on the make command line. Its process wall time includes startup and is not
allocator latency; use `make tlsf-bench` or `make bench-compare` for controlled performance
measurements.

Run the game-frame workload campaign with `make memoman-lab-frame-campaign`. It builds the lab, runs
multiple seeds and repetitions, rotates backend order, and writes raw JSONL to
`build/memoman-lab-frame-campaign.jsonl`. Set `SEEDS`, `RUNS`, `WARMUPS`, or `FRAME_OUTPUT` to change
it. The per-operation timings are now order-balanced within each seed, but still exploratory because
host noise and workload scope remain; they check real-workload behavior and regressions, not allocator
superiority. `make memoman-lab-frame BACKEND_ORDER=3` runs one seed with O1Heap first.
