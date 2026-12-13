#define _POSIX_C_SOURCE 200809L

/* SPDX-License-Identifier: MIT */
/* Focused, Memoman-internal edge fixtures; setup and validation stay untimed. */
#include "../src/memoman.c"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(CLOCK_MONOTONIC_RAW)
#define PATH_TIMER_METHOD "clock_gettime(CLOCK_MONOTONIC_RAW)"
#else
#define PATH_TIMER_METHOD "clock_gettime(CLOCK_MONOTONIC)"
#endif

#ifndef PATH_EDGE_SAMPLES
#define PATH_EDGE_SAMPLES 5000u
#endif

#define SMALL_ARENA_BYTES 4096u
#define POOL_ARENA_BYTES 8192u
#define MAX_SAMPLES 1000000u

static unsigned char split_control[sizeof(struct mm_allocator)] __attribute__((aligned(64)));
static unsigned char split_arena[SMALL_ARENA_BYTES] __attribute__((aligned(64)));
static unsigned char free_control[sizeof(struct mm_allocator)] __attribute__((aligned(64)));
static unsigned char free_arena[SMALL_ARENA_BYTES] __attribute__((aligned(64)));
static unsigned char pool_control[sizeof(struct mm_allocator)] __attribute__((aligned(64)));
static unsigned char pool_base[POOL_ARENA_BYTES] __attribute__((aligned(64)));
static unsigned char pool_extra[POOL_ARENA_BYTES] __attribute__((aligned(64)));
static uint64_t samples[MAX_SAMPLES];

typedef struct result_t {
  const char* operation;
  const char* fixture_state;
  size_t pool_bytes;
  int correctness;
} result_t;
typedef int (*fixture_fn)(uint64_t*);

static uint64_t run_id;
static uint64_t timer_pair_p50_ns;
static uint64_t timer_pair_p99_ns;

static uint64_t now_ns(void) {
  struct timespec ts;
#if defined(CLOCK_MONOTONIC_RAW)
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) != 0) return 0;
#else
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
#endif
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int compare_u64(const void* lhs, const void* rhs) {
  const uint64_t a = *(const uint64_t*)lhs;
  const uint64_t b = *(const uint64_t*)rhs;
  return (a > b) - (a < b);
}

static void measure_timer_pair(size_t count) {
  for (size_t i = 0; i < count; i++) {
    const uint64_t start = now_ns();
    const uint64_t end = now_ns();
    samples[i] = end >= start ? end - start : 0;
  }
  qsort(samples, count, sizeof(samples[0]), compare_u64);
  timer_pair_p50_ns = samples[(count - 1u) / 2u];
  timer_pair_p99_ns = samples[((count - 1u) * 99u) / 100u];
}

static size_t pool_bytes_for_payload(mm_pool_t pool, size_t payload) {
  const size_t first_offset = (size_t)((uintptr_t)pool_first_block(pool) - (uintptr_t)pool);
  return first_offset + 2 * BLOCK_HEADER_OVERHEAD + payload;
}

static mm_t make_exact_pool(unsigned char* control, unsigned char* arena, size_t payload) {
  mm_t heap = mm_create(control);
  if (!heap) return NULL;
  if (!mm_add_pool(heap, arena, pool_bytes_for_payload((mm_pool_t)arena, payload))) return NULL;
  if (block_size(pool_first_block((mm_pool_t)arena)) != payload) return NULL;
  return heap;
}

static int run_split_minimum_case(size_t request, size_t initial_payload, uint64_t* out_ns) {
  if (initial_payload > sizeof(split_arena)) return 0;
  const size_t pool_bytes = pool_bytes_for_payload((mm_pool_t)split_arena, initial_payload);
  if (pool_bytes > sizeof(split_arena)) return 0;
  mm_t heap = mm_create(split_control);
  if (!heap || !mm_add_pool(heap, split_arena, pool_bytes)) return 0;
  tlsf_block_t* initial = pool_first_block((mm_pool_t)split_arena);
  if (block_size(initial) != initial_payload || !block_can_split(initial, request) ||
      initial_payload != request + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE) return 0;

  const uint64_t start = now_ns();
  void* ptr = mm_malloc(heap, request);
  const uint64_t end = now_ns();
  if (!ptr || ptr != block_to_user(initial) || end < start) return 0;
  *out_ns = end - start;

  if (block_size(initial) != request) return 0;
  tlsf_block_t* remainder = block_next(initial);
  if (remainder == pool_epilogue((mm_pool_t)split_arena) ||
      !block_is_free(remainder) || block_size(remainder) != TLSF_MIN_BLOCK_SIZE ||
      block_next(remainder) != pool_epilogue((mm_pool_t)split_arena)) return 0;
  /* The minimum-sized free remainder must itself be reusable. */
  void* rest = mm_malloc(heap, TLSF_MIN_BLOCK_SIZE);
  if (rest != block_to_user(remainder)) return 0;
  return mm_validate(heap);
}

