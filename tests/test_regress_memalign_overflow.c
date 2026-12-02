/* SPDX-License-Identifier: MIT */
/*
** Regression test for REVIEW.md #2: mm_memalign rounded `bytes` up before any
** size guard, so SIZE_MAX wrapped to 0, a 0-byte block was carved out of the
** heap (it looked like an epilogue) and mm_validate failed. Every size too large
** to allocate must return NULL and leave the heap untouched.
*/
#include "test_framework.h"
#include "memoman_test_internal.h"

#include <stdint.h>

/* One arena per test: re-creating an allocator on an arena that wasn't destroyed (after a failed assert)
** would hit the pool registry bug (#3) and mask this one. */
static _Alignas(16) unsigned char arena[256 * 1024];
static _Alignas(16) unsigned char arena2[256 * 1024];

static int check_rejected(tlsf_t alloc, size_t align, size_t bytes) {
  void* p = (mm_memalign)(alloc, align, bytes);
  if (p) {
    printf("  mm_memalign(%zu, %zu) returned %p\n", align, bytes, p);
    return 0;
  }
  if (!(mm_validate)(alloc)) {
    printf("  heap invalid after mm_memalign(%zu, %zu)\n", align, bytes);
    return 0;
  }
  return 1;
}

static int test_memalign_huge_sizes_rejected(void) {
  tlsf_t alloc = mm_create_with_pool(arena, sizeof(arena));
  ASSERT_NOT_NULL(alloc);
  const size_t aligns[] = {ALIGNMENT, 2 * ALIGNMENT, 64, 4096, (size_t)1 << 20};
  const size_t sizes[] = {
    SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - (ALIGNMENT - 1), SIZE_MAX - ALIGNMENT, SIZE_MAX - 64,
    SIZE_MAX / 2 + 1, SIZE_MAX / 2,
    mm_block_size_max() + 1, mm_block_size_max() + ALIGNMENT,
  };
  for (size_t a = 0; a < sizeof(aligns) / sizeof(aligns[0]); a++)
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++)
      ASSERT(check_rejected(alloc, aligns[a], sizes[s]));

  /* Heap still fully usable: the whole arena is one free block again. */
  void* p = (mm_memalign)(alloc, 64, 1000);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ((uintptr_t)p % 64, 0);
  (mm_free)(alloc, p);
  ASSERT((mm_validate)(alloc));
  (mm_destroy)(alloc);
  return 1;
}

/* Sizes that are only too large for this pool fail cleanly too (search failure, not overflow). */
static int test_memalign_larger_than_pool(void) {
  tlsf_t alloc = mm_create_with_pool(arena2, sizeof(arena2));
  ASSERT_NOT_NULL(alloc);
  ASSERT(check_rejected(alloc, 64, sizeof(arena2)));
  ASSERT(check_rejected(alloc, 64, mm_block_size_max()));
  ASSERT(check_rejected(alloc, 64, mm_block_size_max() - 64));
  (mm_destroy)(alloc);
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Regression #2: mm_memalign size overflow");
  RUN_TEST(test_memalign_huge_sizes_rejected);
  RUN_TEST(test_memalign_larger_than_pool);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
