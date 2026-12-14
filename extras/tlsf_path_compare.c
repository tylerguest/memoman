/* SPDX-License-Identifier: MIT */
/* API-level paired Memoman vs Conte TLSF path microbenchmarks.
 * Internal allocator-specific path attribution remains in wcet_benchmark.c.
 */
#define _POSIX_C_SOURCE 200809L
#include "../src/memoman.h"
#include "../bench/third_party/tlsf/tlsf.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef PATH_ARENA_BYTES
#define PATH_ARENA_BYTES (1024u * 1024u)
#endif
#ifndef PATH_BATCH
#define PATH_BATCH 64u
#endif
#ifndef PATH_SAMPLES
#define PATH_SAMPLES 1000u
#endif
#ifndef PATH_ROUNDS
#define PATH_ROUNDS 5u
#endif

typedef enum { MEMOMAN, CONTE_TLSF } backend_t;
typedef enum {
  ALLOC_SMALL, ALLOC_FAIL, FREE_NO_NEIGHBORS, FREE_LEFT_NEIGHBOR, FREE_RIGHT_NEIGHBOR,
  FREE_BOTH_NEIGHBORS, ALIGN_32, REALLOC_SHRINK, REALLOC_GROW, REALLOC_MOVE, REALLOC_FAIL
} fixture_t;
typedef struct { uint64_t min, p50, p95, p99, max, mean; } stats_t;

static _Alignas(64) unsigned char arena[PATH_ARENA_BYTES];
static uint64_t round_p50[2][PATH_ROUNDS];
/* Outcome counters are gathered after each timed realloc batch. */
static uint64_t realloc_outcomes[2][3]; /* in-place, moved, failed */
static const char *backend_names[] = {"memoman", "conte_tlsf"};
static const char *fixture_names[] = {
  "malloc_64", "malloc_failure_near_arena_size", "free_no_neighbors_512", "free_left_neighbor_512",
  "free_right_neighbor_512", "free_both_neighbors_512", "memalign_32_256",
  "realloc_shrink_512_to_128", "realloc_grow_256_to_512", "realloc_move_256_to_1024", "realloc_failure_preserves_256"
};
static uint64_t run_id;
static uint64_t timer_overhead_ns;
static uint64_t timer_overhead_p99_ns;

static uint64_t now_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

#if PATH_ROUNDS >= 20
static int cmp_i64(const void *a, const void *b) {
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
  return (x > y) - (x < y);
}

static int cmp_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static double median_i64(const int64_t *values, size_t count) {
  int64_t sorted[PATH_ROUNDS];
  memcpy(sorted, values, count * sizeof(sorted[0]));
  qsort(sorted, count, sizeof(sorted[0]), cmp_i64);
  if (count & 1u) return (double)sorted[count / 2u];
  return ((double)sorted[count / 2u - 1u] + (double)sorted[count / 2u]) / 2.0;
}

static uint64_t bootstrap_next(uint64_t *state) {
  uint64_t x = *state;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *state = x;
  return x * UINT64_C(2685821657736338717);
}
#endif

static void paired_delta_summary(unsigned fixture, double *median, double *low, double *high) {
  *median = *low = *high = 0.0;
#if PATH_ROUNDS >= 20
  enum { RESAMPLES = 20000 };
  int64_t deltas[PATH_ROUNDS], sample[PATH_ROUNDS];
  double estimates[RESAMPLES];
  for (size_t r = 0; r < PATH_ROUNDS; ++r)
    deltas[r] = (int64_t)round_p50[CONTE_TLSF][r] - (int64_t)round_p50[MEMOMAN][r];
  *median = median_i64(deltas, PATH_ROUNDS);
  uint64_t seed = UINT64_C(0x9e3779b97f4a7c15) ^ (uint64_t)fixture;
  for (unsigned b = 0; b < RESAMPLES; ++b) {
    for (size_t i = 0; i < PATH_ROUNDS; ++i)
      sample[i] = deltas[bootstrap_next(&seed) % PATH_ROUNDS];
    estimates[b] = median_i64(sample, PATH_ROUNDS);
  }
  qsort(estimates, RESAMPLES, sizeof(estimates[0]), cmp_double);
  *low = estimates[(RESAMPLES * 25u) / 1000u];
  *high = estimates[(RESAMPLES * 975u) / 1000u];
#else
  (void)fixture;
#endif
}

