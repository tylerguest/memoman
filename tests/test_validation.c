#include "test_framework.h"
#include <string.h>

/* Helper to acess internal block structure */
static tlsf_block_t* get_block(void* ptr) { return (tlsf_block_t*)((char*)ptr - BLOCK_START_OFFSET); }

static int test_valid_heap() {
  mm_reset(test_heap);
  ASSERT(mm_validate(test_heap));

  void* p1 = mm_malloc(test_heap, 64);
  void* p2 = mm_malloc(test_heap, 128);
  void* p3 = mm_malloc(test_heap, 256);

  ASSERT(mm_validate(test_heap));

  mm_free(test_heap, p2);
  ASSERT(mm_validate(test_heap));

  mm_free(test_heap, p1);
  ASSERT(mm_validate(test_heap));

  mm_free(test_heap, p3);
  ASSERT(mm_validate(test_heap));

  return 1;
}

static int test_check_alias_return_polarity(void) {
  mm_reset(test_heap);
  mm_pool_t pool = mm_get_pool(test_heap);
  ASSERT_NOT_NULL(pool);
  ASSERT_EQ(mm_check(test_heap), 0);
  ASSERT_EQ(mm_check_pool(pool), 0);

  void* p = mm_malloc(test_heap, 64);
  ASSERT_NOT_NULL(p);
  pool = mm_get_pool_for_ptr(test_heap, p);
  ASSERT_NOT_NULL(pool);
  ASSERT_EQ(mm_check_pool(pool), 0);
  size_t* header = (size_t*)((char*)p - sizeof(size_t));
  size_t saved = *header;
  *header |= TLSF_BLOCK_FREE;
  int heap_check = mm_check(test_heap);
  int pool_check = mm_check_pool(pool);

  *header = saved;
  ASSERT_NE(heap_check, 0);
  ASSERT_NE(pool_check, 0);
  ASSERT_EQ(mm_check(test_heap), 0);
  ASSERT_EQ(mm_check_pool(pool), 0);
  mm_free(test_heap, p);
  ASSERT(mm_validate(test_heap));
  return 1;
}

static int test_corrupt_alignment() {
  mm_reset(test_heap);
  /* Alloc and free to get a block in the free list */
  void* p = mm_malloc(test_heap, 64);
  mm_free(test_heap, p);
  
  ASSERT(mm_validate(test_heap));

  tlsf_block_t* b = get_block(p);
  size_t original_size = b->size;

  /* Corrupt size to be unaligned (add 4 bytes) */
  b->size += 4;

  /* Should fail validation */
  int result = mm_validate(test_heap);

  b->size = original_size;
  ASSERT(result == 0);

  return 1;
}

static int test_corrupt_overflow() {
  mm_reset(test_heap);
  void* p = mm_malloc(test_heap, 64);
  ASSERT_NOT_NULL(p);

  tlsf_block_t* b = get_block(p);
  size_t original_size = b->size;

  b->size = TLSF_PREV_FREE | (SIZE_MAX - BLOCK_HEADER_OVERHEAD + 1);
  int result = mm_validate(test_heap);

  b->size = original_size;
  ASSERT(result == 0);
  mm_free(test_heap, p);
  return 1;
}

static int test_corrupt_free_list() {
  mm_reset(test_heap);

  /* Create a free block */
  void* p1 = mm_malloc(test_heap, 64);
  void* p2 = mm_malloc(test_heap, 64); /* Barrier */
  mm_free(test_heap, p1);

  ASSERT(mm_validate(test_heap));

  /* Manually clear the bitmap bit for this block size */
  int fl, sl;
  mapping_insert(64, &fl, &sl);

  struct mm_allocator* ctrl = (struct mm_allocator*)test_heap;
  ctrl->sl_bitmap[fl] &= ~(1U << sl);
  
  int result = mm_validate(test_heap);

  /* Restore bit */
  ctrl->sl_bitmap[fl] |= (1u << sl);

  ASSERT(result == 0);

  mm_free(test_heap, p2);
  return 1;
}

static int test_corrupt_coalescing() {
  mm_reset(test_heap);
  void* p1 = mm_malloc(test_heap, 64);
  void* p2 = mm_malloc(test_heap, 64);
  ASSERT_NOT_NULL(p1);
  ASSERT_NOT_NULL(p2);

  mm_free(test_heap, p1);
  ASSERT(mm_validate(test_heap));

  tlsf_block_t* b2 = get_block(p2);
  size_t original_size = b2->size;
  b2->size |= TLSF_PREV_FREE;

  mm_free(test_heap, p2);
  ASSERT(mm_validate(test_heap));

  b2->size = original_size;
  return 1;
}

int main() {
  TEST_SUITE_BEGIN("Validation API");
  RUN_TEST(test_valid_heap);
  RUN_TEST(test_check_alias_return_polarity);
  RUN_TEST(test_corrupt_alignment);
  RUN_TEST(test_corrupt_overflow);
  RUN_TEST(test_corrupt_free_list);
  RUN_TEST(test_corrupt_coalescing);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
