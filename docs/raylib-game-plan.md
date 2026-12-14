# Raylib game allocator demonstration plan

## Purpose

Build a small, playable Raylib game that demonstrates Memoman in an actual game loop. The game should create the kind of allocation lifetimes that can plausibly benefit from a bounded allocator: long-lived level data alongside frequently created and destroyed gameplay objects, plus complete level teardown and reload.

This is an integration demonstration and measurement harness, not a promise that Memoman makes every Raylib game faster. Keep the existing headless benchmarks for repeatable allocator comparisons and use this game to show the workflow and results in context.

## Game concept: compact metroidvania

Make a compact side-scrolling exploration game with four connected rooms. The player runs, jumps, and attacks simple enemies. Finding a relic unlocks a dash and opens a route that was previously sealed. Rooms can be revisited; collected relics and defeated enemies stay persistent while their room resources are unloaded and loaded again.

Use geometric platform art and separate authored room files containing platform geometry, enemy placements, and collectibles. Each room also references a real Raylib PNG fixture with a different decoded size. Loading a room reads the level and image files, decodes the image, copies retained CPU pixels into the selected allocator, builds tile and collision grids, and then releases the prior room. Raylib decoder scratch allocations use libc in both modes; GPU texture memory remains outside the allocator comparison.

Keep the player, unlocked abilities, and cleared-enemy flags alive while room data changes. Show the current room, ability state, and level-memory usage in a small HUD.

## Memory behavior to exercise

- Keep player state, unlocked relics, and cleared-enemy flags alive for the full session.
- Allocate the current room's source bytes, parsed platform/object arrays, tile/collision grids, and retained decoded PNG pixels from the selected allocator.
- Allocate the destination room while the old room remains live, then release the old room after the new one loads successfully.
- Revisit rooms to verify persistent world state survives resource unload and reload.
- Use small fixed arrays for short-lived visual effects; do not allocate an enemy or effect on every update.

Use Memoman for explicit game-owned CPU allocations through Raylib's `MemAlloc`, `MemRealloc`, and `MemFree` API. Keep window creation, graphics-driver allocations, and Raylib's persistent platform state on the system allocator in the first version. This clearly scopes the claim to gameplay memory and avoids changing Raylib's startup and shutdown ownership paths.

If the game later opts into Raylib-wide `RL_MALLOC` hooks, treat that as a separate integration experiment. Do not mix Raylib internals and game allocations in one arena until hook ownership and shutdown order are verified.

## Comparison design

Build the same game and deterministic scenario in two modes:

1. **System allocator:** game allocation wrappers call the C library allocator.
2. **Memoman:** wrappers call one Memoman instance backed by a fixed-size caller-owned arena.

Only the allocator backend changes. Keep game code, Raylib revision, compiler, flags, screen size, frame schedule, random seed, and arena budget fixed. Alternate run order and use multiple runs. Use the same input script and check a final gameplay-state fingerprint so timing comparisons are only accepted when both modes did the same work.

Measure allocator-only work separately from total frame time. Total frame time includes drawing, driver, GPU, and presentation effects, so it is supporting context rather than direct allocator evidence. Run a fixed update-only/headless mode for stable allocator timing and a windowed playable mode for visual inspection.

## Results to record

Each run should emit one JSONL record with:

- Game revision, Raylib revision, compiler/build settings, resolution, fixed arena size, seed, and scripted frame count.
- Frame-time and allocator-section p50, p95, p99, and maximum values.
- Allocation and free counts; requested bytes; failures; and room source/parsed sizes.
- Peak live requested bytes while old and incoming rooms overlap, plus Memoman used-block bytes and remaining arena capacity.
- Per-room load/unload time, room transition count, enemy state, and persistent relic state.
- Matching traversal fingerprints, successful teardown, and Memoman validation status.

The dashboard should add a dedicated **Raylib game** section with HTML charts for frame latency, allocator latency, memory high-water values, and wave transitions. Add the game JSONL record to the existing local result loader and CI results only for deterministic headless runs. Keep windowed results local unless CI has a representative graphics environment.

## Milestones

### 1. Playable baseline

- Keep the playable game under `extras/games/`, with the existing external Raylib checkout/build setup.
- Implement movement, jumping, melee combat, an ability unlock, and room transitions.
- Use fixed-capacity arrays for short-lived actors; reserve the variable-size allocator workload for level resources.
- Keep level allocation behind one backend interface so the same game can use libc or Memoman.

