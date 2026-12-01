/* SPDX-License-Identifier: MIT */
/* Framework self-test: a test that returns 1 but leaves the shared heap corrupt
** must still be reported as failed. Expected exit status: nonzero. */
#include "../test_framework.h"
#include "../memoman_test_internal.h"

static int corrupts_heap(void) {
  void* p = mm_malloc(64);
  ASSERT_NOT_NULL(p);
  tlsf_block_t* b = (tlsf_block_t*)((char*)p - BLOCK_START_OFFSET);
  b->size |= TLSF_BLOCK_FREE; /* used block now claims to be free: not in any list */
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("selftest: corrupt heap after test");
  RUN_TEST(corrupts_heap);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
