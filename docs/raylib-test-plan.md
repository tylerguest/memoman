# Raylib allocator test plan

## Goal

Find out whether Memoman can serve real, variable-lifetime CPU allocations in a small game-style asset streaming workload. This is an integration experiment, not a claim that Memoman should replace an entire engine's allocator.

## Scope

- Use the Raylib checkout at `../raylib` as an external dependency; do not vendor or modify Raylib.
- Build Raylib from source with its `RL_MALLOC`, `RL_CALLOC`, `RL_REALLOC`, and `RL_FREE` hooks mapped to a small adapter.
- Run the workload synchronously on one thread. Raylib's hooked allocations use one Memoman instance backed by a fixed, caller-owned arena.
- Limit conclusions to CPU allocations that pass through those hooks. GPU/driver memory and allocations outside the hooks are out of scope.
- The initial test covers two headless CPU workloads: Raylib image decoding and an app-side game loop using Raylib's public memory functions. It avoids `InitWindow`, `LoadTexture`, and GPU resources so graphics drivers and display setup cannot dominate the allocator result. A rendered asset-streaming demo can follow if these CPU tests are informative.

## Workload

Make a small benchmark that uses Raylib's CPU-side `LoadImageFromMemory` / `UnloadImage` lifecycle:

1. Read the four PNG fixtures below into ordinary `malloc` buffers before measurement. Keep those compressed input buffers alive and identical for both allocator variants; input-file I/O is not part of this test.
2. Decode a stable subset with `LoadImageFromMemory` and keep the resulting `Image` pixel buffers live.
3. Repeatedly decode another subset, keep the `Image`s live briefly, then call `UnloadImage`. Vary image dimensions and replacement order while the stable subset remains allocated.
4. Unload the stable images and release the fixture buffers after measurement.

Use these four existing Raylib fixtures (paths relative to the Raylib checkout):

| Fixture | Dimensions / format | Compressed bytes | SHA-256 |
| --- | --- | ---: | --- |
| `examples/textures/resources/raylib_logo.png` | 256×256 RGB | 3,672 | `ebc16efe9fed95213be6fd5e667144335ee60288e3f67bfa91c8bb855b53c92b` |
| `examples/shaders/resources/tiles_diffuse.png` | 512×512 RGBA | 540,633 | `4e08dab88184d9caa272e501d5b0c5806641895c42e728111c19402d5d0c2c75` |
| `examples/textures/textures_image_kernel.png` | 800×450 RGBA | 1,053,394 | `64ba1c5128dd5f068192347ccbc5ab63a4899fe8eb757880bec779bc2a9a45e1` |
| `examples/shaders/resources/old_car_d.png` | 1024×1024 RGBA | 1,684,886 | `5e9d0a80135783711b08ef1f870d4d97df0ae6913daac488e300d50516fc1494` |

Keep the logo and tiles image decoded as stable allocations. Stream the 800×450 and 1024×1024 images, plus replacement logo/tiles images, while the stable pair remains live. This gives the workload several live sizes and nontrivial holes to reuse. The input hashes pin the fixtures; the Raylib source revision is recorded separately. `LoadImageFromMemory` exercises Raylib's decoder and CPU allocations without a window or graphics context. Do not include `LoadTexture`, model loading, rendering, or GPU work in this first comparison; those can be separate follow-up experiments.

The second workload uses Raylib's public `MemAlloc`, `MemRealloc`, and `MemFree` functions as a game loop would. Across 600 deterministic frames it keeps variable-size entity payloads alive for varying lifetimes, creates and refills frame scratch buffers around holes, and grows a command buffer with `MemRealloc`. Entity tables, random state, and timing metadata stay in fixed arrays so they do not bypass the Raylib allocator hooks. This tests app-side allocation patterns without claiming to simulate a complete game engine.

## Comparison

Build two otherwise identical variants from the same Raylib revision and workload:

- **Baseline:** the adapter forwards to the C library allocator.
- **Memoman:** the adapter forwards to one Memoman instance and a fixed arena.

Use the same Raylib commit, compiler, optimization flags, Raylib build options, compressed input buffers, cycle order, and number of repetitions. Both variants use the same adapter; only the allocator backend changes. The tracked profile pass serves as preconditioning and verifies ownership; then run the timed variants three times each, alternating their order. The cycle schedule is fixed, so no random seed is needed. The enclosing dashboard run records the Memoman commit, compiler, and runner; the Raylib result records Raylib's commit and arena size.

The benchmark source lives in `bench/raylib/`. Run it locally with `RAYLIB_DIR=../raylib make raylib-bench`. The regular `scripts/run_examples.sh` run also includes it when `RAYLIB_DIR` is set. CI checks out the pinned Raylib revision `1afdde72024e1baa55a7564c32ba140811d0188e`, runs both workloads, and publishes their JSON records alongside the existing examples. The dashboard's Raylib section charts image decode/unload time, game-loop time per frame, peak live request bytes against Memoman's used block bytes, allocator calls, and realloc movement.

## Measurements

Collect allocator call and workload-level results:

- Allocation, reallocation, and free call counts, total requested bytes, maximum request, and allocation failures.
- Peak live requested bytes and peak used Memoman block bytes from the tracked profiling pass. The dashboard shows these side by side; the Memoman figure is not total arena consumption and excludes the control structure, while the requested-byte figure does not estimate system allocator residency.
- Median decode and unload time across the three timed passes.
- Median game-loop time per frame, plus realloc in-place/moved counts, across the three timed passes.
- Memoman validation and a check that the arena ends as one free block with no used blocks.
- Whether all tracked allocations are released and all images produce matching sampled fingerprints.

The harness runs one tracked profiling pass per backend to measure peak live requested bytes and verify ownership, then takes the median of three timed passes per backend with pointer tracking disabled. The timed passes still count hook calls, but avoid the pointer-table work used for peak-memory accounting. The three timing passes alternate which allocator runs first. Report decode and unload time separately; these timings include the Raylib allocator-hook calls but not file I/O or pixel fingerprinting.

## Adapter requirements

- Implement the four Raylib hook behaviors with matching allocation/free ownership. `calloc` must check multiplication overflow and zero memory; `realloc` must preserve the old contents and leave the original allocation live on failure. Handle `realloc(NULL, size)` and `realloc(ptr, 0)` consistently with the C allocator contract.
- Initialize the Memoman arena before the first hooked allocation and keep it alive until all images have been unloaded and the final Raylib call is complete.
- Do not allocate, print, or grow dynamic telemetry buffers from inside the allocator hooks. Use fixed-size counters/buffers and report overflow of telemetry explicitly.
- Treat an unexpected allocation failure as a workload failure, not a timing sample.
- Validate Memoman after each pass, outside the timed image operations. Do not use one Memoman instance concurrently; the allocator is not thread-safe.

## First milestone

Before performance comparisons, build the Raylib integration and run both the fixed 40-cycle image workload and the 600-frame app-side loop with both adapters. Confirm that the hooks are actually called, allocations are freed by the matching backend, decoded image dimensions and sampled fingerprints match, the scene loop's data fingerprint matches, and Memoman validates with an empty arena after each pass. Use observed peak usage to check the fixed arena has adequate headroom.

## Rendered desktop benchmark

The CPU-only target above remains the repeatable check for image decoding and allocator correctness. For a real rendering path on a local desktop, run `RAYLIB_DIR=../raylib FRAMES=3000 RUNS=5 make raylib-windowed-bench`. This builds Raylib's Desktop/GLFW platform and opens a 1280×720 window for each paired run. A deterministic 768-particle scene is drawn while each frame performs a varying-size `MemAlloc`/`MemRealloc`/`MemFree` sequence. The system and Memoman variants use the same scene and operation sequence; allocator order is varied by process ID. Each pair emits one JSONL record to stdout and `build/raylib-windowed/latest.jsonl`, with Raylib revision and CPU model metadata.

The record reports p50/p95/p99/max for both whole rendered frame time and the allocator-only section, plus call counts, failures, and a workload hash. Both variants must have matching hashes and zero failures. `InitWindow` and `CloseWindow` stay on the system allocator because Raylib owns persistent window/context allocations across both measured passes. Memoman's arena is validated after its app-side allocations are released. For a dashboard view, load the generated JSONL using **Load local run** in `dashboard/index.html`; the charts distinguish frame latency from allocation-section latency.

This is a local measurement, not a CI performance gate: hosted CI has no representative display/GPU, and software rendering would confound allocator comparisons. Rendered frame tails include driver, GPU, and presentation variability; the allocator-only percentiles are the direct measure of allocator work. The current scene intentionally creates app-side allocation pressure and does not establish that an arbitrary Raylib game will benefit.

### `shapes_simple_particles` control

Run `RAYLIB_DIR=../raylib FRAMES=3000 RUNS=5 make raylib-simple-particles-bench`. This adapts Raylib's official `examples/shapes/shapes_simple_particles.c`: the same 3,000-entry circular particle pool, water/smoke/fire update and draw routines, and a deterministic four-particle-per-frame schedule. Particle type rotates every 450 frames so all three update paths are exercised. The only hooked allocation is the zero-initialized particle pool before gameplay; each measured frame performs no particle allocations. This is a useful fixed-pool control, not a workload expected to show allocator-driven frame gains. Results go to `build/raylib-windowed/simple-particles.jsonl`; load that file in the dashboard. The record checks equal particle-state fingerprints, pool release, and Memoman validation.

## Decision

Keep the three Raylib measurements distinct: image decoding is a library resource path, the generated scene is a controlled allocation-heavy app workload, and `shapes_simple_particles` is a rendered fixed-pool control. The fixed-pool sample is not expected to improve frame time because it allocates only at startup. Do not present whole-app frame rate as allocator evidence unless allocator work is material to the measured frame path.

## Known limits

- The headless result represents one Raylib build, image decoder path, fixture set, and synthetic-but-deterministic app-side frame schedule. The separate rendered benchmark adds a controlled local GPU path but does not prove that Memoman is suitable as a whole-game allocator.
- Raylib's allocator hooks do not imply that graphics drivers or every external library allocation uses the same allocator.
- A fixed arena may fail due to capacity even when the system allocator succeeds; report arena size and failure behavior alongside speed.
- The headless workloads do not cover allocations made during window or graphics initialization; the windowed comparisons keep those persistent allocations on the system allocator.
