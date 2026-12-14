/* SPDX-License-Identifier: MIT */
/*
** Allocator comparison. Every mode uses a fresh 70 KiB arena per run and
** prints one JSON document to stdout; bench/plot.py draws the charts.
**
** Usage: stress <mode> [batches=2000] [batch=64]
**
** Modes:
**   mixed     rlsf's "stress" benchmark ported to C. For each of 10 size ranges
**             (1-8 B ... 128-255 B): fill the arena with up to 256 live blocks,
**             then time batches of steady-state steps, each freeing one block
**             (round robin) and allocating a replacement with a random size and
**             random alignment 4/8/16/32. A sample is the mean cost of one
**             free+allocate pair within a batch, in TSC ticks, minus the median
**             cost of the same loop driving a null allocator.
**   natural   as mixed, but every request uses natural alignment (plain
**             malloc/free).
**   align     as mixed, but with one fixed alignment per run (8, 16, 32 B):
**             what each alignment costs (scorecard G1).
**   capacity  fill the arena with random sizes from a range until the first
**             failed allocation; report the requested bytes as a share of the
**             arena (G2). Deterministic: no timing involved.
**   tail      time 2M single calls (not batches) during steady-state churn
**             at ~50% occupancy, 16-1023 B, mixed alignment; report
**             percentiles of allocate and free separately (G4). Single calls
**             follow an untimed warm-up and are limited by the TSC's step
**             (39 ticks on Zen 2), reported as tsc_step.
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
#define CAP_SLOTS 16384u
/* Enough slots to fill the arena with 8-byte blocks (the smallest any allocator here uses), so the capacity
** mode always stops at the allocator's first failure, never at the slot table. */
_Static_assert(CAP_SLOTS >= ARENA_BYTES / 8, "capacity slots");
#define TAIL_OPS 2000000u /* p99.99 = the 200 slowest calls */
#define TAIL_WARMUP_OPS 16384u

/* Each adapter is optional: run.sh links only those it could build. */
#ifdef BENCH_DUAL_MEMOMAN
extern const bench_alloc_t bench_memoman_base;
extern const bench_alloc_t bench_memoman_new;
#else
extern const bench_alloc_t bench_memoman __attribute__((weak));
#endif
extern const bench_alloc_t bench_tlsf __attribute__((weak));
extern const bench_alloc_t bench_rlsf __attribute__((weak));
extern const bench_alloc_t bench_o1heap __attribute__((weak));
extern const bench_alloc_t bench_umm __attribute__((weak));
extern const bench_alloc_t bench_dlmalloc __attribute__((weak));
extern const bench_alloc_t bench_glibc __attribute__((weak));

typedef struct {
  size_t min, mask;
} range_t;

static const range_t RANGES[] = {
  {1, 7}, {1, 15}, {1, 63}, {1, 255}, {16, 15}, {16, 63}, {16, 127}, {64, 63}, {64, 127}, {128, 127},
};
#define NRANGES (sizeof(RANGES) / sizeof(RANGES[0]))

/* Capacity ranges reach larger sizes, where per-block overhead stops dominating. */
static const range_t CAP_RANGES[] = {
  {1, 7}, {1, 63}, {1, 255}, {128, 127}, {256, 767}, {1024, 3071},
};
#define NCAP (sizeof(CAP_RANGES) / sizeof(CAP_RANGES[0]))

static const size_t ALIGNS[] = {8, 16, 32};
#define NALIGNS (sizeof(ALIGNS) / sizeof(ALIGNS[0]))

typedef struct {
  void* p;
  size_t size;
  size_t align;
} slot_t;

static uint8_t arena[ARENA_BYTES] __attribute__((aligned(64)));
static slot_t slots[CAP_SLOTS];

/* The rlsf adapter keeps control outside its pool. Charge that control to the
** same 70 KiB total budget used by allocators whose control is inside the pool. */
static size_t arena_budget(const bench_alloc_t* a) {
  if (a == &bench_rlsf) {
    size_t overhead = a->overhead();
    return overhead < ARENA_BYTES ? ARENA_BYTES - overhead : 0;
  }
  return ARENA_BYTES;
}

/* rlsf's Xorshift32, same seed, so the request stream matches its benchmark. */
static uint32_t rng;
static inline uint32_t xorshift32(void) {
  rng ^= rng << 13;
  rng ^= rng >> 17;
  rng ^= rng << 5;
  return rng;
}

