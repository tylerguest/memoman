/* SPDX-License-Identifier: MIT */
/*
** Regression for REVIEW.md #3: allocators must not share state. Dropping an arena without mm_destroy (stack
** buffers, freed heap memory) is normal TLSF use, and so is re-creating an allocator on the same arena.
** With the old process-wide pool registry, the first wrote into the dropped memory and the second hung
** every later pool lookup.
*/
#include "test_framework.h"

#ifndef __wasi__
#include <unistd.h>
#endif

static _Alignas(16) unsigned char dropped[64 * 1024];
static _Alignas(16) unsigned char arena[64 * 1024];
static _Alignas(16) unsigned char other[64 * 1024];
static _Alignas(16) unsigned char extra[16 * 1024];

static int test_dropped_arena_is_not_touched(void) {
  ASSERT_NOT_NULL(mm_create_with_pool(dropped, sizeof(dropped)));
  /* Dropped without mm_destroy, and the caller reuses the memory. */
  memset(dropped, 0xAB, sizeof(dropped));

  mm_t b = mm_create_with_pool(other, sizeof(other));
  ASSERT_NOT_NULL(b);
  ASSERT_NOT_NULL(mm_add_pool(b, extra, sizeof(extra)));
  void* p = mm_malloc(b, 100);
  ASSERT_NOT_NULL(p);
  mm_free(b, p);
  ASSERT(mm_validate(b));
  for (size_t i = 0; i < sizeof(dropped); i++) ASSERT_EQ(dropped[i], 0xAB);
  return 1;
}

static int test_recreate_on_same_arena(void) {
  mm_t b = mm_create_with_pool(other, sizeof(other));
  ASSERT_NOT_NULL(b);
  ASSERT_NOT_NULL(mm_create_with_pool(arena, sizeof(arena)));
  mm_t a = mm_create_with_pool(arena, sizeof(arena)); /* again, without mm_destroy */
  ASSERT_NOT_NULL(a);
  ASSERT(mm_validate(a));
  ASSERT(mm_validate(b)); /* hung here: b's pool lookup spun on a's self-linked entry */
  ASSERT(mm_validate_pool(mm_get_pool(b)));
  return 1;
}

int main(void) {
#ifndef __wasi__
  alarm(20); /* a hang is a failure, not a 300 s timeout */
#endif
  TEST_SUITE_BEGIN("Regression: no state shared between allocators (#3)");
  RUN_TEST(test_dropped_arena_is_not_touched);
  RUN_TEST(test_recreate_on_same_arena);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