static int run_split_no_split_case(size_t request, size_t initial_payload, uint64_t* out_ns) {
  const size_t pool_bytes = pool_bytes_for_payload((mm_pool_t)split_arena, initial_payload);
  if (pool_bytes > sizeof(split_arena)) return 0;
  mm_t heap = mm_create(split_control);
  if (!heap || !mm_add_pool(heap, split_arena, pool_bytes)) return 0;
  tlsf_block_t* initial = pool_first_block((mm_pool_t)split_arena);
  if (block_size(initial) != initial_payload ||
      initial_payload < request ||
      initial_payload >= request + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE) return 0;

  const uint64_t start = now_ns();
  void* ptr = mm_malloc(heap, request);
  const uint64_t end = now_ns();
  if (!ptr || ptr != block_to_user(initial) || end < start) return 0;
  *out_ns = end - start;
  return block_size(initial) == initial_payload &&
         block_next(initial) == pool_epilogue((mm_pool_t)split_arena) && mm_validate(heap);
}

enum free_order { REMOVE_HEAD, REMOVE_NONHEAD };

static int run_free_removal(enum free_order order, uint64_t* out_ns) {
  const size_t q = align_size(256u);
  const size_t exact_payload = 5u * q + 4u * BLOCK_HEADER_OVERHEAD;
  mm_t heap = make_exact_pool(free_control, free_arena, exact_payload);
  if (!heap) return 0;
  void* blocks[5];
  for (size_t i = 0; i < 5; i++) {
    blocks[i] = mm_malloc(heap, q);
    if (!blocks[i] || block_size(user_to_block(blocks[i])) != q) return 0;
  }
  tlsf_block_t* a = user_to_block(blocks[0]);
  tlsf_block_t* b = user_to_block(blocks[1]);
  tlsf_block_t* c = user_to_block(blocks[2]);
  tlsf_block_t* d = user_to_block(blocks[3]);
  tlsf_block_t* e = user_to_block(blocks[4]);
  if (block_next(a) != b || block_next(b) != c || block_next(c) != d ||
      block_next(d) != e || block_next(e) != pool_epilogue((mm_pool_t)free_arena)) return 0;

  int fl_b, sl_b, fl_d, sl_d;
  mapping_insert(block_size(b), &fl_b, &sl_b);
  mapping_insert(block_size(d), &fl_d, &sl_d);
  if (fl_b != fl_d || sl_b != sl_d) return 0;

  if (order == REMOVE_HEAD) {
    mm_free(heap, blocks[3]); /* D enters first. */
    mm_free(heap, blocks[1]); /* B becomes head; removing B preserves D. */
    if (b->prev_free != &heap->block_null || b->next_free != d ||
        heap->blocks[fl_b][sl_b] != b) return 0;
  } else {
    mm_free(heap, blocks[1]); /* B enters first. */
    mm_free(heap, blocks[3]); /* D becomes head; B is now non-head. */
    if (d->prev_free != &heap->block_null || d->next_free != b ||
        b->prev_free != d || b->next_free != &heap->block_null ||
        heap->blocks[fl_b][sl_b] != d) return 0;
  }
  if (!block_is_free(b) || block_is_prev_free(b) || block_is_free(c) ||
      !(heap->sl_bitmap[fl_b] & (1u << sl_b))) return 0;

  const uint64_t start = now_ns();
  mm_free(heap, blocks[0]); /* Coalesces right and removes B from its list. */
  const uint64_t end = now_ns();
  if (end < start) return 0;
  *out_ns = end - start;

  tlsf_block_t* merged = a;
  if (!block_is_free(merged) || block_size(merged) != 2u * q + BLOCK_HEADER_OVERHEAD ||
      block_next(merged) != c || heap->blocks[fl_b][sl_b] != d ||
      d->prev_free != &heap->block_null || d->next_free != &heap->block_null ||
      !(heap->sl_bitmap[fl_b] & (1u << sl_b))) return 0;
  return mm_validate(heap);
}