/* 0 = random 4/8/16/32 (rlsf), 1 = natural, otherwise a fixed alignment. */
static size_t align_mode;
#define ALIGN_RANDOM 0
#define ALIGN_NATURAL 1

static inline void next_layout(size_t min, size_t mask, size_t* size, size_t* align) {
  *size = (xorshift32() & mask) + min;
  uint32_t a = xorshift32() & 3; /* always drawn, so sizes match across modes */
  *align = align_mode == ALIGN_RANDOM ? (size_t)4 << a : align_mode;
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

static int cmp_double(const void* a, const void* b) {
  double x = *(const double*)a, y = *(const double*)b;
  return (x > y) - (x < y);
}

static int cmp_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return (x > y) - (x < y);
}

static double quantile(const double* sorted, unsigned n, double q) {
  if (n == 0) return 0.0;
  double pos = q * (double)(n - 1);
  unsigned i = (unsigned)pos;
  double frac = pos - (double)i;
  return i + 1 < n ? sorted[i] * (1.0 - frac) + sorted[i + 1] * frac : sorted[i];
}

/* ---- Batched steady state (mixed, natural, align) ---- */

#ifdef BENCH_CHURN_PROFILE
#include "churn_profile.h"
static int churn_replay_pass;
#endif

typedef struct {
  double* samples; /* per-pair cost of each batch, harness overhead included */
  unsigned live;
  unsigned live_blocks;
  size_t requested_live_bytes;
  unsigned long long failures;
  unsigned long long misaligned_slots;
  int init_failed;
} range_result_t;

static void run_range(const bench_alloc_t* a, unsigned r, unsigned batches, unsigned batch, range_result_t* out) {
  size_t min = RANGES[r].min, mask = RANGES[r].mask;
  size_t end = min + mask + 1;
  unsigned live = (unsigned)(ARENA_BYTES / (end + 8) / 2);
  if (live > MAX_LIVE) live = MAX_LIVE;
  out->live = live;
  out->failures = 0;
  out->misaligned_slots = 0;
  out->init_failed = 0;

  void* st = a->init(arena, arena_budget(a));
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
#ifdef BENCH_CHURN_PROFILE
    if (b == 1) {
      if (churn_replay_pass) churn_profile_replay_begin();
      else churn_profile_begin();
    }
#else
    uint64_t t0 = ticks();
#endif
    for (unsigned s = 0; s < steps; s++) {
      slot_t* sl = &slots[idx];
      if (sl->p) a->free(st, sl->p, sl->size, sl->align);
      next_layout(min, mask, &sl->size, &sl->align);
      sl->p = a->alloc(st, sl->size, sl->align);
      failures += sl->p == NULL;
      idx = idx + 1 == live ? 0 : idx + 1;
    }
#ifndef BENCH_CHURN_PROFILE
    uint64_t t1 = ticks();
    if (b > 0) out->samples[b - 1] = (double)(t1 - t0) / (double)batch;
#endif
  }
  out->failures += failures;

  /* Report actual logical occupancy outside the timed region. Slot count alone
  ** does not imply equal pressure because failed allocations leave empty slots. */
  unsigned live_blocks = 0;
  size_t requested_live_bytes = 0;
  for (unsigned i = 0; i < live; i++) {
    if (slots[i].p) {
      live_blocks++;
      requested_live_bytes += slots[i].size;
    }
  }
  out->live_blocks = live_blocks;
  out->requested_live_bytes = requested_live_bytes;

#ifdef BENCH_CHURN_PROFILE
  churn_profile_end(st);
#endif
  for (unsigned i = 0; i < live; i++)
    if (slots[i].p) {
      out->misaligned_slots += (uintptr_t)slots[i].p % slots[i].align != 0;
      a->free(st, slots[i].p, slots[i].size, slots[i].align);
    }
}

/* Median per-pair harness overhead for each range, from the null allocator. */
static void harness_overhead(unsigned batches, unsigned batch, double* null_median, range_result_t* res, double* sorted) {
  for (unsigned r = 0; r < NRANGES; r++) {
    run_range(&bench_null, r, batches, batch, res);
    memcpy(sorted, res->samples, sizeof(double) * batches);
    qsort(sorted, batches, sizeof(double), cmp_double);
    null_median[r] = quantile(sorted, batches, 0.5);
  }
}

