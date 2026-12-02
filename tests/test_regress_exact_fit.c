/* SPDX-License-Identifier: MIT */
/*
** Regression for REVIEW.md #6: good-fit search rounds a request up to the next size class, so a request
** failed although a free block of exactly its size existed (confirmed: one 5168-byte free block,
** malloc(5168) failed). The fallback checks the head of the request's own class before giving up.
*/
#include "test_framework.h"

static _Alignas(16) unsigned char arena[16 * 1024];

/* One pool whose only free block is `size` bytes (a valid block size). */
static mm_t heap_with_one_block(size_t size) {
  mm_t a = mm_create(arena);
  if (!a || !mm_add_pool(a, arena + mm_size(), mm_pool_overhead() + size)) return NULL;
  return a;
}

static int test_exact_size_block_is_found(void) {
  /* Every block size from the minimum to ~8 KiB (the confirmed 5168 among them), at every spot in a class. */
  for (size_t size = mm_block_size_min(); size < 8192; size = BLOCK_ROUND(size + 1)) {
    mm_t a = heap_with_one_block(size);
    ASSERT_NOT_NULL(a);
    ASSERT_EQ(block_size(pool_first_block(mm_get_pool(a))), size);
    void* p = mm_malloc(a, size);
    ASSERT_NOT_NULL(p);
    ASSERT_GE(mm_block_size(p), size);
    mm_free(a, p);
    ASSERT(mm_validate(a));
  }
  return 1;
}

/* The fallback must not index past the last class: mm_memalign searches for size + align - ALIGNMENT, which
** can exceed every class (found by the fuzzer in the 64 KiB layout). */
static int test_oversized_search_fails_cleanly(void) {
  mm_t a = heap_with_one_block(BLOCK_ROUND(4096));
  ASSERT_NOT_NULL(a);
  for (size_t align = 2 * ALIGNMENT; align < BLOCK_SIZE_MAX; align <<= 1) {
    ASSERT_NULL(mm_memalign(a, align, mm_block_size_max()));
  }
  ASSERT(mm_validate(a));
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Regression: exact-size free block is found (#6)");
  RUN_TEST(test_exact_size_block_is_found);
  RUN_TEST(test_oversized_search_fails_cleanly);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
