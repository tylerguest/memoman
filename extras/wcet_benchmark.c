#define _POSIX_C_SOURCE 200809L

/* Inspect free-list and physical block state outside timed regions. */
#include "../src/memoman.c"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#ifndef WCET_ROUNDS
#define WCET_ROUNDS 5u
#endif

#ifndef WCET_BATCH
#define WCET_BATCH 64u
#endif

#ifndef WCET_BATCH_MAX
#define WCET_BATCH_MAX 256u
#endif

typedef struct bench_stats_t {
  uint64_t min;
  uint64_t avg;
  uint64_t max;
  uint64_t p50;
  uint64_t p99;
  uint64_t best_p50;
  uint64_t worst_p99;
} bench_stats_t;

typedef struct bench_result_t {
  int ok;
  bench_stats_t stats;
} bench_result_t;

typedef struct alloc_api_t {
  const char* name;
  void* (*create_with_pool)(void* mem, size_t bytes);
  void (*destroy)(void* alloc);
  void* (*malloc_fn)(void* alloc, size_t bytes);
  void* (*memalign_fn)(void* alloc, size_t align, size_t bytes);
  void* (*realloc_fn)(void* alloc, void* ptr, size_t bytes);
  void (*free_fn)(void* alloc, void* ptr);
  int (*validate_fn)(void* alloc);
  int reset_by_recreate;
} alloc_api_t;

typedef struct bench_ctx_t {
  const alloc_api_t* api;
  void* alloc;
  void* pool;
  size_t pool_bytes;
} bench_ctx_t;

typedef int (*bench_case_fn)(bench_ctx_t* ctx, uint64_t* samples, size_t count);
typedef int (*bench_batch_fn)(bench_ctx_t* ctx, uint64_t* samples, size_t count, size_t batch);

typedef struct bench_case_t {
  const char* name;
  bench_case_fn fn;
  bench_batch_fn batch_fn;
} bench_case_t;

static uint8_t pool[WCET_POOL_BYTES] __attribute__((aligned(16)));
static volatile uintptr_t sink;

static void* memoman_create_with_pool(void* mem, size_t bytes) {
  return mm_create_with_pool(mem, bytes);
}

static void memoman_destroy(void* alloc) {
  mm_destroy(alloc);
}

static void* memoman_malloc(void* alloc, size_t bytes) {
  return mm_malloc(alloc, bytes);
}

static void* memoman_memalign(void* alloc, size_t align, size_t bytes) {
  return mm_memalign(alloc, align, bytes);
}

static void* memoman_realloc(void* alloc, void* ptr, size_t bytes) {
  return mm_realloc(alloc, ptr, bytes);
}

static void memoman_free(void* alloc, void* ptr) {
  mm_free(alloc, ptr);
}

static int memoman_validate(void* alloc) {
  return mm_validate(alloc);
}

static const alloc_api_t memoman_api = {
  "memoman",
  memoman_create_with_pool,
  memoman_destroy,
  memoman_malloc,
  memoman_memalign,
  memoman_realloc,
  memoman_free,
  memoman_validate,
  0,
};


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
  stats.best_p50 = stats.p50;
  stats.worst_p99 = stats.p99;

  for (size_t i = 0; i < count; i++) {
    total += samples[i];
  }

  stats.avg = total / count;
  return stats;
}

static bench_stats_t summarize_rounds(bench_stats_t* rounds, size_t count) {
  bench_stats_t stats = {0};
  uint64_t* p50s = (uint64_t*)malloc(sizeof(uint64_t) * count);
  uint64_t* p99s = (uint64_t*)malloc(sizeof(uint64_t) * count);
  uint64_t total_avg = 0;

  if (!p50s || !p99s || count == 0u) {
    free(p50s);
    free(p99s);
    return stats;
  }

  stats.min = rounds[0].min;
  stats.max = rounds[0].max;
  stats.best_p50 = rounds[0].p50;
  stats.worst_p99 = rounds[0].p99;

  for (size_t i = 0; i < count; i++) {
    if (rounds[i].min < stats.min) stats.min = rounds[i].min;
    if (rounds[i].max > stats.max) stats.max = rounds[i].max;
    if (rounds[i].p50 < stats.best_p50) stats.best_p50 = rounds[i].p50;
    if (rounds[i].p99 > stats.worst_p99) stats.worst_p99 = rounds[i].p99;

    p50s[i] = rounds[i].p50;
    p99s[i] = rounds[i].p99;
    total_avg += rounds[i].avg;
  }

  qsort(p50s, count, sizeof(p50s[0]), cmp_u64);
  qsort(p99s, count, sizeof(p99s[0]), cmp_u64);

  stats.avg = total_avg / count;
  stats.p50 = p50s[count / 2u];
  stats.p99 = p99s[count / 2u];

  free(p50s);
  free(p99s);
  return stats;
}