/* Runs all ranges for one allocator; prints `"ranges":[...]`. Returns the mean of the range medians. */
static double print_ranges(const bench_alloc_t* a, unsigned batches, unsigned batch, const double* null_median,
                           range_result_t* res, double* sorted, int with_samples) {
  double sum = 0;
  unsigned n = 0;
  printf("\"ranges\":[");
  for (unsigned r = 0; r < NRANGES; r++) {
    run_range(a, r, batches, batch, res);
    printf("%s{\"live\":%u,\"failures\":%llu,\"misaligned_slots\":%llu,\"init_failed\":%d", r ? "," : "",
           res->live, res->failures, res->misaligned_slots, res->init_failed);
    if (!res->init_failed) {
      for (unsigned k = 0; k < batches; k++) res->samples[k] -= null_median[r];
      memcpy(sorted, res->samples, sizeof(double) * batches);
      qsort(sorted, batches, sizeof(double), cmp_double);
      double med = quantile(sorted, batches, 0.5);
      sum += med;
      n++;
      printf(",\"requested_live_bytes\":%zu,\"live_blocks\":%u", res->requested_live_bytes, res->live_blocks);
      printf(",\"p10\":%.1f,\"median\":%.1f,\"p90\":%.1f,\"max\":%.1f", quantile(sorted, batches, 0.1), med,
             quantile(sorted, batches, 0.9), sorted[batches - 1]);
      if (with_samples) {
        printf(",\"samples\":[");
        for (unsigned k = 0; k < batches; k++) printf("%s%.1f", k ? "," : "", res->samples[k]);
        printf("]");
      }
    }
    printf("}");
  }
  printf("]");
  return n ? sum / n : 0.0;
}

/* ---- Capacity ---- */

static void print_capacity(const bench_alloc_t* a) {
  printf("\"capacity\":[");
  for (unsigned r = 0; r < NCAP; r++) {
    size_t min = CAP_RANGES[r].min, span = CAP_RANGES[r].mask + 1;
    void* st = a->init(arena, arena_budget(a));
    size_t requested = 0;
    unsigned n = 0;
    if (st) {
      rng = 0x12345689u;
      for (; n < CAP_SLOTS; n++) {
        size_t size = min + xorshift32() % span;
        void* p = a->alloc(st, size, 1);
        if (!p) break;
        slots[n].p = p;
        slots[n].size = size;
        requested += size;
      }
      for (unsigned k = 0; k < n; k++) a->free(st, slots[k].p, slots[k].size, 1);
    }
    printf("%s{\"min\":%zu,\"max\":%zu,\"init_failed\":%d,\"blocks\":%u,\"requested\":%zu,\"fill_pct\":%.2f}",
           r ? "," : "", min, min + span - 1, st == NULL, n, requested, 100.0 * (double)requested / ARENA_BYTES);
  }
  printf("]");
}

/* ---- Tail: single calls ---- */

static uint64_t ta[TAIL_OPS], tf[TAIL_OPS];

/* 16-1023 B, random alignment 4/8/16/32. */
static inline void tail_layout(size_t* size, size_t* align) {
  *size = 16 + xorshift32() % 1008;
  *align = (size_t)4 << (xorshift32() & 3);
}

#define TAIL_HIST_LIMIT 1024u
#define TAIL_HIST_SIZES 3u
#define TAIL_HIST_ALIGNS 4u
#define TAIL_HIST_GROUPS (TAIL_HIST_SIZES * TAIL_HIST_ALIGNS)

static unsigned tail_group(size_t size, size_t align) {
  const unsigned size_band = size < 256 ? 0 : size < 512 ? 1 : 2;
  const unsigned align_band = align < 8 ? 0 : align < 16 ? 1 : align < 32 ? 2 : 3;
  return size_band * TAIL_HIST_ALIGNS + align_band;
}

static unsigned tail_bucket(uint64_t ticks, uint64_t overhead) {
  const uint64_t adjusted = ticks > overhead ? ticks - overhead : 0;
  return adjusted < TAIL_HIST_LIMIT ? (unsigned)adjusted : TAIL_HIST_LIMIT;
}

