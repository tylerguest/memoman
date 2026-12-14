/* SPDX-License-Identifier: MIT */
#include "test_framework.h"

#include <stdint.h>

/* These compact arenas keep the cases valid in the 64 KiB max-block layout. */
static unsigned char alignment_arena[16384] __attribute__((aligned(ALIGNMENT)));
static unsigned char realloc_arena[16384] __attribute__((aligned(ALIGNMENT)));

static int test_memalign_zero_invalid_and_compact_pool(void) {
  mm_t mm = mm_create_with_pool(alignment_arena, sizeof(alignment_arena));
  ASSERT_NOT_NULL(mm);

  ASSERT_NULL(mm_memalign(mm, ALIGNMENT, 0));
  ASSERT_NULL(mm_memalign(mm, 0, 16));
  ASSERT_NULL(mm_memalign(mm, 3, 16));
  ASSERT_NULL(mm_memalign(mm, BLOCK_SIZE_MAX, 16));
  ASSERT(mm_validate(mm));

  const size_t over_alignment = 4 * ALIGNMENT;
  void* p = mm_memalign(mm, over_alignment, 128);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ((uintptr_t)p % over_alignment, 0);
  mm_free(mm, p);
  ASSERT(mm_validate(mm));
  mm_destroy(mm);
  return 1;
}

static int test_failed_growth_realloc_preserves_payload(void) {
  mm_t mm = mm_create_with_pool(realloc_arena, sizeof(realloc_arena));
  ASSERT_NOT_NULL(mm);

  unsigned char* p = mm_malloc(mm, 64);
  ASSERT_NOT_NULL(p);
  for (size_t i = 0; i < 64; i++) p[i] = (unsigned char)(i ^ 0xA5u);

  /* The request is within every supported max-block layout but larger than
  ** this fixed arena can satisfy while the original allocation is live. */
  ASSERT_NULL(mm_realloc(mm, p, sizeof(realloc_arena) * 2));
  for (size_t i = 0; i < 64; i++) ASSERT_EQ(p[i], (unsigned char)(i ^ 0xA5u));
  ASSERT(mm_validate(mm));

  mm_free(mm, p);
  ASSERT(mm_validate(mm));
  mm_destroy(mm);
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("small-layout edge cases");
  RUN_TEST(test_memalign_zero_invalid_and_compact_pool);
  RUN_TEST(test_failed_growth_realloc_preserves_payload);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