static int measure_timer_overhead(uint64_t* samples, size_t count, bench_stats_t* out) {
  if (!samples || !out || count == 0u) return 0;

  for (size_t i = 0; i < count; i++) {
    uint64_t start = now_ns();
    uint64_t end = now_ns();
    samples[i] = end - start;
  }

  *out = summarize(samples, count);
  return 1;
}

static int reset_checked(bench_ctx_t* ctx, const char* name) {
  if (ctx->api->reset_by_recreate) {
    ctx->api->destroy(ctx->alloc);
    ctx->alloc = ctx->api->create_with_pool(ctx->pool, ctx->pool_bytes);
    if (!ctx->alloc) {
      fprintf(stderr, "%s: recreate failed\n", name);
      return 0;
    }
    return 1;
  }

  mm_reset(ctx->alloc);
  return 1;
}

static int validate_checked(bench_ctx_t* ctx, const char* name) {
  if (!ctx->api->validate_fn(ctx->alloc)) {
    fprintf(stderr, "%s: validate failed\n", name);
    return 0;
  }
  return 1;
}

static int run_bench_fn(bench_ctx_t* ctx, const bench_case_t* bench, uint64_t* samples, size_t count) {
  if (bench->batch_fn) return bench->batch_fn(ctx, samples, count, WCET_BATCH);
  if (bench->fn) return bench->fn(ctx, samples, count);
  return 0;
}

static int bench_malloc_higher_tier(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  const size_t request = 40;
  int request_fl, request_sl;
  mapping_insert(align_size(request), &request_fl, &request_sl);

  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "malloc_higher_tier")) return 0;
    mm_t heap = ctx->alloc;
    tlsf_block_t* first = pool_first_block(mm_get_pool(heap));
    int free_fl, free_sl;
    mapping_insert(block_size(first), &free_fl, &free_sl);
    if (free_fl <= request_fl || heap->fl_bitmap != (1u << free_fl) ||
        heap->sl_bitmap[request_fl] || heap->blocks[free_fl][free_sl] != first) return 0;

    uint64_t start = now_ns();
    void* p = ctx->api->malloc_fn(ctx->alloc, request);
    uint64_t end = now_ns();

    if (p != block_to_user(first)) return 0;
    samples[i] = end - start;
    ctx->api->free_fn(ctx->alloc, p);
    if (!validate_checked(ctx, "malloc_higher_tier")) return 0;
  }
  return 1;
}

static int bench_malloc_same_bin_fallback(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  static uint8_t control[sizeof(struct mm_allocator)] __attribute__((aligned(64)));
  static uint8_t arena[8192] __attribute__((aligned(64)));
  const size_t size = align_size(4096);
  tlsf_block_t* first = pool_first_block((mm_pool_t)arena);
  const size_t bytes = (uintptr_t)first - (uintptr_t)arena + 2 * BLOCK_HEADER_OVERHEAD + size;
  int fl, sl;
  mapping_insert(size, &fl, &sl);
  /* A request inside the class rounds up during good-fit search. */
  if (!fl || !(size & (((size_t)1 << (fl + MM_ALIGN_SHIFT - 1)) - 1))) return 0;

  mm_t heap = mm_create(control);
  if (!heap || !mm_add_pool(heap, arena, bytes)) return 0;
  for (size_t i = 0; i < count; i++) {
    if (heap->fl_bitmap != (1u << fl) || heap->sl_bitmap[fl] != (1u << sl) ||
        heap->blocks[fl][sl] != first || block_size(first) != size) return 0;

    uint64_t start = now_ns();
    void* p = ctx->api->malloc_fn(heap, size);
    uint64_t end = now_ns();

    if (p != block_to_user(first) || heap->fl_bitmap) return 0;
    samples[i] = end - start;
    ctx->api->free_fn(heap, p);
    if (!mm_validate(heap)) return 0;
  }
  return 1;
}