/* Reconstruct request classes after measurement so classification and
** counter writes cannot change the allocator's cache state between calls. */
static void print_tail_histograms(uint32_t start_rng, const unsigned* initial,
                                  unsigned live, uint64_t overhead) {
  static unsigned counts[2][TAIL_HIST_GROUPS][TAIL_HIST_LIMIT + 1];
  unsigned active[MAX_LIVE];
  memcpy(active, initial, live * sizeof(*active));
  memset(counts, 0, sizeof(counts));
  rng = start_rng;
  for (unsigned k = 0; k < TAIL_OPS; k++) {
    const unsigned slot = k % live;
    counts[1][active[slot]][tail_bucket(tf[k], overhead)]++;
    size_t size, align;
    tail_layout(&size, &align);
    active[slot] = tail_group(size, align);
    counts[0][active[slot]][tail_bucket(ta[k], overhead)]++;
  }

  const unsigned min_size[] = {16, 256, 512};
  const unsigned max_size[] = {255, 511, 1023};
  printf("\"histogram\":{\"tick_limit\":%u,\"groups\":[", TAIL_HIST_LIMIT);
  for (unsigned group = 0; group < TAIL_HIST_GROUPS; group++) {
    const unsigned size_band = group / TAIL_HIST_ALIGNS;
    printf("%s{\"min_size\":%u,\"max_size\":%u,\"requested_alignment\":%u",
           group ? "," : "", min_size[size_band], max_size[size_band],
           4u << (group % TAIL_HIST_ALIGNS));
    for (unsigned op = 0; op < 2; op++) {
      printf(",\"%s\":[", op ? "free" : "alloc");
      const char* separator = "";
      for (unsigned tick = 0; tick <= TAIL_HIST_LIMIT; tick++) {
        if (!counts[op][group][tick]) continue;
        printf("%s[%u,%u]", separator, tick, counts[op][group][tick]);
        separator = ",";
      }
      printf("]");
    }
    printf("}");
  }
  printf("]},");
}

static void print_quantiles(const char* name, uint64_t* v, uint64_t overhead) {
  static const double q[] = {0.5, 0.99, 0.999, 0.9999};
  static const char* const names[] = {"p50", "p99", "p999", "p9999"};
  qsort(v, TAIL_OPS, sizeof(uint64_t), cmp_u64);
  printf("\"%s\":{", name);
  for (unsigned i = 0; i < 4; i++) {
    uint64_t x = v[(size_t)(q[i] * (TAIL_OPS - 1))];
    printf("%s\"%s\":%llu", i ? "," : "", names[i], (unsigned long long)(x > overhead ? x - overhead : 0));
  }
  printf("}");
}

/* Steady-state churn at ~50% occupancy (~66 blocks of ~520 B), each call timed on its own. */
static void print_tail(const bench_alloc_t* a, uint64_t overhead) {
  void* st = a->init(arena, arena_budget(a));
  if (!st) {
    printf("\"tail\":null");
    return;
  }
  rng = 0x12345689u;
  const unsigned live = ARENA_BYTES / (1024 + 8) / 2 * 2;
  unsigned long long failures = 0;
  for (unsigned j = 0; j < live; j++) {
    tail_layout(&slots[j].size, &slots[j].align);
    slots[j].p = a->alloc(st, slots[j].size, slots[j].align);
    failures += slots[j].p == NULL;
  }
  /* Bring allocator paths, slot metadata, and the touched arena into steady state. */
  for (unsigned k = 0; k < TAIL_WARMUP_OPS; k++) {
    slot_t* s = &slots[k % live];
    if (s->p) a->free(st, s->p, s->size, s->align);
    tail_layout(&s->size, &s->align);
    s->p = a->alloc(st, s->size, s->align);
    failures += s->p == NULL;
  }
  const int histogram = getenv("BENCH_TAIL_HISTOGRAM") != NULL;
  const uint32_t start_rng = rng;
  unsigned initial[MAX_LIVE];
  if (histogram) {
    for (unsigned j = 0; j < live; j++) initial[j] = tail_group(slots[j].size, slots[j].align);
  }
#ifdef BENCH_CHURN_PROFILE
  if (churn_replay_pass) churn_profile_replay_begin();
  else churn_profile_begin();
  const unsigned measured_ops = 128000u;
#else
  const unsigned measured_ops = TAIL_OPS;
#endif
  for (unsigned k = 0; k < measured_ops; k++) {
    slot_t* s = &slots[k % live];
#ifdef BENCH_CHURN_PROFILE
    if (s->p) a->free(st, s->p, s->size, s->align);
    tail_layout(&s->size, &s->align);
    s->p = a->alloc(st, s->size, s->align);
#else
    uint64_t f0 = ticks();
    if (s->p) a->free(st, s->p, s->size, s->align);
    uint64_t f1 = ticks();
    tail_layout(&s->size, &s->align);
    uint64_t a0 = ticks();
    s->p = a->alloc(st, s->size, s->align);
    uint64_t a1 = ticks();
    tf[k] = f1 - f0;
    ta[k] = a1 - a0;
#endif
    failures += s->p == NULL;
  }
#ifdef BENCH_CHURN_PROFILE
  churn_profile_end(st);
  if (failures) exit(1);
  for (unsigned j = 0; j < live; ++j)
    if (slots[j].p) a->free(st, slots[j].p, slots[j].size, slots[j].align);
  return;
#endif
  unsigned long long misaligned_slots = 0;
  for (unsigned j = 0; j < live; j++)
    if (slots[j].p) {
      misaligned_slots += (uintptr_t)slots[j].p % slots[j].align != 0;
      a->free(st, slots[j].p, slots[j].size, slots[j].align);
    }
  printf("\"tail\":{\"ops\":%u,\"warmup_ops\":%u,\"failures\":%llu,\"misaligned_slots\":%llu,", TAIL_OPS, TAIL_WARMUP_OPS, failures, misaligned_slots);
  if (histogram) print_tail_histograms(start_rng, initial, live, overhead);
  print_quantiles("alloc", ta, overhead);
  printf(",");
  print_quantiles("free", tf, overhead);
  printf("}");
}

