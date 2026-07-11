#define _POSIX_C_SOURCE 200809L

#include "../src/memoman.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifndef WCET_POOL_BYTES
#define WCET_POOL_BYTES (1024u * 1024u)
#endif

#ifndef WCET_SAMPLES
#define WCET_SAMPLES 100000u
#endif

#ifndef WCET_WARMUP
#define WCET_WARMUP 1000u
#endif

typedef struct bench_stats_t {
  uint64_t min;
  uint64_t avg;
  uint64_t max;
  uint64_t p50;
  uint64_t p99;
} bench_stats_t;

typedef int (*bench_case_fn)(tlsf_t mm, uint64_t* samples, size_t count);

typedef struct bench_case_t {
  const char* name;
  bench_case_fn fn;
} bench_case_t;

static uint8_t pool[WCET_POOL_BYTES] __attribute__((aligned(16)));
static volatile uintptr_t sink;

static uint64_t now_ns(void) {
  struct timespec ts;
#if defined(CLOCK_MONOTONIC_RAW)
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
  clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
  return ((uint64_t)ts.tv_sec * 1000000000ull) + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void* a, const void* b) {
  uint64_t av = *(const uint64_t*)a;
  uint64_t bv = *(const uint64_t*)b;

  if (av < bv) return -1;
  if (av > bv) return 1;
  return 0;
}

static bench_stats_t summarize(uint64_t* samples, size_t count) {
  bench_stats_t stats = {0};
  uint64_t total = 0;

  qsort(samples, count, sizeof(samples[0]), cmp_u64);

  stats.min = samples[0];
  stats.max = samples[count - 1u];
  stats.p50 = samples[count / 2u];
  stats.p99 = samples[(count * 99u) / 100u];

  for (size_t i = 0; i < count; i++) {
    total += samples[i];
  }

  stats.avg = total / count;
  return stats;
}

static int reset_checked(tlsf_t mm, const char* name) {
  if (!mm_reset(mm)) {
    fprintf(stderr, "%s: mm_reset failed\n", name);
    return 0;
  }
  return 1;
}

static int validate_checked(tlsf_t mm, const char* name) {
  if (!mm_validate(mm)) {
    fprintf(stderr, "%s: mm_validate failed\n", name);
    return 0;
  }
  return 1;
}

static int bench_malloc_worst(tlsf_t mm, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(mm, "mm_malloc_worst")) return 0;

    uint64_t start = now_ns();
    void* p = mm_malloc(mm, 40u);
    uint64_t end = now_ns();

    if (!p) return 0;
    sink ^= (uintptr_t)p;
    samples[i] = end - start;

    mm_free(mm, p);
  }

  return validate_checked(mm, "mm_malloc_worst");
}

static int bench_free_coalesce2(tlsf_t mm, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(mm, "mm_free_coalesce2")) return 0;

    void* a = mm_malloc(mm, 512u);
    void* b = mm_malloc(mm, 512u);
    void* c = mm_malloc(mm, 512u);
    void* guard = mm_malloc(mm, 512u);
    if (!a || !b || !c || !guard) return 0;

    mm_free(mm, a);
    mm_free(mm, c);

    uint64_t start = now_ns();
    mm_free(mm, b);
    uint64_t end = now_ns();

    samples[i] = end - start;
    sink ^= (uintptr_t)b;

    mm_free(mm, guard);
  }

  return validate_checked(mm, "mm_free_coalesce2");
}

static int bench_malloc_small(tlsf_t mm, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(mm, "mm_malloc_small")) return 0;

    void* warm = mm_malloc(mm, 64u);
    if (!warm) return 0;
    mm_free(mm, warm);

    uint64_t start = now_ns();
    void* p = mm_malloc(mm, 64u);
    uint64_t end = now_ns();

    if (!p) return 0;
    sink ^= (uintptr_t)p;
    samples[i] = end - start;

    mm_free(mm, p);
  }

  return validate_checked(mm, "mm_malloc_small");
}

static int bench_free_no_coalesce(tlsf_t mm, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(mm, "mm_free_no_coalesce")) return 0;

    void* a = mm_malloc(mm, 512u);
    void* b = mm_malloc(mm, 512u);
    void* c = mm_malloc(mm, 512u);
    if (!a || !b || !c) return 0;

    uint64_t start = now_ns();
    mm_free(mm, b);
    uint64_t end = now_ns();

    samples[i] = end - start;
    sink ^= (uintptr_t)b;

    mm_free(mm, a);
    mm_free(mm, c);
  }

  return validate_checked(mm, "mm_free_no_coalesce");
}