static int bench_free_coalesce2(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "free_coalesce2")) return 0;

    void* a = ctx->api->malloc_fn(ctx->alloc, 512u);
    void* b = ctx->api->malloc_fn(ctx->alloc, 512u);
    void* c = ctx->api->malloc_fn(ctx->alloc, 512u);
    void* guard = ctx->api->malloc_fn(ctx->alloc, 512u);
    if (!a || !b || !c || !guard) return 0;

    tlsf_block_t* merged = user_to_block(a);
    tlsf_block_t* middle = user_to_block(b);
    ctx->api->free_fn(ctx->alloc, a);
    ctx->api->free_fn(ctx->alloc, c);
    if (!block_is_prev_free(middle) || !block_is_free(block_next(middle))) return 0;

    uint64_t start = now_ns();
    ctx->api->free_fn(ctx->alloc, b);
    uint64_t end = now_ns();

    if (!block_is_free(merged) || block_next(merged) != user_to_block(guard)) return 0;
    samples[i] = end - start;
    sink ^= (uintptr_t)b;

    ctx->api->free_fn(ctx->alloc, guard);
    if (!validate_checked(ctx, "free_coalesce2")) return 0;
  }

  return 1;
}

static int bench_malloc_small(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "malloc_small")) return 0;

    void* warm = ctx->api->malloc_fn(ctx->alloc, 64u);
    if (!warm) return 0;
    ctx->api->free_fn(ctx->alloc, warm);

    uint64_t start = now_ns();
    void* p = ctx->api->malloc_fn(ctx->alloc, 64u);
    uint64_t end = now_ns();

    if (!p) return 0;
    sink ^= (uintptr_t)p;
    samples[i] = end - start;

    ctx->api->free_fn(ctx->alloc, p);
  }

  return validate_checked(ctx, "malloc_small");
}

static int bench_free_no_coalesce(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "free_no_coalesce")) return 0;

    void* a = ctx->api->malloc_fn(ctx->alloc, 512u);
    void* b = ctx->api->malloc_fn(ctx->alloc, 512u);
    void* c = ctx->api->malloc_fn(ctx->alloc, 512u);
    if (!a || !b || !c) return 0;

    uint64_t start = now_ns();
    ctx->api->free_fn(ctx->alloc, b);
    uint64_t end = now_ns();

    samples[i] = end - start;
    sink ^= (uintptr_t)b;

    ctx->api->free_fn(ctx->alloc, a);
    ctx->api->free_fn(ctx->alloc, c);
  }

  return validate_checked(ctx, "free_no_coalesce");
}

static int bench_memalign_padded(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  const size_t align = ALIGNMENT < 64 ? 64 : 2 * ALIGNMENT;
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "memalign_padded")) return 0;

    tlsf_block_t* source = pool_first_block(mm_get_pool(ctx->alloc));
    void* guard = NULL;
    if ((uintptr_t)block_to_user(source) % align == 0) {
      guard = ctx->api->malloc_fn(ctx->alloc, mm_block_size_min());
      if (!guard) return 0;
      source = block_next(user_to_block(guard));
    }
    void* base = block_to_user(source);
    if (!block_is_free(source) || (uintptr_t)base % align == 0) return 0;

    uint64_t start = now_ns();
    void* p = ctx->api->memalign_fn(ctx->alloc, align, 256);
    uint64_t end = now_ns();

    if (!p || p == base || (uintptr_t)p % align || user_to_block(p) != source) return 0;
    samples[i] = end - start;
    ctx->api->free_fn(ctx->alloc, p);
    if (guard) ctx->api->free_fn(ctx->alloc, guard);
    if (!validate_checked(ctx, "memalign_padded")) return 0;
  }
  return 1;
}

