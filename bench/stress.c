/* SPDX-License-Identifier: MIT */
/*
** Allocator comparison: rlsf's "stress" benchmark, ported to C.
**
** For each allocator and each of 10 size ranges (1-8 B ... 128-256 B):
**   1. initialise the allocator on a fresh 70 KiB arena;
**   2. fill it with up to 256 live blocks (random size in the range, random
**      alignment 4/8/16/32);
**   3. time BATCHES batches of BATCH steady-state steps, where each step frees
**      one block (round robin) and allocates a replacement.
** A sample is the mean cost of one free+allocate pair within a batch, in TSC
** ticks, minus the median cost of the same loop driving a null allocator (the
** harness's own random numbers, indirect calls and bookkeeping).
**
** Alignment modes:
**   mixed    random alignment 4/8/16/32, as in rlsf's benchmark; allocators
**            with aligned allocation take their memalign path for 16/32
**   natural  every request uses the allocator's natural alignment (plain
**            malloc/free), isolating the core paths
**
** Prints one JSON document to stdout. bench/plot.py turns it into the charts.
** Usage: stress [mixed|natural] [batches=2000] [batch=64]
*/
#define _POSIX_C_SOURCE 200112L
#include "alloc_api.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <x86intrin.h>

#define ARENA_BYTES (70u * 1024u)
#define MAX_LIVE 256u
#define WARMUP_STEPS 4096u

/* Each adapter is optional: run.sh links only those it could build. */
extern const bench_alloc_t bench_memoman __attribute__((weak));
extern const bench_alloc_t bench_tlsf __attribute__((weak));
extern const bench_alloc_t bench_rlsf __attribute__((weak));
extern const bench_alloc_t bench_o1heap __attribute__((weak));
extern const bench_alloc_t bench_umm __attribute__((weak));
extern const bench_alloc_t bench_dlmalloc __attribute__((weak));
extern const bench_alloc_t bench_glibc __attribute__((weak));

static const struct {
  size_t min, mask;
} RANGES[] = {
  {1, 7}, {1, 15}, {1, 63}, {1, 255}, {16, 15}, {16, 63}, {16, 127}, {64, 63}, {64, 127}, {128, 127},
};
#define NRANGES (sizeof(RANGES) / sizeof(RANGES[0]))

typedef struct {
  void* p;
  size_t size;
  size_t align;
} slot_t;

static uint8_t arena[ARENA_BYTES] __attribute__((aligned(64)));
static slot_t slots[MAX_LIVE];

/* rlsf's Xorshift32, same seed, so the request stream matches its benchmark. */
static uint32_t rng;
static int natural_align;
static inline uint32_t xorshift32(void) {
  rng ^= rng << 13;
  rng ^= rng >> 17;
  rng ^= rng << 5;
  return rng;
}

static inline void next_layout(size_t min, size_t mask, size_t* size, size_t* align) {
  *size = (xorshift32() & mask) + min;
  uint32_t a = xorshift32() & 3; /* drawn in both modes so sizes match */
  *align = natural_align ? 1 : (size_t)4 << a;
}

static inline uint64_t ticks(void) {
  _mm_lfence();
  uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
}

/* The null allocator: same calls, no work. */
static void* null_init(void* a, size_t n) {
  (void)n;
  return a;
}
static void* null_alloc(void* st, size_t size, size_t align) {
  (void)size;
  (void)align;
  return st;
}
static void null_free(void* st, void* p, size_t size, size_t align) {
  (void)st;
  (void)p;
  (void)size;
  (void)align;
}
static size_t null_overhead(void) { return 0; }
static const bench_alloc_t bench_null = {"null", "-", 1, null_overhead, null_init, null_alloc, null_free};

typedef struct {
  double* samples; /* per-pair cost of each batch, harness overhead included */
  unsigned live;
  unsigned long long failures;
  int init_failed;
} range_result_t;

static int cmp_double(const void* a, const void* b) {
  double x = *(const double*)a, y = *(const double*)b;
  return (x > y) - (x < y);
}

static double quantile(const double* sorted, unsigned n, double q) {
  if (n == 0) return 0.0;
  double pos = q * (double)(n - 1);
  unsigned i = (unsigned)pos;
  double frac = pos - (double)i;
  return i + 1 < n ? sorted[i] * (1.0 - frac) + sorted[i + 1] * frac : sorted[i];
}

static void run_range(const bench_alloc_t* a, unsigned r, unsigned batches, unsigned batch, range_result_t* out) {
  size_t min = RANGES[r].min, mask = RANGES[r].mask;
  size_t end = min + mask + 1;
  unsigned live = (unsigned)(ARENA_BYTES / (end + 8) / 2);
  if (live > MAX_LIVE) live = MAX_LIVE;
  out->live = live;
  out->failures = 0;
  out->init_failed = 0;

  void* st = a->init(arena, ARENA_BYTES);
  if (!st) {
    out->init_failed = 1;
    return;
  }
  rng = 0x12345689u;
  for (unsigned i = 0; i < live; i++) {
    next_layout(min, mask, &slots[i].size, &slots[i].align);
    slots[i].p = a->alloc(st, slots[i].size, slots[i].align);
    if (!slots[i].p) out->failures++;
  }

  unsigned idx = 0;
  unsigned long long failures = 0;
  for (unsigned b = 0; b < batches + 1; b++) {
    unsigned steps = b == 0 ? WARMUP_STEPS : batch;
    uint64_t t0 = ticks();
    for (unsigned s = 0; s < steps; s++) {
      slot_t* sl = &slots[idx];
      if (sl->p) a->free(st, sl->p, sl->size, sl->align);
      next_layout(min, mask, &sl->size, &sl->align);
      sl->p = a->alloc(st, sl->size, sl->align);
      failures += sl->p == NULL;
      idx = idx + 1 == live ? 0 : idx + 1;
    }
    uint64_t t1 = ticks();
    if (b > 0) out->samples[b - 1] = (double)(t1 - t0) / (double)batch;
  }
  out->failures += failures;

  for (unsigned i = 0; i < live; i++)
    if (slots[i].p) a->free(st, slots[i].p, slots[i].size, slots[i].align);
}

