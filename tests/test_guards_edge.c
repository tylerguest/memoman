/* SPDX-License-Identifier: MIT */
/*
** Every argument guard in the public entry points, at its edges (REVIEW.md
** #32): NULL handles, zero and boundary sizes, SIZE_MAX, bad alignments,
** misaligned and overlapping pools, more pools than the old table held. Each rejected call must
** return NULL/0 and leave the heap valid and its live data intact.
*/
#include "test_framework.h"

#include <stdint.h>

/* The smallest request that is too large: block_size_max + 1 rounds up to BLOCK_SIZE_MAX. */
#define TOO_BIG_ROUNDED (mm_block_size_max() + 1)
#define BLOCK_LIMIT (mm_block_size_max() + ALIGNMENT) /* BLOCK_SIZE_MAX */

static _Alignas(16) unsigned char arena[512 * 1024];

static mm_t fresh(unsigned char* mem, size_t bytes) {
  mm_t a = mm_create_with_pool(mem, bytes);
  if (!a) printf("  mm_create_with_pool failed\n");
  return a;
}

static int test_malloc_guards(void) {
  mm_t a = fresh(arena, sizeof(arena));
  ASSERT_NOT_NULL(a);
  ASSERT_NULL(mm_malloc(NULL, 16));
  ASSERT_NULL(mm_malloc(a, 0));
  const size_t too_big[] = {TOO_BIG_ROUNDED, BLOCK_LIMIT - 1, BLOCK_LIMIT, BLOCK_LIMIT + 1, SIZE_MAX / 2,
                            SIZE_MAX - ALIGNMENT, SIZE_MAX - 1, SIZE_MAX};
  for (size_t i = 0; i < sizeof(too_big) / sizeof(too_big[0]); i++) {
    ASSERT_NULL(mm_malloc(a, too_big[i]));
    ASSERT(mm_validate(a));
  }
  /* Smallest sizes are rounded up to the minimum block. */
  void* p = mm_malloc(a, 1);
  ASSERT_NOT_NULL(p);
  ASSERT_GE(mm_block_size(p), mm_block_size_min());
  mm_free(a, p);
  mm_free(a, NULL);  /* no-op */
  mm_free(NULL, p);  /* no-op */
  ASSERT(mm_validate(a));
  mm_destroy(a);
  return 1;
}

static int pattern_ok(const unsigned char* p, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (p[i] != (unsigned char)(i * 7 + 3)) return 0;
  return 1;
}

static int test_realloc_guards(void) {
  mm_t a = fresh(arena, sizeof(arena));
  ASSERT_NOT_NULL(a);
  unsigned char* p = mm_malloc(a, 100);
  ASSERT_NOT_NULL(p);
  for (size_t i = 0; i < 100; i++) p[i] = (unsigned char)(i * 7 + 3);

  /* Too large: NULL, and the original block is untouched. */
  const size_t too_big[] = {TOO_BIG_ROUNDED, BLOCK_LIMIT - 1, BLOCK_LIMIT, SIZE_MAX - ALIGNMENT, SIZE_MAX};
  for (size_t i = 0; i < sizeof(too_big) / sizeof(too_big[0]); i++) {
    ASSERT_NULL(mm_realloc(a, p, too_big[i]));
    ASSERT(pattern_ok(p, 100));
    ASSERT(mm_validate(a));
  }
  /* NULL allocator and misaligned pointer are rejected without touching the heap. */
  ASSERT_NULL(mm_realloc(NULL, p, 200));
  ASSERT_NULL(mm_realloc(a, p + 1, 200));
  ASSERT(pattern_ok(p, 100));
  ASSERT(mm_validate(a));

  /* realloc(NULL, n) allocates; realloc(p, 0) frees and returns NULL. */
  void* q = mm_realloc(a, NULL, 64);
  ASSERT_NOT_NULL(q);
  ASSERT_NULL(mm_realloc(a, q, 0));
  ASSERT_NULL(mm_realloc(a, NULL, 0));
  ASSERT(mm_validate(a));

  /* A failed realloc larger than the pool (but within limits) also leaves the block alone. */
  ASSERT_NULL(mm_realloc(a, p, sizeof(arena)));
  ASSERT(pattern_ok(p, 100));
  mm_free(a, p);
  ASSERT(mm_validate(a));
  mm_destroy(a);
  return 1;
}

static int test_memalign_guards(void) {
  mm_t a = fresh(arena, sizeof(arena));
  ASSERT_NOT_NULL(a);
  ASSERT_NULL(mm_memalign(NULL, 64, 16));
  ASSERT_NULL(mm_memalign(a, 64, 0));
  const size_t bad_align[] = {0, 3, 24, 48, 100, SIZE_MAX};
  for (size_t i = 0; i < sizeof(bad_align) / sizeof(bad_align[0]); i++) ASSERT_NULL(mm_memalign(a, bad_align[i], 16));
  /* Power-of-two alignments that can never be satisfied. */
  ASSERT_NULL(mm_memalign(a, BLOCK_LIMIT, 16));
  ASSERT_NULL(mm_memalign(a, (SIZE_MAX >> 1) + 1, 16));
  ASSERT(mm_validate(a));

  /* Alignments up to the natural one take the malloc path; 1 and 2 are valid powers of two. */
  for (size_t al = 1; al <= ALIGNMENT; al <<= 1) {
    void* p = mm_memalign(a, al, 24);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ((uintptr_t)p % ALIGNMENT, 0);
    mm_free(a, p);
  }
  ASSERT(mm_validate(a));
  mm_destroy(a);
  return 1;
}

