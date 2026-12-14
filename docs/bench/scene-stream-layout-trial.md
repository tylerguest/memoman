# Scene-stream layout trial

Five repeated runs compared three Memoman layouts against Conte TLSF on the same deterministic scene-stream workload. Each run uses the same 802,816-byte total reservation and verifies matching workload fingerprints with zero allocation failures. Ratios in the dashboard are the median within-run Memoman/TLSF latency; values below 1 mean Memoman was faster.

| Layout | Frame p50 | Frame p95 | Frame p99 | Allocation p99 | Scene load p50 | Memoman control bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Default (16 B, 16 classes) | 0.989 | 0.991 | 0.991 | 0.870 | 0.991 | 3,520 |
| 32 classes per tier | 0.993 | 0.998 | 1.014 | 0.900 | 0.991 | 6,336 |
| 32 B base alignment | 0.989 | 0.991 | 0.995 | 0.950 | 0.993 | 3,264 |

All three layouts passed correctness checks. Frame and transition differences are small, and the 32-class layout increases control storage substantially. These runs do not justify changing the default layout. The 32 B alignment result is also not a broad win: it improves this workload's allocation p99 slightly versus TLSF while using more peak block bytes than the default.

Raw JSONL from the run is retained locally under `build/scene-stream/{default,classes32,align32}.jsonl`. Reproduce with:

```bash
RUNS=5 RESULT_FILE=build/scene-stream/default.jsonl MEMOMAN_MAX_BLOCK_LOG2=20 MEMOMAN_SL_LOG2=4 scripts/run_scene_stream_benchmark.sh
RUNS=5 RESULT_FILE=build/scene-stream/classes32.jsonl MEMOMAN_MAX_BLOCK_LOG2=20 MEMOMAN_SL_LOG2=5 scripts/run_scene_stream_benchmark.sh
RUNS=5 RESULT_FILE=build/scene-stream/align32.jsonl MEMOMAN_MAX_BLOCK_LOG2=20 MEMOMAN_SL_LOG2=4 MEMOMAN_CFLAGS=-DMEMOMAN_ALIGN=32 scripts/run_scene_stream_benchmark.sh
```

The runner stores the selected Memoman alignment and class-count macros in every result row. Benchmark output is machine-specific; repeat on another host before treating small timing deltas as stable.

## Focused 32-byte profile check

I also repeated the existing paired stress experiment 12 times with `MEMOMAN_ALIGN=32`. This is a build profile that makes every Memoman allocation 32-byte aligned; it is useful only when that alignment demand matches the application.

| Metric | Default | `MEMOMAN_ALIGN=32` | Candidate faster |
| --- | ---: | ---: | ---: |
| Fixed 32 B pair cost (TSC ticks) | 100.81 | 76.66 | 12/12 pairs |
| Mixed pair cost (TSC ticks) | 96.24 | 76.50 | 11/12 pairs |
| Natural alignment pair cost (TSC ticks) | 78.07 | 78.02 | 7/12 pairs |
| Allocation p99 (TSC ticks) | 156 | 156 | 4/12 pairs |
| Allocation p99.9 (TSC ticks) | 234 | 195 | 9/12 pairs |

The fixed-32 result was also faster than rlsf (105.28 ticks) and Conte TLSF (168.62) in this fixture. O1Heap is excluded from the fixed-alignment comparison because its adapter does not honor requested alignment. Natural-alignment throughput was effectively unchanged. On single-call tails, both Memoman builds tied rlsf at p99 and p99.9 (156 and 195 ticks); the candidate improved against its default in 9/12 p99.9 pairs, by one 39-tick step in the median. That tail signal is suggestive, not a demonstrated advantage over rlsf.

The cost is capacity under mixed small requests. With the same 70 KiB total budget, randomized capacity fill for 1–64 B fell from 62.45% to 55.71%, though it remained above rlsf at 48.98%. For 1–256 B it fell from 87.42% to 83.26%, versus rlsf at 79.00%. The 256–1,023 B range fell from 95.39% to 93.99%. Linked `.text` was 1,699 B native and 1,551 B wasm, close to the default's 1,715 B and 1,554 B. The dashboard contains the complete capacity and footprint tables.

This makes `MEMOMAN_ALIGN=32` a plausible **optional profile for workloads dominated by 32-byte aligned allocations**, not a better general default. The headless scene-stream fixture did not show a meaningful overall win, so an application trace with frequent aligned asset data would be the next check before recommending that profile to game users. Raw paired results are in `build/align32-focused-ab/`.

Reproduce the paired scorecard, total-budget capacity run, and speed plus `-Oz -flto` code-size probes with `make align32-profile-bench CPU=2 RUNS=12`. The results go to `build/align32-profile-bench/`.

## Next experiment

Keep the default layout. The broad corrected scorecard still shows Memoman allocation p99 at 195 TSC ticks versus 156 for rlsf and 117 for O1Heap; scene-stream layout changes did not remove that gap. Use the existing allocation-path replay to identify which Memoman request/alignment paths dominate the tail, then test one path-level candidate at a time with paired runs. Track linked `.text` size alongside latency so a tail improvement does not hide a footprint regression. Do not infer a general real-time guarantee from the current TSC-quantized percentiles.