static double tsc_hz(void) {
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  uint64_t t0 = ticks();
  do clock_gettime(CLOCK_MONOTONIC, &b);
  while ((double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) * 1e-9 < 0.2);
  uint64_t t1 = ticks();
  return (double)(t1 - t0) / ((double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) * 1e-9);
}

static void cpu_model(char* buf, size_t n) {
  snprintf(buf, n, "unknown");
  FILE* f = fopen("/proc/cpuinfo", "r");
  if (!f) return;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    if (strncmp(line, "model name", 10) == 0) {
      char* c = strchr(line, ':');
      if (c) {
        c += 2;
        c[strcspn(c, "\n")] = 0;
        snprintf(buf, n, "%s", c);
      }
      break;
    }
  }
  fclose(f);
}

int main(int argc, char** argv) {
  const char* mode = argc > 1 ? argv[1] : "mixed";
  unsigned batches = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 2000;
  unsigned batch = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 10) : 64;
  natural_align = strcmp(mode, "natural") == 0;
  if ((!natural_align && strcmp(mode, "mixed") != 0) || batches == 0 || batch == 0) {
    fprintf(stderr, "usage: stress [mixed|natural] [batches] [batch]\n");
    return 2;
  }

  const bench_alloc_t* all[] = {&bench_memoman, &bench_tlsf, &bench_rlsf, &bench_o1heap,
                                &bench_umm, &bench_dlmalloc, &bench_glibc};
  memset(arena, 0, sizeof(arena)); /* prefault */

  range_result_t res;
  res.samples = malloc(sizeof(double) * batches);
  double* sorted = malloc(sizeof(double) * batches);
  if (!res.samples || !sorted) return 1;

  /* Harness overhead per range: median of the null allocator. */
  double null_median[NRANGES];
  for (unsigned r = 0; r < NRANGES; r++) {
    run_range(&bench_null, r, batches, batch, &res);
    memcpy(sorted, res.samples, sizeof(double) * batches);
    qsort(sorted, batches, sizeof(double), cmp_double);
    null_median[r] = quantile(sorted, batches, 0.5);
  }

  char cpu[160];
  cpu_model(cpu, sizeof(cpu));
  printf("{\"bench\":\"stress\",\"align\":\"%s\",\"arena_bytes\":%u,\"batches\":%u,\"batch\":%u,\"tsc_hz\":%.0f,\"cpu\":\"%s\",",
         mode, ARENA_BYTES, batches, batch, tsc_hz(), cpu);
  printf("\"ranges\":[");
  for (unsigned r = 0; r < NRANGES; r++)
    printf("%s[%zu,%zu]", r ? "," : "", RANGES[r].min, RANGES[r].min + RANGES[r].mask);
  printf("],\"harness_ticks\":[");
  for (unsigned r = 0; r < NRANGES; r++) printf("%s%.1f", r ? "," : "", null_median[r]);
  printf("],\"allocators\":[");

  int first = 1;
  for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
    const bench_alloc_t* a = all[i];
    if (!a) continue;
    fprintf(stderr, "%s...\n", a->name);
    printf("%s{\"name\":\"%s\",\"version\":\"%s\",\"honors_align\":%d,\"control_bytes\":%zu,\"ranges\":[",
           first ? "" : ",", a->name, a->version, a->honors_align, a->overhead());
    first = 0;
    for (unsigned r = 0; r < NRANGES; r++) {
      run_range(a, r, batches, batch, &res);
      printf("%s{\"live\":%u,\"failures\":%llu,\"init_failed\":%d", r ? "," : "", res.live, res.failures,
             res.init_failed);
      if (!res.init_failed) {
        for (unsigned k = 0; k < batches; k++) res.samples[k] -= null_median[r];
        memcpy(sorted, res.samples, sizeof(double) * batches);
        qsort(sorted, batches, sizeof(double), cmp_double);
        printf(",\"p10\":%.1f,\"median\":%.1f,\"p90\":%.1f,\"max\":%.1f,\"samples\":[", quantile(sorted, batches, 0.1),
               quantile(sorted, batches, 0.5), quantile(sorted, batches, 0.9), sorted[batches - 1]);
        for (unsigned k = 0; k < batches; k++) printf("%s%.1f", k ? "," : "", res.samples[k]);
        printf("]");
      }
      printf("}");
    }
    printf("]}");
  }
  printf("]}\n");
  free(res.samples);
  free(sorted);
  return 0;
}