/* Every alignment from 16 B to 4 KiB, from every starting offset a small heap can produce: the result is
** aligned, writable, and the heap stays valid (exercises every amount of padding). */
static int test_memalign_all_offsets(void) {
  static _Alignas(16) unsigned char mem[64 * 1024];
  mm_t a = fresh(mem, sizeof(mem));
  ASSERT_NOT_NULL(a);
  for (size_t al = 2 * ALIGNMENT; al <= 4096; al <<= 1) {
    for (size_t lead = 0; lead <= 256; lead += ALIGNMENT) {
      void* pad = lead ? mm_malloc(a, lead) : NULL;
      for (size_t size = 1; size <= 200; size += 13) {
        unsigned char* p = mm_memalign(a, al, size);
        ASSERT_NOT_NULL(p);
        ASSERT_EQ((uintptr_t)p % al, 0);
        ASSERT_GE(mm_block_size(p), size);
        memset(p, 0x5A, size);
        mm_free(a, p);
      }
      if (pad) mm_free(a, pad);
      ASSERT(mm_validate(a));
    }
  }
  mm_destroy(a);
  return 1;
}

static int test_add_pool_guards(void) {
  static _Alignas(16) unsigned char control[sizeof(struct mm_allocator)];
  static _Alignas(16) unsigned char pools[40][1024];
  mm_t a = mm_create(control);
  ASSERT_NOT_NULL(a);
  const size_t min_pool = mm_pool_overhead() + mm_block_size_min();

  ASSERT_NULL(mm_add_pool(NULL, pools[0], sizeof(pools[0])));
  ASSERT_NULL(mm_add_pool(a, NULL, sizeof(pools[0])));
  ASSERT_NULL(mm_add_pool(a, pools[0], 0));
  ASSERT_NULL(mm_add_pool(a, pools[0], min_pool - 1));
  ASSERT_NULL(mm_add_pool(a, pools[0] + 1, 512));     /* misaligned start */
  ASSERT_NOT_NULL(mm_add_pool(a, pools[0], min_pool)); /* the smallest pool that fits */
  ASSERT(mm_validate(a));

  /* Overlap with an existing pool, from either side. */
  ASSERT_NULL(mm_add_pool(a, pools[0], sizeof(pools[0])));
  ASSERT_NULL(mm_add_pool(a, pools[0] + min_pool - sizeof(size_t), 256));
  ASSERT_NOT_NULL(mm_add_pool(a, pools[0] + min_pool, 256)); /* adjacent is fine */
  ASSERT(mm_validate(a));

  /* No cap on the number of pools (the old table held 32), and each is still checked for overlap. */
  for (size_t i = 1; i < 40; i++) ASSERT_NOT_NULL(mm_add_pool(a, pools[i], sizeof(pools[i])));
  ASSERT_NULL(mm_add_pool(a, pools[39] + 512, 256));
  ASSERT(mm_validate(a));
  void* p = mm_malloc(a, 500);
  ASSERT_NOT_NULL(p);
  mm_free(a, p);
  ASSERT(mm_validate(a));
  mm_destroy(a);
  return 1;
}

/* Pools may start at any multiple of sizeof(size_t) and have any size (#4): the end is rounded down, and every
** allocation is still aligned. mm_pool_overhead() + mm_block_size_min() fits from either kind of start. */
static int test_add_pool_rounds(void) {
  static _Alignas(64) unsigned char buf[4096];
  for (size_t lead = 0; lead < ALIGNMENT; lead += sizeof(size_t)) {
    for (size_t extra = 0; extra < ALIGNMENT; extra++) {
      static _Alignas(16) unsigned char control[sizeof(struct mm_allocator)];
      mm_t a = mm_create(control);
      ASSERT_NOT_NULL(a);
      const size_t min_pool = mm_pool_overhead() + mm_block_size_min();
      ASSERT_NOT_NULL(mm_add_pool(a, buf + lead, min_pool + extra));
      ASSERT(mm_validate(a));
      mm_pool_t pool = mm_add_pool(a, buf + 1024 + lead, 1000 + extra);
      ASSERT_NOT_NULL(pool);
      ASSERT_EQ((uintptr_t)pool->end % ALIGNMENT, 0);
      ASSERT((unsigned char*)pool->end <= buf + 1024 + lead + 1000 + extra);
      ASSERT((unsigned char*)pool->end > buf + 1024 + lead + 1000 + extra - ALIGNMENT);
      for (size_t n = 1; n < 200; n += 7) {
        void* p = mm_malloc(a, n);
        if (!p) break;
        ASSERT_EQ((uintptr_t)p % ALIGNMENT, 0);
      }
      ASSERT(mm_validate(a));
    }
  }
  return 1;
}

static int test_null_handles(void) {
  ASSERT_NULL(mm_create(NULL));
  ASSERT_NULL(mm_create(arena + 1));
  ASSERT_NULL(mm_create_with_pool(arena, 64));
  ASSERT_EQ(mm_validate(NULL), 0);
  ASSERT_EQ(mm_validate_pool(NULL), 0);
  ASSERT_EQ(mm_block_size(NULL), 0);
  mm_reset(NULL);
  ASSERT_NULL(mm_get_pool(NULL));
  mm_walk_pool(NULL, NULL, NULL);
  mm_walk_pool(mm_get_pool(test_heap), NULL, NULL); /* a NULL walker does nothing */
  ASSERT_EQ(mm_remove_pool(NULL, NULL), 0);
  mm_destroy(NULL);
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Argument guards at their edges");
  RUN_TEST(test_malloc_guards);
  RUN_TEST(test_realloc_guards);
  RUN_TEST(test_memalign_guards);
  RUN_TEST(test_memalign_all_offsets);
  RUN_TEST(test_add_pool_guards);
  RUN_TEST(test_add_pool_rounds);
  RUN_TEST(test_null_handles);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