static int setup_two_pools(mm_t* heap_out, mm_pool_t* base_out, mm_pool_t* extra_out) {
  mm_t heap = mm_create(pool_control);
  if (!heap) return 0;
  mm_pool_t base = mm_add_pool(heap, pool_base, sizeof(pool_base));
  if (!base) return 0;
  mm_pool_t extra = mm_add_pool(heap, pool_extra, sizeof(pool_extra));
  if (!extra) return 0;
  if (heap->pools != base || base->next != extra || extra->next != NULL || !mm_validate(heap)) return 0;
  *heap_out = heap;
  *base_out = base;
  *extra_out = extra;
  return 1;
}

static int run_pool_add(uint64_t* out_ns) {
  mm_t heap = mm_create(pool_control);
  if (!heap) return 0;
  mm_pool_t base = mm_add_pool(heap, pool_base, sizeof(pool_base));
  if (!base || !mm_validate(heap)) return 0;
  const size_t before = heap->total_pool_size;
  const uint64_t start = now_ns();
  mm_pool_t extra = mm_add_pool(heap, pool_extra, sizeof(pool_extra));
  const uint64_t end = now_ns();
  if (!extra || end < start) return 0;
  *out_ns = end - start;
  return heap->pools == base && base->next == extra && extra->next == NULL &&
         heap->total_pool_size > before && mm_validate(heap);
}

static int run_pool_remove(uint64_t* out_ns) {
  mm_t heap;
  mm_pool_t base, extra;
  if (!setup_two_pools(&heap, &base, &extra)) return 0;
  const size_t before = heap->total_pool_size;
  const uint64_t start = now_ns();
  const int removed = mm_remove_pool(heap, extra);
  const uint64_t end = now_ns();
  if (!removed || end < start) return 0;
  *out_ns = end - start;
  return heap->pools == base && base->next == NULL && heap->total_pool_size < before && mm_validate(heap);
}

static int run_pool_reject_live(uint64_t* out_ns) {
  mm_t heap;
  mm_pool_t base, extra;
  if (!setup_two_pools(&heap, &base, &extra)) return 0;
  void* ptr = mm_malloc(heap, 128u);
  if (!ptr || mm_get_pool_for_ptr(heap, ptr) != extra) return 0;
  memset(ptr, 0x4d, 128u);
  const size_t before = heap->total_pool_size;
  const uint64_t start = now_ns();
  const int removed = mm_remove_pool(heap, extra);
  const uint64_t end = now_ns();
  if (end < start) return 0;
  *out_ns = end - start;
  if (removed || heap->pools != base || base->next != extra || extra->next ||
      heap->total_pool_size != before || mm_get_pool_for_ptr(heap, ptr) != extra ||
      !mm_validate(heap)) return 0;
  for (size_t i = 0; i < 128u; i++) if (((unsigned char*)ptr)[i] != 0x4d) return 0;

  mm_free(heap, ptr);
  if (!block_is_free(pool_first_block(extra)) ||
      block_next(pool_first_block(extra)) != pool_epilogue(extra) || !mm_validate(heap)) return 0;
  if (!mm_remove_pool(heap, extra) || heap->pools != base || base->next || !mm_validate(heap)) return 0;
  return mm_remove_pool(heap, base) && heap->pools == NULL && heap->total_pool_size == 0 && mm_validate(heap);
}