static int bench_realloc_grow_inplace(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "realloc_grow_inplace")) return 0;

    void* a = ctx->api->malloc_fn(ctx->alloc, 256u);
    void* b = ctx->api->malloc_fn(ctx->alloc, 512u);
    if (!a || !b) return 0;
    ctx->api->free_fn(ctx->alloc, b);

    uint64_t start = now_ns();
    void* grown = ctx->api->realloc_fn(ctx->alloc, a, 512u);
    uint64_t end = now_ns();

    if (!grown) return 0;
    if (grown != a) {
      fprintf(stderr, "mm_realloc_grow_inplace: pointer moved\n");
      return 0;
    }

    sink ^= (uintptr_t)grown;
    samples[i] = end - start;

    ctx->api->free_fn(ctx->alloc, grown);
  }

  return validate_checked(ctx, "realloc_grow_inplace");
}

static int bench_realloc_move(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "realloc_move")) return 0;

    void* a = ctx->api->malloc_fn(ctx->alloc, 256u);
    void* guard = ctx->api->malloc_fn(ctx->alloc, 512u);
    if (!a || !guard) return 0;

    uint64_t start = now_ns();
    void* moved = ctx->api->realloc_fn(ctx->alloc, a, 1024u);
    uint64_t end = now_ns();

    if (!moved) return 0;

    sink ^= (uintptr_t)moved;
    samples[i] = end - start;

    ctx->api->free_fn(ctx->alloc, moved);
    ctx->api->free_fn(ctx->alloc, guard);
  }

  return validate_checked(ctx, "realloc_move");
}

static int bench_malloc_after_realloc_guard(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "malloc_after_guard")) return 0;

    void* a = ctx->api->malloc_fn(ctx->alloc, 256u);
    void* guard = ctx->api->malloc_fn(ctx->alloc, 512u);
    if (!a || !guard) return 0;

    uint64_t start = now_ns();
    void* moved = ctx->api->malloc_fn(ctx->alloc, 1024u);
    uint64_t end = now_ns();

    if (!moved) return 0;

    sink ^= (uintptr_t)moved;
    samples[i] = end - start;

    ctx->api->free_fn(ctx->alloc, moved);
    ctx->api->free_fn(ctx->alloc, a);
    ctx->api->free_fn(ctx->alloc, guard);
  }

  return validate_checked(ctx, "malloc_after_guard");
}

static int bench_free_realloc_source(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "free_realloc_source")) return 0;

    void* a = ctx->api->malloc_fn(ctx->alloc, 256u);
    void* guard = ctx->api->malloc_fn(ctx->alloc, 512u);
    void* moved = ctx->api->malloc_fn(ctx->alloc, 1024u);
    if (!a || !guard || !moved) return 0;

    uint64_t start = now_ns();
    ctx->api->free_fn(ctx->alloc, a);
    uint64_t end = now_ns();

    sink ^= (uintptr_t)a;
    samples[i] = end - start;

    ctx->api->free_fn(ctx->alloc, moved);
    ctx->api->free_fn(ctx->alloc, guard);
  }

  return validate_checked(ctx, "free_realloc_source");
}

static int bench_memcpy_256(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "memcpy_256")) return 0;

    void* src = ctx->api->malloc_fn(ctx->alloc, 256u);
    void* dst = ctx->api->malloc_fn(ctx->alloc, 1024u);
    if (!src || !dst) return 0;

    uint64_t start = now_ns();
    memcpy(dst, src, 256u);
    uint64_t end = now_ns();

    sink ^= (uintptr_t)dst;
    samples[i] = end - start;

    ctx->api->free_fn(ctx->alloc, dst);
    ctx->api->free_fn(ctx->alloc, src);
  }

  return validate_checked(ctx, "memcpy_256");
}

