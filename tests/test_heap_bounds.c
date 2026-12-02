#include "test_framework.h"
#include "../src/memoman.h"

/*
** Bounds-checking of non-NULL invalid pointers is intentionally not tested:
** invalid pointers, interior pointers, stale pointers, and double frees are
** undefined behavior under the TLSF trusted-pointer contract (see memoman.h).
*/

static int test_free_null(void) {
  mm_free(test_heap, NULL);
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Heap Bounds Validation");
  RUN_TEST(test_free_null);
  TEST_SUITE_END();
  TEST_MAIN_END();
}