static int bench_memalign_64(tlsf_t mm, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(mm, "mm_memalign_64")) return 0;

    uint64_t start = now_ns();
    void* p = mm_memalign(mm, 64u, 256u);
    uint64_t end = now_ns();

    if (!p) return 0;
    if (((uintptr_t)p & 63u) != 0) {
      fprintf(stderr, "mm_memalign_64: returned unaligned pointer\n");
      return 0;
    }

    sink ^= (uintptr_t)p;
    samples[i] = end - start;

    mm_free(mm, p);
  }

  return validate_checked(mm, "mm_memalign_64");
}

static int bench_realloc_grow_inplace(tlsf_t mm, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(mm, "mm_realloc_grow_inplace")) return 0;

    void* a = mm_malloc(mm, 256u);
    void* b = mm_malloc(mm, 512u);
    if (!a || !b) return 0;
    mm_free(mm, b);

    uint64_t start = now_ns();
    void* grown = mm_realloc(mm, a, 512u);
    uint64_t end = now_ns();

    if (!grown) return 0;
    if (grown != a) {
      fprintf(stderr, "mm_realloc_grow_inplace: pointer moved\n");
      return 0;
    }

    sink ^= (uintptr_t)grown;
    samples[i] = end - start;

    mm_free(mm, grown);
  }

  return validate_checked(mm, "mm_realloc_grow_inplace");
}

static int bench_realloc_move(tlsf_t mm, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(mm, "mm_realloc_move")) return 0;

    void* a = mm_malloc(mm, 256u);
    void* guard = mm_malloc(mm, 512u);
    if (!a || !guard) return 0;

    uint64_t start = now_ns();
    void* moved = mm_realloc(mm, a, 1024u);
    uint64_t end = now_ns();

    if (!moved) return 0;

    sink ^= (uintptr_t)moved;
    samples[i] = end - start;

    mm_free(mm, moved);
    mm_free(mm, guard);
  }

  return validate_checked(mm, "mm_realloc_move");
}

static int run_case(tlsf_t mm, const bench_case_t* bench, uint64_t* samples) {
  uint64_t* warmup = NULL;
  bench_stats_t stats;

  if (WCET_WARMUP > 0u) {
    warmup = (uint64_t*)malloc(sizeof(uint64_t) * WCET_WARMUP);
    if (!warmup) {
      fprintf(stderr, "failed to allocate warmup buffer\n");
      return 0;
    }

    if (!bench->fn(mm, warmup, WCET_WARMUP)) {
      free(warmup);
      return 0;
    }
    free(warmup);
  }

  if (!bench->fn(mm, samples, WCET_SAMPLES)) return 0;

  stats = summarize(samples, WCET_SAMPLES);
  printf("%-26s %10llu %10llu %10llu %10llu %10llu\n",
    bench->name,
    (unsigned long long)stats.min,
    (unsigned long long)stats.avg,
    (unsigned long long)stats.max,
    (unsigned long long)stats.p50,
    (unsigned long long)stats.p99);
  return 1;
}

int main(void) {
  static const bench_case_t benches[] = {
    {"mm_malloc_worst", bench_malloc_worst},
    {"mm_free_coalesce2", bench_free_coalesce2},
    {"mm_malloc_small", bench_malloc_small},
    {"mm_free_no_coalesce", bench_free_no_coalesce},
    {"mm_memalign_64", bench_memalign_64},
    {"mm_realloc_grow_inplace", bench_realloc_grow_inplace},
    {"mm_realloc_move", bench_realloc_move},
  };

  uint64_t* samples = (uint64_t*)malloc(sizeof(uint64_t) * WCET_SAMPLES);
  if (!samples) {
    fprintf(stderr, "failed to allocate sample buffer\n");
    return 1;
  }

  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  if (!mm) {
    fprintf(stderr, "mm_create_with_pool failed\n");
    free(samples);
    return 1;
  }

  printf("memoman WCET-style benchmark\n");
  printf("pool=%u bytes samples=%u warmup=%u\n\n", WCET_POOL_BYTES, WCET_SAMPLES, WCET_WARMUP);
  printf("%-26s %10s %10s %10s %10s %10s\n", "operation", "min(ns)", "avg(ns)", "max(ns)", "p50(ns)", "p99(ns)");

  for (size_t i = 0; i < sizeof(benches) / sizeof(benches[0]); i++) {
    if (!run_case(mm, &benches[i], samples)) {
      fprintf(stderr, "%s failed\n", benches[i].name);
      free(samples);
      mm_destroy(mm);
      return 1;
    }
  }

  if (!mm_validate(mm)) {
    fprintf(stderr, "final mm_validate failed\n");
    free(samples);
    mm_destroy(mm);
    return 1;
  }

  mm_destroy(mm);
  free(samples);
  return (int)(sink & 0u);
}