static void emit_record(const result_t* result, size_t count) {
  qsort(samples, count, sizeof(samples[0]), compare_u64);
  uint64_t total = 0;
  for (size_t i = 0; i < count; i++) total += samples[i];
  printf("{\"schema_version\":1,\"benchmark\":\"tlsf_path\",\"run_id\":\"%016" PRIx64 "\","
         "\"suite\":\"edges\",\"backend\":\"memoman\",\"operation\":\"%s\","
         "\"fixture_state\":\"%s\",\"sample_unit\":\"ns_per_call\","
         "\"timing_includes_clock_overhead\":true,\"pool_bytes\":%zu,\"rounds\":1,"
         "\"samples_per_round\":%zu,\"batch_size\":1,"
         "\"timer_method\":\"%s\","
         "\"timer_pair_p50_ns\":%" PRIu64 ",\"timer_pair_p99_ns\":%" PRIu64 ","
         "\"min_ns\":%" PRIu64 ",\"avg_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 ","
         "\"p50_ns\":%" PRIu64 ",\"p95_ns\":%" PRIu64 ",\"p99_ns\":%" PRIu64 ","
         "\"ok\":%s,\"correctness\":%s,\"alignment\":%zu,\"sl_index_log2\":%d,\"max_block_log2\":%d,"
         "\"samples_ns\":[",
         run_id, result->operation, result->fixture_state, result->pool_bytes, count, PATH_TIMER_METHOD,
         timer_pair_p50_ns, timer_pair_p99_ns, samples[0], total / count, samples[count - 1],
         samples[(count - 1u) / 2u], samples[((count - 1u) * 95u) / 100u],
         samples[((count - 1u) * 99u) / 100u], result->correctness ? "true" : "false",
         result->correctness ? "true" : "false",
         (size_t)ALIGNMENT, SL_INDEX_COUNT_LOG2, FL_INDEX_MAX);
  for (size_t i = 0; i < count; ++i) {
    if (i) putchar(',');
    printf("%" PRIu64, samples[i]);
  }
  puts("],\"sample_order\":\"sorted\",\"caveat\":\"Single-operation samples near timer-pair overhead are not reliable; use batched timings for claims.\"}");
}

static int run_record(const result_t* result, size_t count, fixture_fn fixture) {
  int ok = 1;
  for (size_t i = 0; i < count; i++) {
    if (!fixture(&samples[i])) {
      ok = 0;
      count = i + 1;
      break;
    }
  }
  result_t measured = *result;
  measured.correctness = ok;
  emit_record(&measured, count);
  return ok;
}

static size_t requested_size(int argc, char** argv) {
  size_t count = PATH_EDGE_SAMPLES;
  if (argc == 1) return count;
  if (argc != 3 || strcmp(argv[1], "--samples") != 0) return 0;
  errno = 0;
  char* end = NULL;
  const unsigned long long parsed = strtoull(argv[2], &end, 10);
  if (errno || !end || *end || parsed == 0 || parsed > MAX_SAMPLES) return 0;
  return (size_t)parsed;
}

static int split_min_fixture(uint64_t* ns) {
  const size_t request = align_size(128u);
  return run_split_minimum_case(request, request + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE, ns);
}

static int split_below_fixture(uint64_t* ns) {
  const size_t request = align_size(128u);
  return run_split_no_split_case(request,
      request + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE - ALIGNMENT, ns);
}

static int free_head_fixture(uint64_t* ns) { return run_free_removal(REMOVE_HEAD, ns); }
static int free_nonhead_fixture(uint64_t* ns) { return run_free_removal(REMOVE_NONHEAD, ns); }
static int pool_add_fixture(uint64_t* ns) { return run_pool_add(ns); }
static int pool_remove_fixture(uint64_t* ns) { return run_pool_remove(ns); }
static int pool_reject_live_fixture(uint64_t* ns) { return run_pool_reject_live(ns); }

/* Independent heaps give each timed call the same initial free-list state. */
#define ALIGNMENT_BATCH 64u
static unsigned char alignment_controls[ALIGNMENT_BATCH][sizeof(struct mm_allocator)]
    __attribute__((aligned(64)));
static unsigned char alignment_arenas[ALIGNMENT_BATCH][1024] __attribute__((aligned(64)));

