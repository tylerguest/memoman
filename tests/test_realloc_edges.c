#include "test_framework.h"
#include "../src/memoman.h"
#include <string.h>

/* next-is-epilogue: last real block, grow must move (no next free). */
static int grow_next_is_epilogue_moves(void) {
  mm_reset(test_heap);

  void* a = mm_malloc(test_heap, 256);
  ASSERT_NOT_NULL(a);
  void* b = mm_malloc(test_heap, 256);
  ASSERT_NOT_NULL(b);
  /* b is now the last real block; its next is the epilogue. Free a so
     a free block exists, but it is not adjacent to b on the growing side. */
  mm_free(test_heap, a);

  void* grown = mm_realloc(test_heap, b, 4096);
  ASSERT_NOT_NULL(grown);
  ASSERT_GE(mm_block_size(grown), 4096);

  mm_free(test_heap, grown);
  return 1;
}

/* grow across pool boundary: next block is in another pool -> must move. */
static int grow_across_pool_moves(void) {
  static unsigned char pool_a[64 * 1024] __attribute__((aligned(16)));
  static unsigned char pool_b[64 * 1024] __attribute__((aligned(16)));

  mm_t mm = mm_create_with_pool(pool_a, sizeof(pool_a));
  ASSERT_NOT_NULL(mm);
  ASSERT_NOT_NULL(mm_add_pool(mm, pool_b, sizeof(pool_b)));

  /* Fill pool_a until the last block, so its next is pool_a's epilogue. */
  void* keeper = NULL;
  for (int i = 0; i < 64; i++) {
    void* p = mm_malloc(mm, 512);
    if (!p) break;
    keeper = p;
  }
  ASSERT_NOT_NULL(keeper);

  void* grown = mm_realloc(mm, keeper, 4096);
  ASSERT_NOT_NULL(grown);
  ASSERT_GE(mm_block_size(grown), 4096);

  mm_free(mm, grown);
  mm_destroy(mm);
  return 1;
}

static int grow_inplace_preserves_data(void) {
  mm_reset(test_heap);

  void* a = mm_malloc(test_heap, 256);
  void* b = mm_malloc(test_heap, 512);
  ASSERT_NOT_NULL(a);
  ASSERT_NOT_NULL(b);
  for (int i = 0; i < 256; i++) ((char*)a)[i] = (char)(i & 0xFF);

  void* original = a;
  mm_free(test_heap, b);

  void* grown = mm_realloc(test_heap, a, 512);
  ASSERT_NOT_NULL(grown);
  ASSERT_EQ(grown, original);
  for (int i = 0; i < 256; i++) ASSERT_EQ(((char*)grown)[i], (char)(i & 0xFF));

  mm_free(test_heap, grown);
  return 1;
}

static int shrink_inplace_preserves_data(void) {
  mm_reset(test_heap);

  char* p = mm_malloc(test_heap, 1024);
  ASSERT_NOT_NULL(p);
  for (int i = 0; i < 1024; i++) p[i] = (char)(i & 0xFF);

  void* original = p;
  char* shrunk = mm_realloc(test_heap, p, 256);
  ASSERT_NOT_NULL(shrunk);
  ASSERT_EQ(shrunk, original);
  for (int i = 0; i < 256; i++) ASSERT_EQ(shrunk[i], (char)(i & 0xFF));

  mm_free(test_heap, shrunk);
  return 1;
}

static int move_fallback_preserves_data(void) {
  mm_reset(test_heap);

  void* a = mm_malloc(test_heap, 256);
  void* guard = mm_malloc(test_heap, 512);
  ASSERT_NOT_NULL(a);
  ASSERT_NOT_NULL(guard);
  for (int i = 0; i < 256; i++) ((char*)a)[i] = (char)(i & 0xFF);

  char* moved = mm_realloc(test_heap, a, 1024);
  ASSERT_NOT_NULL(moved);
  for (int i = 0; i < 256; i++) ASSERT_EQ(moved[i], (char)(i & 0xFF));

  mm_free(test_heap, moved);
  mm_free(test_heap, guard);
  return 1;
}

static int realloc_null_is_malloc(void) {
  void* p = mm_realloc(test_heap, NULL, 100);
  ASSERT_NOT_NULL(p);
  ASSERT_GE(mm_block_size(p), 100);
  mm_free(test_heap, p);
  return 1;
}

static int realloc_zero_is_free(void) {
  void* p = mm_malloc(test_heap, 100);
  ASSERT_NOT_NULL(p);
  void* r = mm_realloc(test_heap, p, 0);
  ASSERT_NULL(r);
  return 1;
}

static int realloc_null_and_zero(void) {
  ASSERT_NULL(mm_realloc(test_heap, NULL, 0));
  return 1;
}

static int realloc_same_size_same_ptr(void) {
  void* p = mm_malloc(test_heap, 512);
  ASSERT_NOT_NULL(p);
  void* original = p;
  void* r = mm_realloc(test_heap, p, 512);
  ASSERT_EQ(r, original);
  mm_free(test_heap, r);
  return 1;
}

static int realloc_chain_preserves_tail(void) {
  char* p = mm_malloc(test_heap, 16);
  ASSERT_NOT_NULL(p);
  memset(p, 0xA5, 16);

  size_t sizes[] = {64, 256, 1024, 100, 4096};
  for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
    p = mm_realloc(test_heap, p, sizes[i]);
    ASSERT_NOT_NULL(p);
    ASSERT_GE(mm_block_size(p), sizes[i]);
    for (int j = 0; j < 16; j++) ASSERT_EQ((unsigned char)p[j], 0xA5);
  }
  mm_free(test_heap, p);
  return 1;
}

static int realloc_shrink_with_prev_free_stays_consistent(void) {
  mm_reset(test_heap);

  void* a = mm_malloc(test_heap, 512);
  void* b = mm_malloc(test_heap, 512);
  ASSERT_NOT_NULL(a);
  ASSERT_NOT_NULL(b);
  /* Free a so b's prev-physical is free, then shrink b. The shrink remainder
     lives after b (not before), so it cannot coalesce with a, but the
     PREV_FREE flag on b must be preserved across the trim. We just check
     the heap is consistent afterwards. */
  mm_free(test_heap, a);

  char* shrunk = mm_realloc(test_heap, b, 128);
  ASSERT_NOT_NULL(shrunk);
  mm_free(test_heap, shrunk);
  ASSERT(mm_validate(test_heap));
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("mm_realloc edges");
  TEST_SECTION("Single-branch reshape");
  RUN_TEST(grow_next_is_epilogue_moves);
  RUN_TEST(grow_across_pool_moves);
  RUN_TEST(grow_inplace_preserves_data);
  RUN_TEST(shrink_inplace_preserves_data);
  RUN_TEST(move_fallback_preserves_data);
  RUN_TEST(realloc_same_size_same_ptr);
  RUN_TEST(realloc_chain_preserves_tail);
  RUN_TEST(realloc_shrink_with_prev_free_stays_consistent);
  TEST_SECTION("Edge cases");
  RUN_TEST(realloc_null_is_malloc);
  RUN_TEST(realloc_zero_is_free);
  RUN_TEST(realloc_null_and_zero);
  TEST_SUITE_END();
  TEST_MAIN_END();
}