static stats_t summarize(const uint64_t *values, size_t count) {
  uint64_t sorted[PATH_SAMPLES * PATH_ROUNDS];
  memcpy(sorted, values, count * sizeof(sorted[0]));
  qsort(sorted, count, sizeof(sorted[0]), cmp_u64);
  uint64_t total = 0;
  for (size_t i = 0; i < count; ++i) total += sorted[i];
  stats_t s = {sorted[0], sorted[(count - 1u) / 2u], sorted[((count - 1u) * 95u) / 100u],
               sorted[((count - 1u) * 99u) / 100u], sorted[count - 1u], total / count};
  return s;
}

static uint64_t measure_timer_overhead(void) {
  uint64_t values[1001];
  for (size_t i = 0; i < 1001; ++i) {
    uint64_t start = now_ns();
    uint64_t end = now_ns();
    values[i] = end - start;
  }
  qsort(values, 1001, sizeof(values[0]), cmp_u64);
  timer_overhead_p99_ns = values[990];
  return values[500];
}

static void *heap_init(backend_t backend) {
  memset(arena, 0, sizeof(arena));
  if (backend == MEMOMAN) return mm_create_with_pool(arena, sizeof(arena));
  return tlsf_create_with_pool(arena, sizeof(arena));
}

static int heap_valid(backend_t backend, void *heap) {
  if (!heap) return 0;
  if (backend == MEMOMAN) return mm_validate((mm_t)heap) && mm_validate_pool(mm_get_pool((mm_t)heap));
  tlsf_t tlsf = (tlsf_t)heap;
  return tlsf_check(tlsf) == 0 && tlsf_check_pool(tlsf_get_pool(tlsf)) == 0;
}

static void *heap_alloc(backend_t backend, void *heap, size_t size, size_t align) {
  if (backend == MEMOMAN) return align > 16u ? mm_memalign((mm_t)heap, align, size) : mm_malloc((mm_t)heap, size);
  if (align > tlsf_align_size()) return tlsf_memalign((tlsf_t)heap, align, size);
  return tlsf_malloc((tlsf_t)heap, size);
}

static void *heap_realloc(backend_t backend, void *heap, void *ptr, size_t size) {
  return backend == MEMOMAN ? mm_realloc((mm_t)heap, ptr, size) : tlsf_realloc((tlsf_t)heap, ptr, size);
}

static void heap_free(backend_t backend, void *heap, void *ptr) {
  if (backend == MEMOMAN) mm_free((mm_t)heap, ptr);
  else tlsf_free((tlsf_t)heap, ptr);
}