/* Median cost of an empty timed region, and the TSC's step: the smallest nonzero difference
** between two reads (39 ticks on Zen 2, 1 on most Intel parts). */
static void timer_floor(uint64_t* overhead, uint64_t* step) {
  enum { N = 20000 };
  static uint64_t v[N];
  uint64_t min_step = UINT64_MAX;
  for (int i = 0; i < N; i++) {
    uint64_t a = ticks();
    uint64_t b = ticks();
    v[i] = b - a;
    if (v[i] && v[i] < min_step) min_step = v[i];
  }
  qsort(v, N, sizeof(uint64_t), cmp_u64);
  *overhead = v[N / 2];
  *step = min_step == UINT64_MAX ? 0 : min_step;
}

/* ---- Driver ---- */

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

static void print_ranges_header(void) {
  printf("\"ranges\":[");
  for (unsigned r = 0; r < NRANGES; r++)
    printf("%s[%zu,%zu]", r ? "," : "", RANGES[r].min, RANGES[r].min + RANGES[r].mask);
  printf("],");
}

int main(int argc, char** argv) {
  const char* mode = argc > 1 ? argv[1] : "mixed";
  unsigned batches = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 2000;
  unsigned batch = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 10) : 64;
#ifdef BENCH_CHURN_PROFILE
  if (!strcmp(mode, "allocation-tail")) {
    churn_profile_compare_alignment_choices();
    print_tail(&bench_memoman, 0);
    churn_replay_pass = 1;
    print_tail(&bench_memoman, 0);
    churn_profile_print(0, 16, 1023);
    return 0;
  }
  if (strcmp(mode, "churn") || !batches || !batch) {
    fprintf(stderr, "usage: churn-profile churn [batches] [batch]\n");
    return 2;
  }
  range_result_t result;
  for (size_t a = 16; a <= 32; a *= 2) {
    align_mode = a;
    for (unsigned r = 0; r < NRANGES; r++) {
      churn_replay_pass = 0;
      run_range(&bench_memoman, r, batches, batch, &result);
      if (result.init_failed) return 1;
      churn_replay_pass = 1;
      run_range(&bench_memoman, r, batches, batch, &result);
      churn_replay_pass = 0;
      if (result.init_failed) return 1;
      churn_profile_print(a, RANGES[r].min, RANGES[r].min + RANGES[r].mask);
    }
  }
  return 0;
#endif
  int m_mixed = !strcmp(mode, "mixed"), m_natural = !strcmp(mode, "natural"), m_align = !strcmp(mode, "align");
  int m_capacity = !strcmp(mode, "capacity"), m_tail = !strcmp(mode, "tail");
  if (!(m_mixed || m_natural || m_align || m_capacity || m_tail) || batches == 0 || batch == 0) {
    fprintf(stderr, "usage: stress mixed|natural|align|capacity|tail [batches] [batch]\n");
    return 2;
  }

