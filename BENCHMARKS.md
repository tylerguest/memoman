# Benchmarks

This document records the benchmark methodology and results for memoman.
Every claim below is reproducible from this repository with the commands given.

## Environment

- CPU: AMD Ryzen 7 3800X (8 cores / 16 threads)
- OS: Ubuntu (GLIBC 2.43)
- Compiler: GCC 15.2.0
- All runs pinned to a single CPU (`taskset -c N`) to reduce scheduling noise.
- NOTE: the measurement machine is a shared desktop (X/Web browser, editor,
  and other workloads running concurrently). Load varies between runs, so
  treat absolute throughput as order-of-magnitude and trust the **relative
  memoman-vs-glibc** comparison and its measured dispersion.

## Builds

| Target | Flags | Notes |
| --- | --- | --- |
| `benchmark` (`make benchmark`) | `-Wall -Wextra -std=c99 -Isrc -O3 -DNDEBUG` | unit tests + `benchmark_suite` |
| WCET latency (`make wcet`) | `-Wall -Wextra -std=c99 -Isrc -O3 -flto -DNDEBUG` | memoman and Conte TLSF built with identical flags |
| Soak comparison | `-Wall -Wextra -std=c99 -Isrc -O3 -DNDEBUG` | `tests/test_soak.c` |

## Workloads

### 1. Latency (WCET benchmark) — `extras/wcet_benchmark.c`

- 100,000 samples per round, 5 rounds, 1,000 warmup ops per case.
- Each sample times a single operation against a freshly reset 1 MiB pool
  with `clock_gettime(CLOCK_MONOTONIC_RAW)`.
- Cases: worst-case malloc split, small malloc, two-sided coalescing free,
  no-coalesce free, memalign(64), in-place realloc grow, realloc move.
- Timer overhead is measured separately (p50/p99).
- memoman and Conte TLSF 3.1 run in the same binary with identical flags.

```sh
make wcet
./extras/bin/wcet_benchmark
```

### 2. Throughput, random churn — `tests/benchmark_suite.c`

- 1,000,000 iterations over 10,000 live slots; each step either frees an
  occupied slot or allocates a uniformly random size in 1..4096 bytes
  (`srand(42)`, deterministic).
- memoman runs against a preallocated 1 GiB pool (caller-owned memory is a
  design constraint; glibc allocates from the OS heap on demand).
- Single-threaded; both backends run in the same process.

```sh
make benchmark
taskset -c 5 ./tests/bin/benchmark_suite   # repeat N times; results below are median of 5 runs
```

### 3. Soak comparison — `tests/test_soak.c`, time mode

- 30 seconds per backend, 512 live slots, operations are malloc / free /
  realloc / memalign chosen by an xorshift RNG; request sizes drawn from a
  table up to 64 KiB; allocator state validated every 4096 operations.
- Randomized stress phases (memalign torture 20,000 ops + memalign churn
  8,000 ops) run before the timed phase.
- Comparison methodology (`benchmarks/compare_glibc.sh`):
  - each backend runs in its own process, pinned to one CPU;
  - execution order alternates each round (memoman first, then glibc);
  - throughput is median ops/s across N rounds;
  - dispersion (min/max/range/stddev) is reported so a headline
    difference can be checked against run-to-run noise.

```sh
ROUNDS=5 SOAK_SECONDS=30 CPU=5 ./benchmarks/compare_glibc.sh
```

## Results

### Latency (WCET)

Measured p50 / p99 in nanoseconds; timer overhead is p50=20 / p99=30 ns.
p99 values are scheduler-sensitive on a shared machine.

| Operation | memoman p50 | memoman p99 | Conte p50 | Conte p99 |
| --- | ---: | ---: | ---: | ---: |
| malloc_small (64 B) | 30 | 40 | 30 | 40 |
| malloc_worst (split) | 30 | 40 | 30 | 40 |
| free, two-sided coalesce | 30 | 40 | 30 | 40 |
| memalign(64, 256) | 30 | 50 | 30 | 50 |
| realloc grow in place | 30 | 40 | 30 | 40 |
| realloc move | 40 | 60 | 40 | 60 |

Latency is within ~1.5x of the measured timer resolution; treat these as
upper bounds on sub-10ns-style operations, and the memoman-vs-Conte numbers
as parity.

### Throughput (benchmark_suite, 5 pinned runs)

Median ops/s over 5 runs pinned to one CPU (`taskset -c 5`), single-threaded.
Random-churn row re-measured 2026-12-01 (same machine, GCC 15.2.0, GLIBC 2.43);
the earlier table had a transcription error in its range.

| Workload | memoman | glibc malloc | memoman vs glibc |
| --- | ---: | ---: | ---: |
| Random churn (1M, 1..4096 B) | 22,558,147 | 17,434,641 | +29.4% |
| — range across runs | 22,377,856–22,743,340 | 16,823,177–17,672,207 | gap ≫ noise |

Bulk alloc/free and binary-tree workloads from the same suite:

| Workload | memoman | glibc malloc |
| --- | ---: | ---: |
| Bulk alloc/free (1M × 128 B) | ~19.4M ops/s | ~22.6M ops/s |
| Binary tree (65,535 nodes) | ~85.4M ops/s | ~71.3M ops/s |

### Soak comparison (5 rounds × 30 s, pinned, alternating)

`ROUNDS=5 SOAK_SECONDS=30 CPU=5 ./benchmarks/compare_glibc.sh`

Backends run in separate processes pinned to one CPU, alternating which
backend goes first each round. Median ops/s across 5 rounds:

| Backend | median | min | max | range | stddev |
| --- | ---: | ---: | ---: | ---: | ---: |
| memoman | 7,687,355 | 7,497,953 | 7,704,257 | 206,304 | 86,784 |
| glibc malloc | 7,197,575 | 7,114,840 | 7,264,393 | 149,553 | 53,846 |

Median difference: **memoman +6.8% vs glibc malloc**.
The gap (489,780 ops/s) exceeds the combined run-to-run half-ranges
(103,152 + 74,776 = 177,928), so the result is stable rather than noise.

## Caveats

- The shared desktop means absolute numbers vary run to run; dispersion is
  reported for this reason.
- memoman uses a preallocated, caller-owned pool; glibc uses the OS heap.
  The comparison is apples-to-oranges by design (that is the allocator's
  contract), so it is not a claim that memoman is "generally faster".
- Tail latency (max) is scheduler-sensitive and not quoted.