static int run_sample(backend_t backend, fixture_t fixture, uint64_t *elapsed) {
  void *heap = heap_init(backend);
  void *left[PATH_BATCH], *target[PATH_BATCH], *right[PATH_BATCH], *guard[PATH_BATCH], *resized[PATH_BATCH];
  if (!heap) return 0;
  uint64_t start, end;

  if (fixture == ALLOC_SMALL) {
    start = now_ns();
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      target[i] = heap_alloc(backend, heap, 64u, 16u);
      if (!target[i]) return 0;
    }
    end = now_ns();
    *elapsed = (end - start) / PATH_BATCH;
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      memset(target[i], (int)(i ^ 0x5a), 64u);
      for (size_t k = 0; k < 64u; ++k) if (((unsigned char *)target[i])[k] != (unsigned char)(i ^ 0x5a)) return 0;
      heap_free(backend, heap, target[i]);
    }
  } else if (fixture == ALLOC_FAIL) {
    unsigned failures = 0;
    start = now_ns();
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      target[i] = heap_alloc(backend, heap, PATH_ARENA_BYTES - 64u, 16u);
      failures += target[i] == NULL;
    }
    end = now_ns();
    *elapsed = (end - start) / PATH_BATCH;
    if (failures != PATH_BATCH) return 0;
  } else if (fixture >= FREE_NO_NEIGHBORS && fixture <= FREE_BOTH_NEIGHBORS) {
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      left[i] = heap_alloc(backend, heap, 512u, 16u);
      target[i] = heap_alloc(backend, heap, 512u, 16u);
      right[i] = heap_alloc(backend, heap, 512u, 16u);
      guard[i] = heap_alloc(backend, heap, 64u, 16u);
      if (!left[i] || !target[i] || !right[i] || !guard[i]) return 0;
      memset(left[i], 0x35, 512u); memset(target[i], 0x6a, 512u);
      memset(right[i], 0xc3, 512u); memset(guard[i], 0xa5, 64u);
    }
    if (fixture == FREE_LEFT_NEIGHBOR || fixture == FREE_BOTH_NEIGHBORS)
      for (size_t i = 0; i < PATH_BATCH; ++i) heap_free(backend, heap, left[i]);
    if (fixture == FREE_RIGHT_NEIGHBOR || fixture == FREE_BOTH_NEIGHBORS)
      for (size_t i = 0; i < PATH_BATCH; ++i) heap_free(backend, heap, right[i]);
    start = now_ns();
    for (size_t i = 0; i < PATH_BATCH; ++i) heap_free(backend, heap, target[i]);
    end = now_ns();
    *elapsed = (end - start) / PATH_BATCH;
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      if (fixture != FREE_LEFT_NEIGHBOR && fixture != FREE_BOTH_NEIGHBORS) heap_free(backend, heap, left[i]);
      if (fixture != FREE_RIGHT_NEIGHBOR && fixture != FREE_BOTH_NEIGHBORS) heap_free(backend, heap, right[i]);
      for (size_t k = 0; k < 64u; ++k) if (((unsigned char *)guard[i])[k] != 0xa5) return 0;
      heap_free(backend, heap, guard[i]);
    }
  } else if (fixture == ALIGN_32) {
    start = now_ns();
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      target[i] = heap_alloc(backend, heap, 256u, 32u);
      if (!target[i] || (uintptr_t)target[i] % 32u != 0u) return 0;
    }
    end = now_ns();
    *elapsed = (end - start) / PATH_BATCH;
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      memset(target[i], (int)(i ^ 0xa7), 256u);
      for (size_t k = 0; k < 256u; ++k) if (((unsigned char *)target[i])[k] != (unsigned char)(i ^ 0xa7)) return 0;
      heap_free(backend, heap, target[i]);
    }
  } else {
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      target[i] = heap_alloc(backend, heap, fixture == REALLOC_SHRINK ? 512u : 256u, 16u);
      if (!target[i]) return 0;
      memset(target[i], 0x6d, fixture == REALLOC_SHRINK ? 512u : 256u);
      if (fixture == REALLOC_GROW || fixture == REALLOC_MOVE) {
        guard[i] = heap_alloc(backend, heap, 512u, 16u);
        if (!guard[i]) return 0;
      }
    }
    /* Allocate the complete layout before releasing growth guards; otherwise
       later setup allocations can reuse a freed guard and alter the path. */
    if (fixture == REALLOC_GROW)
      for (size_t i = 0; i < PATH_BATCH; ++i) heap_free(backend, heap, guard[i]);
    const size_t new_size = fixture == REALLOC_SHRINK ? 128u :
                            fixture == REALLOC_GROW ? 512u :
                            fixture == REALLOC_MOVE ? 1024u : PATH_ARENA_BYTES - 64u;
    start = now_ns();
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      resized[i] = heap_realloc(backend, heap, target[i], new_size);
    }
    end = now_ns();
    *elapsed = (end - start) / PATH_BATCH;
    for (size_t i = 0; i < PATH_BATCH; ++i) {
      if (fixture == REALLOC_FAIL) {
        if (resized[i]) return 0;
        realloc_outcomes[backend][2]++;
      } else {
        if (!resized[i]) return 0;
        if ((fixture == REALLOC_SHRINK || fixture == REALLOC_GROW) && resized[i] != target[i]) return 0;
        if (fixture == REALLOC_MOVE && resized[i] == target[i]) return 0;
        if (resized[i] == target[i]) realloc_outcomes[backend][0]++;
        else realloc_outcomes[backend][1]++;
        target[i] = resized[i];
      }
      const size_t preserved = fixture == REALLOC_SHRINK ? 128u : 256u;
      void *original = target[i];
      for (size_t k = 0; k < preserved; ++k) if (((unsigned char *)original)[k] != 0x6d) return 0;
      heap_free(backend, heap, target[i]);
      if (fixture == REALLOC_MOVE) heap_free(backend, heap, guard[i]);
    }
  }

  int ok = heap_valid(backend, heap);
  if (backend == MEMOMAN) mm_destroy((mm_t)heap);
  /* Conte TLSF control metadata resides in arena; discarding it is teardown. */
  return ok;
}