static int bench_realloc_move_manual(bench_ctx_t* ctx, uint64_t* samples, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "realloc_move_manual")) return 0;

    void* a = ctx->api->malloc_fn(ctx->alloc, 256u);
    void* guard = ctx->api->malloc_fn(ctx->alloc, 512u);
    if (!a || !guard) return 0;

    uint64_t start = now_ns();
    void* moved = ctx->api->malloc_fn(ctx->alloc, 1024u);
    if (moved) {
      memcpy(moved, a, 256u);
      ctx->api->free_fn(ctx->alloc, a);
    }
    uint64_t end = now_ns();

    if (!moved) return 0;

    sink ^= (uintptr_t)moved;
    samples[i] = end - start;

    ctx->api->free_fn(ctx->alloc, moved);
    ctx->api->free_fn(ctx->alloc, guard);
  }

  return validate_checked(ctx, "realloc_move_manual");
}

static int bench_memcpy_256_batch(bench_ctx_t* ctx, uint64_t* samples, size_t count, size_t batch) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "memcpy_256_batch")) return 0;

    void* src = ctx->api->malloc_fn(ctx->alloc, 256u);
    void* dst = ctx->api->malloc_fn(ctx->alloc, 1024u);
    if (!src || !dst) return 0;

    uint64_t start = now_ns();
    for (size_t j = 0; j < batch; j++) {
      memcpy(dst, src, 256u);
    }
    uint64_t end = now_ns();

    sink ^= (uintptr_t)dst;
    samples[i] = (end - start) / batch;

    ctx->api->free_fn(ctx->alloc, dst);
    ctx->api->free_fn(ctx->alloc, src);
  }

  return validate_checked(ctx, "memcpy_256_batch");
}

static int bench_malloc_free_small_batch(bench_ctx_t* ctx, uint64_t* samples, size_t count, size_t batch) {
  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "malloc_free_small_batch")) return 0;

    uint64_t start = now_ns();
    for (size_t j = 0; j < batch; j++) {
      void* p = ctx->api->malloc_fn(ctx->alloc, 64u);
      if (!p) return 0;
      sink ^= (uintptr_t)p;
      ctx->api->free_fn(ctx->alloc, p);
    }
    uint64_t end = now_ns();

    samples[i] = (end - start) / batch;
  }

  return validate_checked(ctx, "malloc_free_small_batch");
}

/* Match the two cases by using identical holes and keeping live guards between
 * them. Both allocations split a hole, and each free merges its remainder. */
static int bench_alignment_batch(bench_ctx_t* ctx, uint64_t* samples, size_t count,
                                 size_t batch, int padded, int time_free) {
  tlsf_block_t* holes[WCET_BATCH_MAX];
  void* ptrs[WCET_BATCH_MAX];
  if (!batch || batch > WCET_BATCH_MAX || ALIGNMENT != 16) return 0;

  for (size_t i = 0; i < count; i++) {
    mm_reset(ctx->alloc);
    tlsf_block_t* first = pool_first_block(mm_get_pool(ctx->alloc));
    if ((uintptr_t)block_to_user(first) % 32 == 0 && !mm_malloc(ctx->alloc, 40)) return 0;
    for (size_t j = 0; j < batch; j++) {
      void* slot = mm_malloc(ctx->alloc, 320);
      if (!slot || (uintptr_t)slot % 32 != 16 || !mm_malloc(ctx->alloc, 40)) return 0;
      holes[j] = user_to_block(slot);
    }
    for (size_t j = 0; j < batch; j++) mm_free(ctx->alloc, block_to_user(holes[j]));

    const uint64_t alloc_start = now_ns();
    if (padded) {
      for (size_t j = 0; j < batch; j++) ptrs[j] = mm_memalign(ctx->alloc, 32, 256);
    } else {
      for (size_t j = 0; j < batch; j++) ptrs[j] = mm_malloc(ctx->alloc, 256);
    }
    const uint64_t alloc_end = now_ns();

    for (size_t j = 0; j < batch; j++) {
      char* base = block_to_user(holes[batch - 1 - j]);
      if (ptrs[j] != base + (padded ? 16 : 0) ||
          !block_is_free(block_next(user_to_block(ptrs[j])))) return 0;
    }

    const uint64_t free_start = now_ns();
    for (size_t j = 0; j < batch; j++) mm_free(ctx->alloc, ptrs[j]);
    const uint64_t free_end = now_ns();
    samples[i] = (time_free ? free_end - free_start : alloc_end - alloc_start) / batch;

    for (size_t j = 0; j < batch; j++) {
      if (!block_is_free(holes[j]) || block_size(holes[j]) != align_size(320)) return 0;
    }
    if (!validate_checked(ctx, "alignment_batch")) return 0;
  }
  return 1;
}

