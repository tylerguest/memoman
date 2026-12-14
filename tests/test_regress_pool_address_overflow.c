/* SPDX-License-Identifier: MIT */
#include "test_framework.h"

#include <stdint.h>

/* The address range must be rejected before mm_create writes the control
** structure. Use an aligned address near UINTPTR_MAX so adding bytes wraps. */
static int test_create_with_pool_rejects_wrapping_range(void) {
  const uintptr_t top = UINTPTR_MAX - (UINTPTR_MAX % sizeof(size_t));
  void* const fake_mem = (void*)top;
  ASSERT_NULL(mm_create_with_pool(fake_mem, sizeof(struct mm_allocator)));
  return 1;
}

static int test_add_pool_rejects_wrapping_range(void) {
  const uintptr_t top = UINTPTR_MAX - (UINTPTR_MAX % sizeof(size_t));
  void* const fake_mem = (void*)top;
  ASSERT_NULL(mm_add_pool(test_heap, fake_mem, 64));
  ASSERT(mm_validate(test_heap));
  return 1;
}

static int test_create_with_pool_leaves_small_buffer_untouched(void) {
  const size_t bytes = mm_size();
  unsigned char* mem = malloc(bytes);
  ASSERT_NOT_NULL(mem);
  memset(mem, 0xA5, bytes);
  ASSERT_NULL(mm_create_with_pool(mem, bytes));
  for (size_t i = 0; i < bytes; i++) ASSERT_EQ(mem[i], 0xA5);
  free(mem);
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Pool address overflow regression");
  RUN_TEST(test_create_with_pool_rejects_wrapping_range);
  RUN_TEST(test_add_pool_rejects_wrapping_range);
  RUN_TEST(test_create_with_pool_leaves_small_buffer_untouched);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