#ifdef BENCH_DUAL_MEMOMAN
  /* Keep one rlsf control at a fixed code address between both memoman variants. */
  const bench_alloc_t* all[] = {&bench_memoman_base, &bench_rlsf, &bench_memoman_new,
                                &bench_tlsf, &bench_o1heap, &bench_umm,
                                &bench_dlmalloc, &bench_glibc};
  if (getenv("BENCH_AB_REVERSE")) {
    all[0] = &bench_memoman_new;
    all[2] = &bench_memoman_base;
  }
#else
  const bench_alloc_t* all[] = {&bench_memoman, &bench_tlsf, &bench_rlsf, &bench_o1heap,
                                &bench_umm, &bench_dlmalloc, &bench_glibc};
#endif
  memset(arena, 0, sizeof(arena)); /* prefault */

  range_result_t res;
  res.samples = malloc(sizeof(double) * batches);
  double* sorted = malloc(sizeof(double) * batches);
  if (!res.samples || !sorted) return 1;

  char cpu[160];
  cpu_model(cpu, sizeof(cpu));
  const char* offset_text = getenv("BENCH_ORDER_OFFSET");
  size_t order_offset = offset_text ? strtoul(offset_text, NULL, 10) : 0u;
  size_t allocator_slots = sizeof(all) / sizeof(all[0]);
  order_offset %= allocator_slots;
  printf("{\"bench\":\"stress\",\"mode\":\"%s\",\"align\":\"%s\",\"arena_bytes\":%u,\"batches\":%u,\"batch\":%u,"
         "\"order_offset\":%zu,\"tsc_hz\":%.0f,\"cpu\":\"%s\",",
         mode, m_natural ? "natural" : "mixed", ARENA_BYTES, batches, batch, order_offset, tsc_hz(), cpu);

  /* Harness cost per range, from the null allocator. It ignores alignment, so one baseline serves every
  ** alignment mode. */
  double null_median[NRANGES];
  uint64_t overhead = 0, step = 0;
  if (m_mixed || m_natural || m_align) {
    align_mode = m_natural ? ALIGN_NATURAL : ALIGN_RANDOM;
    harness_overhead(batches, batch, null_median, &res, sorted);
    print_ranges_header();
    printf("\"harness_ticks\":[");
    for (unsigned r = 0; r < NRANGES; r++) printf("%s%.1f", r ? "," : "", null_median[r]);
    printf("],");
    if (m_align) printf("\"aligns\":[8,16,32],");
  } else if (m_tail) {
    timer_floor(&overhead, &step);
    printf("\"timer_overhead\":%llu,\"tsc_step\":%llu,", (unsigned long long)overhead, (unsigned long long)step);
  }
  printf("\"equal_total_budget\":true,\"allocators\":[");

  int first = 1;
  for (size_t step = 0; step < allocator_slots; step++) {
    size_t i = (step + order_offset) % allocator_slots;
    const bench_alloc_t* a = all[i];
    if (!a) continue;
    /* glibc ignores the arena, so capacity means nothing for it. */
    if (m_capacity && a == &bench_glibc) continue;
    fprintf(stderr, "%s...\n", a->name);
    printf("%s{\"name\":\"%s\",\"version\":\"%s\",\"honors_align\":%d,\"control_bytes\":%zu,", first ? "" : ",",
           a->name, a->version, a->honors_align, a->overhead());
    first = 0;
    if (m_mixed || m_natural) {
      print_ranges(a, batches, batch, null_median, &res, sorted, 1);
    } else if (m_align) {
      printf("\"by_align\":[");
      for (unsigned k = 0; k < NALIGNS; k++) {
        align_mode = ALIGNS[k];
        printf("%s{\"align\":%zu,", k ? "," : "", ALIGNS[k]);
        double mean = print_ranges(a, batches, batch, null_median, &res, sorted, 1);
        printf(",\"mean_median\":%.1f}", mean);
      }
      printf("]");
    } else if (m_capacity) {
      print_capacity(a);
    } else {
      print_tail(a, overhead);
    }
    printf("}");
  }
  printf("]}\n");
  free(res.samples);
  free(sorted);
  return 0;
}
