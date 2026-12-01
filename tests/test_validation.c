#include "test_framework.h"
#include "memoman_test_internal.h"
#include <string.h>

/* Helper to acess internal block structure */
static tlsf_block_t* get_block(void* ptr) { return (tlsf_block_t*)((char*)ptr - BLOCK_START_OFFSET); }

static int test_valid_heap() {
  TEST_RESET();
  ASSERT(mm_validate());

  void* p1 = mm_malloc(64);
  void* p2 = mm_malloc(128);
  void* p3 = mm_malloc(256);

  ASSERT(mm_validate());

  mm_free(p2);
  ASSERT(mm_validate());

  mm_free(p1);
  ASSERT(mm_validate());

  mm_free(p3);
  ASSERT(mm_validate());

  return 1;
}

static int test_corrupt_alignment() {
  TEST_RESET();
  /* Alloc and free to get a block in the free list */
  void* p = mm_malloc(64);
  mm_free(p);
  
  ASSERT(mm_validate());

  tlsf_block_t* b = get_block(p);
  size_t original_size = b->size;

  /* Corrupt size to be unaligned (add 4 bytes) */
  b->size += 4;

  /* Should fail validation */
  int result = mm_validate();

  b->size = original_size;
  ASSERT(result == 0);

  return 1;
}

static int test_corrupt_overflow() {
  TEST_RESET();
  void* p = mm_malloc(64);
  ASSERT_NOT_NULL(p);

  tlsf_block_t* b = get_block(p);
  size_t original_size = b->size;

  b->size = TLSF_PREV_FREE | (SIZE_MAX - BLOCK_HEADER_OVERHEAD + 1);
  int result = mm_validate();

  b->size = original_size;
  ASSERT(result == 0);
  mm_free(p);
  return 1;
}

static int test_corrupt_free_list() {
  TEST_RESET();

  /* Create a free block */
  void* p1 = mm_malloc(64);
  void* p2 = mm_malloc(64); /* Barrier */
  mm_free(p1);

  ASSERT(mm_validate());

  /* Manually clear the bitmap bit for this block size */
  int fl, sl;
  mm_get_mapping_indices(64, &fl, &sl);

  struct mm_allocator_t* ctrl = (struct mm_allocator_t*)sys_allocator;
  ctrl->sl_bitmap[fl] &= ~(1U << sl);
  
  int result = mm_validate();

  /* Restore bit */
  ctrl->sl_bitmap[fl] |= (1u << sl);

  ASSERT(result == 0);

  mm_free(p2);
  return 1;
}

static int test_corrupt_coalescing() {
  TEST_RESET();
  void* p1 = mm_malloc(64);
  void* p2 = mm_malloc(64);
  ASSERT_NOT_NULL(p1);
  ASSERT_NOT_NULL(p2);

  mm_free(p1);
  ASSERT(mm_validate());

  tlsf_block_t* b2 = get_block(p2);
  size_t original_size = b2->size;
  b2->size |= TLSF_PREV_FREE;

  mm_free(p2);
  ASSERT(mm_validate());

  b2->size = original_size;
  return 1;
}

int main() {
  TEST_SUITE_BEGIN("Validation API");
  RUN_TEST(test_valid_heap);
  RUN_TEST(test_corrupt_alignment);
  RUN_TEST(test_corrupt_overflow);
  RUN_TEST(test_corrupt_free_list);
  RUN_TEST(test_corrupt_coalescing);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