static int run_fixture(fixture_t fixture) {
  uint64_t all[2][PATH_SAMPLES * PATH_ROUNDS];
  size_t used[2] = {0, 0};
  memset(round_p50, 0, sizeof(round_p50));
  memset(realloc_outcomes, 0, sizeof(realloc_outcomes));
  for (size_t round = 0; round < PATH_ROUNDS; ++round) {
    for (unsigned order = 0; order < 2; ++order) {
      backend_t backend = (backend_t)(order ^ (round & 1u));
      uint64_t round_values[PATH_SAMPLES];
      for (size_t i = 0; i < PATH_SAMPLES; ++i) {
        if (!run_sample(backend, fixture, &round_values[i])) {
          fprintf(stderr, "%s/%s correctness or initialization failed at round %zu sample %zu\n",
                  backend_names[backend], fixture_names[fixture], round, i);
          return 0;
        }
        all[backend][used[backend]++] = round_values[i];
      }
      round_p50[backend][round] = summarize(round_values, PATH_SAMPLES).p50;
    }
  }
  stats_t memoman = summarize(all[MEMOMAN], used[MEMOMAN]);
  stats_t tlsf = summarize(all[CONTE_TLSF], used[CONTE_TLSF]);
  const char *operation = fixture == FREE_NO_NEIGHBORS ? "free_no_neighbors" :
                          fixture == FREE_LEFT_NEIGHBOR ? "free_coalesce_left" :
                          fixture == FREE_RIGHT_NEIGHBOR ? "free_coalesce_right" :
                          fixture == FREE_BOTH_NEIGHBORS ? "free_coalesce_both" :
                          fixture == ALIGN_32 ? "memalign_32" :
                          fixture == ALLOC_FAIL ? "malloc_failure" :
                          fixture == REALLOC_SHRINK ? "realloc_shrink" :
                          fixture == REALLOC_GROW ? "realloc_grow" :
                          fixture == REALLOC_MOVE ? "realloc_move" :
                          fixture == REALLOC_FAIL ? "realloc_failure" : "malloc_64";
  const stats_t stats[2] = {memoman, tlsf};
  double paired_median = 0.0, paired_low = 0.0, paired_high = 0.0;
  paired_delta_summary((unsigned)fixture, &paired_median, &paired_low, &paired_high);
  for (unsigned backend = 0; backend < 2; ++backend) {
    printf("{\"schema_version\":2,\"benchmark\":\"tlsf_path\",\"run_id\":\"%016" PRIx64 "\","
           "\"suite\":\"matched\",\"backend\":\"%s\",\"operation\":\"%s\","
           "\"sample_unit\":\"ns_per_call\",\"timing_includes_clock_overhead\":true,"
           "\"fixture_state\":\"%s\",\"pool_bytes\":%u,\"rounds\":%u,\"samples_per_round\":%u,\"batch_size\":%u,"
           "\"timer_method\":\"clock_gettime(CLOCK_MONOTONIC)\",\"timer_pair_p50_ns\":%" PRIu64 ",\"timer_pair_p99_ns\":%" PRIu64 ","
           "\"min_ns\":%" PRIu64 ",\"avg_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 ","
           "\"p50_ns\":%" PRIu64 ",\"p95_ns\":%" PRIu64 ",\"p99_ns\":%" PRIu64 ",\"ok\":true,\"correctness\":true,"
           "\"samples_ns\":[",
           run_id, backend_names[backend], operation, operation, PATH_ARENA_BYTES, PATH_ROUNDS, PATH_SAMPLES,
           PATH_BATCH, timer_overhead_ns, timer_overhead_p99_ns,
           stats[backend].min, stats[backend].mean, stats[backend].max,
           stats[backend].p50, stats[backend].p95, stats[backend].p99);
    for (size_t i = 0; i < PATH_SAMPLES * PATH_ROUNDS; ++i) {
      if (i) putchar(',');
      printf("%" PRIu64, all[backend][i]);
    }
    printf("],\"realloc_outcomes\":{\"in_place\":%" PRIu64 ",\"moved\":%" PRIu64 ",\"failed\":%" PRIu64 "},"
           "\"paired_round_p50_delta_ns_tlsf_minus_memoman\":[",
           realloc_outcomes[backend][0],realloc_outcomes[backend][1],realloc_outcomes[backend][2]);
  for (size_t r = 0; r < PATH_ROUNDS; ++r) {
    if (r) putchar(',');
    printf("%" PRId64, (int64_t)round_p50[CONTE_TLSF][r] - (int64_t)round_p50[MEMOMAN][r]);
  }
    printf("],\"paired_p50_delta_median_ns_tlsf_minus_memoman\":");
#if PATH_ROUNDS >= 20
    printf("%.1f,\"paired_p50_delta_ci95_ns_tlsf_minus_memoman\":[%.1f,%.1f],"
           "\"paired_p50_delta_ci_method\":\"deterministic percentile bootstrap of paired round medians\","
           "\"paired_p50_delta_ci_resamples\":20000,",
           paired_median, paired_low, paired_high);
#else
    printf("null,\"paired_p50_delta_ci95_ns_tlsf_minus_memoman\":null,"
           "\"paired_p50_delta_ci_method\":\"unavailable below 20 rounds\",");
#endif
    puts("\"order_alternated\":true,\"validation_each_sample\":true,"
         "\"caveat\":\"Host microbenchmark; measured latency is not hard WCET. Identical API sequences do not prove identical internal allocator paths.\"}");
  }
  return 1;
}

int main(void) {
  if (PATH_BATCH == 0u || PATH_BATCH > 256u || PATH_SAMPLES == 0u || PATH_SAMPLES > 10000u || PATH_ROUNDS == 0u) {
    fputs("invalid benchmark configuration\n", stderr);
    return 2;
  }
  if (mm_size() > PATH_ARENA_BYTES || tlsf_size() + tlsf_pool_overhead() >= PATH_ARENA_BYTES) {
    fputs("arena is too small for allocator metadata\n", stderr);
    return 2;
  }
  run_id = now_ns();
  timer_overhead_ns = measure_timer_overhead();
  for (fixture_t f = ALLOC_SMALL; f <= REALLOC_FAIL; f = (fixture_t)(f + 1))
    if (!run_fixture(f)) return 1;
  return 0;
}