The playable prototype is implemented in `extras/games/room_runner.c`, with authored room resources in
`extras/games/rooms/`. Each room loads a hash-pinned PNG from the external Raylib checkout. Build and launch it with `make raylib-arena-game`; use
`ALLOCATOR=system make raylib-arena-game` to switch to libc. Move with A/D or arrow keys, jump with
Space, attack with X, and use Shift to dash after finding the relic in room 1. The relic persists across
room loads and unlocks room 2's eastern exit. Memoman owns each room's source file buffer and parsed
platform/enemy/relic arrays, tile/collision grids, and retained decoded CPU pixels. The next room is fully read and allocated before the current room is freed;
killed enemies and the relic state persist outside the streamed room. Scripted benchmarking, detailed
cross-backend fingerprints, and dashboard result records are implemented by `make raylib-room-stream-bench`.
The benchmark runs three deterministic gate-check and room-revisit scenarios, rotates backend order, and
aggregates repeated runs across libc, Memoman, Conte TLSF, RLSF, and O1Heap. The four bounded allocators receive
the same fresh 16 MiB arena by default; libc remains an explicitly unbounded system reference. The headless
benchmark automatically runs campaign progression, repeated backtracking, and large-room churn scenarios;
no interactive play is needed. It records
requested and allocator-reported block peaks, capacities, failures, clean teardown, load/transition timing,
and allocator-call timing; the output is dashboard-loadable. The deterministic route also supplies a
game-owned allocation/free sequence that is replayed repeatedly in memory for allocator-only timings,
separate from file reads, image decoding, and room parsing. Replay emits allocation and free latency
percentiles independently, with the trace fingerprint and clock-pair overhead. Raylib's PNG
decoder scratch stays on libc, while the retained decoded pixel buffers are allocated by the tested backend.
The runner can export that captured event stream with `TRACE_EXPORT=build/traces/room RUNS=1 make raylib-room-stream-bench`;
it writes one versioned JSONL trace per scenario (schema v2). Events contain operation,
allocation ID, requested bytes, and the natural alignment required by `game_alloc`; the fingerprint hashes
canonical fixed-width little-endian fields. Export writes to a temporary file and renames it after a complete write.
Replay an exported file against all configured backends with
`build/raylib-room-stream/raylib_room_stream_benchmark --replay-trace build/traces/room.campaign.jsonl`;
an optional backend-order argument controls the starting order. The importer rejects incomplete, malformed, or
altered traces before initializing an allocator, and checks event order, IDs, balance, alignment, and fingerprint.
It accepts at most 32,768 events and reports the timing sample count and stride when it caps large traces.
This is file-backed replay of the existing Raylib workload, not yet a general application capture adapter.
The trace contains allocate/free events only; it does not exercise realloc or over-aligned requests. Trace
writing happens after capture and outside timed replay. For meaningful comparisons, keep the build, hardware,
and arena budget the same across replays.

The four decoded fixtures are Raylib's pinned `cyberpunk_street_background.png` (512×192 RGBA),
`tiles_diffuse.png` (512×512 RGBA), `parrots.png` (512×384 RGB), and `explosion.png` (1024×1024 RGBA).
Their source hashes are recorded in `bench/raylib/assets.sha256`; CI checks out Raylib commit
`1afdde72024e1baa55a7564c32ba140811d0188e`. Each room also allocates parsed platform/object lists,
a 32×18 tile layer, and a variable-resolution collision grid.

### 2. Memoman mode and lifecycle checks — initial version complete

- The fixed-arena backends are Memoman, pinned Conte TLSF, and pinned O1Heap; libc is the system reference.
- Every pool backend gets the same arena size and deterministic route, with allocator-specific validation.
- It releases level resources on restart, transition, and shutdown.
- The system mode uses the same level resource workload through libc.
- The headless route compares cross-backend fingerprints and validates after each transition.

### 3. Repeatable measurement — initial version complete

- Headless deterministic mode writes paired JSONL results.
- The route alternates backend order and reports room load/transition and allocator-only timings separately.
- Arena size, usable capacity, peak usage, and allocation failures are reported; pool backends do not silently fall back.
- `ARENA_MB=8` is a capacity stress case: O1Heap fails while a second large image is retained during room transition;
  use the default 16 MiB run for complete-route performance comparisons.
- The result record is supported by the dashboard's local loader and CI publishing.

### 4. Visual polish and dashboard

- Add a local windowed runner for manual play and visual checks.
- Add dashboard charts and concise methodology notes.
- Compare results against the existing Raylib allocation-heavy and fixed-pool controls to show where the game workload sits.

## Acceptance criteria

- The player can traverse all connected rooms, find the ability relic, and reach the relic-gated exit.
- All four backends produce the same room traversal and persistent world state in the default scripted run.
- Each pool allocator reports zero failures, validates after each run, and ends with all game allocations released.
- The benchmark prints the fixed arena budget and peak usage so capacity tradeoffs are visible.
- Dashboard records show allocator-only latency separately from total frame latency.
- Documentation describes exactly which allocations use Memoman and avoids claiming a general FPS improvement from one workload.

## Scope boundaries and follow-up

The first version uses geometric rendering, a single-threaded update loop, CPU-side game allocations, and an existing Raylib checkout. It does not measure texture upload, GPU memory, audio, multithreaded allocation, or whole-engine allocator replacement. Add those only if this small game reveals a concrete question that needs them.

The central result is whether Memoman can manage this game's bounded, mixed-lifetime gameplay allocations correctly and predictably, and what allocator-only costs it adds or removes. A frame-rate gain is a possible outcome to measure, not an acceptance assumption.