static int bench_malloc_matched_batch(bench_ctx_t* ctx, uint64_t* out, size_t count, size_t batch) {
  return bench_alignment_batch(ctx, out, count, batch, 0, 0);
}

static int bench_memalign32_matched_batch(bench_ctx_t* ctx, uint64_t* out, size_t count, size_t batch) {
  return bench_alignment_batch(ctx, out, count, batch, 1, 0);
}

static int bench_free_natural_matched_batch(bench_ctx_t* ctx, uint64_t* out, size_t count, size_t batch) {
  return bench_alignment_batch(ctx, out, count, batch, 0, 1);
}

static int bench_free_padded_matched_batch(bench_ctx_t* ctx, uint64_t* out, size_t count, size_t batch) {
  return bench_alignment_batch(ctx, out, count, batch, 1, 1);
}

static int bench_free_no_coalesce_batch(bench_ctx_t* ctx, uint64_t* samples, size_t count, size_t batch) {
  void* a[WCET_BATCH_MAX];
  void* b[WCET_BATCH_MAX];
  void* c[WCET_BATCH_MAX];

  if (batch > WCET_BATCH_MAX) return 0;

  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "free_no_coalesce_batch")) return 0;

    for (size_t j = 0; j < batch; j++) {
      a[j] = ctx->api->malloc_fn(ctx->alloc, 512u);
      b[j] = ctx->api->malloc_fn(ctx->alloc, 512u);
      c[j] = ctx->api->malloc_fn(ctx->alloc, 512u);
      if (!a[j] || !b[j] || !c[j]) return 0;
    }

    uint64_t start = now_ns();
    for (size_t j = 0; j < batch; j++) {
      ctx->api->free_fn(ctx->alloc, b[j]);
      sink ^= (uintptr_t)b[j];
    }
    uint64_t end = now_ns();

    samples[i] = (end - start) / batch;

    for (size_t j = 0; j < batch; j++) {
      ctx->api->free_fn(ctx->alloc, a[j]);
      ctx->api->free_fn(ctx->alloc, c[j]);
    }
  }

  return validate_checked(ctx, "free_no_coalesce_batch");
}

static int bench_free_coalesce2_batch(bench_ctx_t* ctx, uint64_t* samples, size_t count, size_t batch) {
  void* a[WCET_BATCH_MAX];
  void* b[WCET_BATCH_MAX];
  void* c[WCET_BATCH_MAX];
  void* guard[WCET_BATCH_MAX];

  if (batch > WCET_BATCH_MAX) return 0;

  for (size_t i = 0; i < count; i++) {
    if (!reset_checked(ctx, "free_coalesce2_batch")) return 0;

    for (size_t j = 0; j < batch; j++) {
      a[j] = ctx->api->malloc_fn(ctx->alloc, 512u);
      b[j] = ctx->api->malloc_fn(ctx->alloc, 512u);
      c[j] = ctx->api->malloc_fn(ctx->alloc, 512u);
      guard[j] = ctx->api->malloc_fn(ctx->alloc, 512u);
      if (!a[j] || !b[j] || !c[j] || !guard[j]) return 0;
    }

    for (size_t j = 0; j < batch; j++) {
      ctx->api->free_fn(ctx->alloc, a[j]);
      ctx->api->free_fn(ctx->alloc, c[j]);
    }

    uint64_t start = now_ns();
    for (size_t j = 0; j < batch; j++) {
      ctx->api->free_fn(ctx->alloc, b[j]);
      sink ^= (uintptr_t)b[j];
    }
    uint64_t end = now_ns();

    samples[i] = (end - start) / batch;

    for (size_t j = 0; j < batch; j++) {
      ctx->api->free_fn(ctx->alloc, guard[j]);
    }
  }

  return validate_checked(ctx, "free_coalesce2_batch");
}