static int run_alignment_matrix(void) {
  enum { ROUNDS = 1000, CASES = 4 };
  uint64_t timings[CASES][ROUNDS];
  for (unsigned round = 0; round < ROUNDS; ++round) {
    for (unsigned order = 0; order < CASES; ++order) {
      const unsigned fixture = (round + order) % CASES;
      const size_t source_bytes = align_size(fixture >= 2 ? 512u : 128u);
      const size_t alignment = fixture % 2 ? 32u : 16u;
      int request_tier, source_tier, ignored;
      mapping_insert(align_size(64u) + alignment - ALIGNMENT, &request_tier, &ignored);
      mapping_insert(source_bytes, &source_tier, &ignored);
      if ((source_tier > request_tier) != (fixture >= 2)) return 1;
      mm_t heaps[ALIGNMENT_BATCH];
      void* pointers[ALIGNMENT_BATCH];
      for (unsigned i = 0; i < ALIGNMENT_BATCH; ++i) {
        heaps[i] = make_exact_pool(alignment_controls[i], alignment_arenas[i], source_bytes);
        if (!heaps[i]) return 1;
      }
      const uint64_t start = now_ns();
      for (unsigned i = 0; i < ALIGNMENT_BATCH; ++i)
        pointers[i] = mm_memalign(heaps[i], alignment, 64u);
      timings[fixture][round] = now_ns() - start;
      for (unsigned i = 0; i < ALIGNMENT_BATCH; ++i) {
        void* pointer = pointers[i];
        if (!pointer || (uintptr_t)pointer % alignment || !mm_validate(heaps[i])) return 1;
        tlsf_block_t* block = user_to_block(pointer);
        if (block != pool_first_block(mm_get_pool(heaps[i])) ||
            block_size(block) >= source_bytes) return 1;
      }
    }
  }
  for (unsigned fixture = 0; fixture < CASES; ++fixture) {
    qsort(timings[fixture], ROUNDS, sizeof(uint64_t), compare_u64);
    printf("tier=%s alignment=%u p50_ns_per_call=%.2f p95_ns_per_call=%.2f\n",
           fixture >= 2 ? "higher" : "same", fixture % 2 ? 32u : 16u,
           (double)timings[fixture][(ROUNDS - 1) / 2] / ALIGNMENT_BATCH,
           (double)timings[fixture][(ROUNDS - 1) * 95 / 100] / ALIGNMENT_BATCH);
  }
  return 0;
}

int main(int argc, char** argv) {
  if (argc == 2 && !strcmp(argv[1], "--alignment-matrix")) return run_alignment_matrix();
  const size_t count = requested_size(argc, argv);
  if (!count) {
    fprintf(stderr, "usage: %s [--alignment-matrix | --samples N, 1..%u]\n", argv[0], MAX_SAMPLES);
    return 2;
  }
  measure_timer_pair(count);
  run_id = now_ns();
  const result_t fixtures[] = {
    {"malloc", "split_minimum_remainder", pool_bytes_for_payload((mm_pool_t)split_arena,
      align_size(128u) + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE), 0},
    {"malloc", "split_just_below_threshold_no_split", pool_bytes_for_payload((mm_pool_t)split_arena,
      align_size(128u) + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE - ALIGNMENT), 0},
    {"free", "right_neighbor_free_list_head", pool_bytes_for_payload((mm_pool_t)free_arena,
      5u * align_size(256u) + 4u * BLOCK_HEADER_OVERHEAD), 0},
    {"free", "right_neighbor_free_list_nonhead", pool_bytes_for_payload((mm_pool_t)free_arena,
      5u * align_size(256u) + 4u * BLOCK_HEADER_OVERHEAD), 0},
    {"mm_add_pool", "second_empty_pool", 2u * POOL_ARENA_BYTES, 0},
    {"mm_remove_pool", "empty_tail_pool", 2u * POOL_ARENA_BYTES, 0},
    {"mm_remove_pool", "reject_live_then_remove_after_free", 2u * POOL_ARENA_BYTES, 0},
  };
  int ok = 1;
  fixture_fn runner[] = {
    split_min_fixture, split_below_fixture, free_head_fixture, free_nonhead_fixture,
    pool_add_fixture, pool_remove_fixture, pool_reject_live_fixture,
  };
  for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++)
    ok &= run_record(&fixtures[i], count, runner[i]);
  return ok ? 0 : 1;
}
