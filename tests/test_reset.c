/* SPDX-License-Identifier: MIT */
/* mm_reset drops every allocation at once, leaving each pool one free block. */
#include "test_framework.h"
#include "../src/memoman.h"

static _Alignas(16) unsigned char backing[64 * 1024];
static _Alignas(16) unsigned char pool2[64 * 1024];

static int test_reset_frees_live_blocks(void) {
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);
  mm_pool_t p2 = mm_add_pool(alloc, pool2, sizeof(pool2));
  ASSERT_NOT_NULL(p2);
  for (int i = 0; i < 20; i++) ASSERT_NOT_NULL(mm_malloc(alloc, 1000 + 100 * i));
  ASSERT_NOT_NULL(mm_malloc(alloc, 40 * 1024));

  mm_reset(alloc);
  ASSERT(mm_validate(alloc));
  /* Each pool is one free block again, which is exactly when mm_remove_pool accepts it. */
  ASSERT_EQ(mm_remove_pool(alloc, p2), 1);
  ASSERT_EQ(mm_remove_pool(alloc, mm_get_pool(alloc)), 1);
  ASSERT_NULL(mm_get_pool(alloc));
  ASSERT(mm_validate(alloc));
  return 1;
}

static int test_reset_empty_heap_is_unchanged(void) {
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);
  void* p = mm_malloc(alloc, 1024);
  ASSERT_NOT_NULL(p);
  mm_free(alloc, p);
  unsigned char before[sizeof(backing)];
  memcpy(before, backing, sizeof(backing));
  mm_reset(alloc);
  ASSERT(memcmp(before, backing, sizeof(backing)) == 0);
  return 1;
}

static int test_reset_without_pools(void) {
  static _Alignas(16) unsigned char control[sizeof(struct mm_allocator)];
  mm_t alloc = mm_create(control);
  ASSERT_NOT_NULL(alloc);
  mm_reset(alloc);
  ASSERT(mm_validate(alloc));
  ASSERT_NULL(mm_malloc(alloc, 16));
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Reset");
  RUN_TEST(test_reset_frees_live_blocks);
  RUN_TEST(test_reset_empty_heap_is_unchanged);
  RUN_TEST(test_reset_without_pools);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