static int run_case(bench_ctx_t* ctx, const bench_case_t* bench, uint64_t* samples, bench_result_t* result) {
  bench_stats_t* rounds = NULL;
  uint64_t* warmup = NULL;

  result->ok = 0;

  if (WCET_WARMUP > 0u) {
    warmup = (uint64_t*)malloc(sizeof(uint64_t) * WCET_WARMUP);
    if (!warmup) {
      fprintf(stderr, "failed to allocate warmup buffer\n");
      return 0;
    }

    if (!run_bench_fn(ctx, bench, warmup, WCET_WARMUP)) {
      free(warmup);
      return 0;
    }
    free(warmup);
  }

  rounds = (bench_stats_t*)calloc(WCET_ROUNDS, sizeof(rounds[0]));
  if (!rounds) {
    fprintf(stderr, "failed to allocate round stats\n");
    return 0;
  }

  for (size_t round = 0; round < WCET_ROUNDS; round++) {
    if (!run_bench_fn(ctx, bench, samples, WCET_SAMPLES)) {
      free(rounds);
      return 0;
    }

    rounds[round] = summarize(samples, WCET_SAMPLES);
  }

  result->stats = summarize_rounds(rounds, WCET_ROUNDS);
  result->ok = 1;

  free(rounds);
  return 1;
}

static int run_backend(const alloc_api_t* api, void* backend_pool, const bench_case_t* benches, size_t bench_count, uint64_t* samples, bench_result_t* results) {
  bench_ctx_t ctx;
  ctx.api = api;
  ctx.pool = backend_pool;
  ctx.pool_bytes = WCET_POOL_BYTES;
  ctx.alloc = api->create_with_pool(ctx.pool, ctx.pool_bytes);
  if (!ctx.alloc) {
    fprintf(stderr, "%s: create_with_pool failed\n", api->name);
    return 0;
  }

  for (size_t i = 0; i < bench_count; i++) {
    if (!run_case(&ctx, &benches[i], samples, &results[i])) {
      fprintf(stderr, "%s %s failed\n", api->name, benches[i].name);
      api->destroy(ctx.alloc);
      return 0;
    }
  }

  if (!api->validate_fn(ctx.alloc)) {
    fprintf(stderr, "%s: final validate failed\n", api->name);
    api->destroy(ctx.alloc);
    return 0;
  }

  api->destroy(ctx.alloc);
  return 1;
}


static void print_single_backend_results(const bench_case_t* benches, const bench_result_t* results, size_t count) {
  printf("%-26s %10s %10s %10s %10s %10s %10s %10s\n",
    "operation", "min(ns)", "avg(ns)", "max(ns)", "p50(ns)", "p99(ns)", "best_p50", "worst_p99");
  for (size_t i = 0; i < count; i++) {
    const bench_stats_t* s = &results[i].stats;
    printf("%-26s %10llu %10llu %10llu %10llu %10llu %10llu %10llu\n",
      benches[i].name,
      (unsigned long long)s->min,
      (unsigned long long)s->avg,
      (unsigned long long)s->max,
      (unsigned long long)s->p50,
      (unsigned long long)s->p99,
      (unsigned long long)s->best_p50,
      (unsigned long long)s->worst_p99);
  }
}


int main(void) {
  static const bench_case_t core_benches[] = {
    {"malloc_higher_tier", bench_malloc_higher_tier, NULL},
    {"malloc_same_bin_fallback", bench_malloc_same_bin_fallback, NULL},
    {"free_coalesce2", bench_free_coalesce2, NULL},
    {"malloc_small", bench_malloc_small, NULL},
    {"free_no_coalesce", bench_free_no_coalesce, NULL},
    {"memalign_padded", bench_memalign_padded, NULL},
    {"realloc_grow_inplace", bench_realloc_grow_inplace, NULL},
    {"realloc_move", bench_realloc_move, NULL},
  };

  static const bench_case_t attribution_benches[] = {
    {"malloc_after_guard", bench_malloc_after_realloc_guard, NULL},
    {"free_realloc_source", bench_free_realloc_source, NULL},
    {"memcpy_256", bench_memcpy_256, NULL},
    {"realloc_move_manual", bench_realloc_move_manual, NULL},
  };

  static const bench_case_t batched_benches[] = {
    {"memcpy_256_batch", NULL, bench_memcpy_256_batch},
    {"malloc_free_small_batch", NULL, bench_malloc_free_small_batch},
    {"free_no_coalesce_batch", NULL, bench_free_no_coalesce_batch},
    {"free_coalesce2_batch", NULL, bench_free_coalesce2_batch},
    {"malloc_matched_batch", NULL, bench_malloc_matched_batch},
    {"memalign32_matched_batch", NULL, bench_memalign32_matched_batch},
    {"free_natural_matched_batch", NULL, bench_free_natural_matched_batch},
    {"free_padded_matched_batch", NULL, bench_free_padded_matched_batch},
  };

  const size_t core_count = sizeof(core_benches) / sizeof(core_benches[0]);
  const size_t attribution_count = sizeof(attribution_benches) / sizeof(attribution_benches[0]);
  size_t batched_count = sizeof(batched_benches) / sizeof(batched_benches[0]);
  /* The last four fixtures require 16 B natural alignment to force 32 B padding. */
  if (ALIGNMENT != 16) batched_count -= 4;
  uint64_t* samples = (uint64_t*)malloc(sizeof(uint64_t) * WCET_SAMPLES);
  bench_result_t* memoman_core = (bench_result_t*)calloc(core_count, sizeof(bench_result_t));
  bench_result_t* memoman_attribution = (bench_result_t*)calloc(attribution_count, sizeof(bench_result_t));
  bench_result_t* memoman_batched = (bench_result_t*)calloc(batched_count, sizeof(bench_result_t));
  bench_stats_t timer_stats = {0};

  if (!samples) {
    fprintf(stderr, "failed to allocate sample buffer\n");
    return 1;
  }

  if (!memoman_core || !memoman_attribution || !memoman_batched) {
    fprintf(stderr, "failed to allocate result buffers\n");
    free(samples);
    free(memoman_core);
    free(memoman_attribution);
    free(memoman_batched);
    return 1;
  }

  if (!measure_timer_overhead(samples, WCET_SAMPLES, &timer_stats)) {
    fprintf(stderr, "failed to measure timer overhead\n");
    free(samples);
    free(memoman_core);
    free(memoman_attribution);
    free(memoman_batched);
    return 1;
  }

  printf("memoman WCET-style benchmark\n");
  printf("pool=%u bytes samples=%u warmup=%u rounds=%u batch=%u", WCET_POOL_BYTES, WCET_SAMPLES, WCET_WARMUP, WCET_ROUNDS, WCET_BATCH);
  printf("\n\n");
  printf("timer_overhead_p50=%llu timer_overhead_p99=%llu\n",
    (unsigned long long)timer_stats.p50,
    (unsigned long long)timer_stats.p99);
  printf("Observed latency includes timer overhead and scheduling noise. These samples do not establish a WCET bound.\n\n");

  if (!run_backend(&memoman_api, pool, core_benches, core_count, samples, memoman_core)) {
    free(samples);
    free(memoman_core);
    free(memoman_attribution);
    free(memoman_batched);
    return 1;
  }

  if (!run_backend(&memoman_api, pool, attribution_benches, attribution_count, samples, memoman_attribution)) {
    free(samples);
    free(memoman_core);
    free(memoman_attribution);
    free(memoman_batched);
    return 1;
  }

  if (!run_backend(&memoman_api, pool, batched_benches, batched_count, samples, memoman_batched)) {
    free(samples);
    free(memoman_core);
    free(memoman_attribution);
    free(memoman_batched);
    return 1;
  }

  printf("Core\n");
  print_single_backend_results(core_benches, memoman_core, core_count);
  printf("\nRealloc attribution\n");
  print_single_backend_results(attribution_benches, memoman_attribution, attribution_count);
  printf("\nBatched timing\n");
  print_single_backend_results(batched_benches, memoman_batched, batched_count);

  free(samples);
  free(memoman_core);
  free(memoman_attribution);
  free(memoman_batched);
  return (int)(sink & 0u);
}
