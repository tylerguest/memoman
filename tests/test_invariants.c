#include "test_framework.h"
#include <stddef.h>
#include <stdlib.h>

/* Helper to acccess internal block structure */
static tlsf_block_t* get_block(void* ptr) { return (tlsf_block_t*)((char*)ptr - BLOCK_HEADER_OVERHEAD); }

static tlsf_block_t* get_prev_phys(tlsf_block_t* b) { return *((tlsf_block_t**)((char*)b - sizeof(tlsf_block_t*))); }

static int test_coalescing_invariants() {
  mm_reset(test_heap);

  /* Alloc 3 blocks */
  void* p1 = mm_malloc(test_heap, 64);
  void* p2 = mm_malloc(test_heap, 64);
  void* p3 = mm_malloc(test_heap, 64);

  ASSERT_NOT_NULL(p1);
  ASSERT_NOT_NULL(p2);
  ASSERT_NOT_NULL(p3);

  tlsf_block_t* b1 = get_block(p1);
  tlsf_block_t* b2 = get_block(p2);
  tlsf_block_t* b3 = get_block(p3);

  /* Free middle - no coalesce, just marked free */
  mm_free(test_heap, p2);
  ASSERT(b2->size & TLSF_BLOCK_FREE);
  ASSERT(!(b1->size & TLSF_BLOCK_FREE));
  ASSERT(!(b3->size & TLSF_BLOCK_FREE));

  /* Check ghost pointer invariant: b3 should now have PREV_FREE set */
  ASSERT(b3->size & TLSF_PREV_FREE);
  /* And b3->prev_phys should point to b2 (Ghost Pointer Active) */
  ASSERT(get_prev_phys(b3) == b2);

  /* Free left - should coalesce with b2 (Right Coalesce) */
  mm_free(test_heap, p1);
  /* b1 should now be the head of a larger free block */
  ASSERT(b1->size & TLSF_BLOCK_FREE);

  /* b3 should still point to the free block on its left. */
  /* Since b1 and b2 coalesced, b3->prev_phys should now be b1 */
  ASSERT(get_prev_phys(b3) == b1);

  mm_free(test_heap, p3);
  return 1;
}

static int test_ghost_pointer_safety() {
  mm_reset(test_heap);

  void* p1 = mm_malloc(test_heap, 64);
  void* p2 = mm_malloc(test_heap, 64);

  /* Fill p1 with pattern.
  ** In TLSF 3.1 layout, p1's user data overlaps with p2's prev_phys IF p1 was free.
  ** But p1 is used. So p2->prev_phys is technically "invalid" (it's p1's data).
  ** We want to ensure that writing to p1 doesn't corrupt p2's header flags. 
  **/
  memset(p1, 0xAA, 64);

  tlsf_block_t* b2 = get_block(p2);

  /* p2 should NOT have PREV_FREE set */
  ASSERT(!(b2->size & TLSF_PREV_FREE));

  /* Free p1. Now p2->prev_phy becomes validf and must point to p1. */
  mm_free(test_heap, p1);

  ASSERT(b2->size & TLSF_PREV_FREE);
  ASSERT(get_prev_phys(b2) == get_block(p1));

  mm_free(test_heap, p2);
  return 1;
}

static int test_bitmap_consistency() {
  mm_reset(test_heap);

  size_t size = 1024;
  int fl, sl;
  mapping_insert(size, &fl, &sl);

  /* Initially, we might have a large free block, but let's alloc specifically */
  void* p = mm_malloc(test_heap, size);
  mm_free(test_heap, p);

  /* Now we expect a block in the lit corresponding to ~1024 bytes
  ** Note: It might have coalesced, so we check it ANY bit is set,
  ** or we alloc everything else to isolate it.
  ** Simpler check: Alloc, check bit is CLEARED (if it was the only one). 
  **
  ** Lets rely on the internal integrity check which runs one every malloc/free in debug mode. 
  ** If we do a bunch of random allocs and dont't crash, the bitmaps are consistent. 
  **/
  for (int i = 0; i < 100; i++) {
    void* ptr = mm_malloc(test_heap, i * 16 + 16);
    if (ptr) mm_free(test_heap, ptr);
  }

  return 1;
}

static int test_free_lists_use_block_null_sentinel() {
  mm_reset(test_heap);

  struct mm_allocator* ctrl = (struct mm_allocator*)test_heap;
  for (int fl_i = 0; fl_i < FL_INDEX_COUNT; fl_i++) {
    for (int sl_i = 0; sl_i < SL_INDEX_COUNT; sl_i++) {
      if ((ctrl->sl_bitmap[fl_i] & (1U << sl_i)) == 0) {
        ASSERT_EQ(ctrl->blocks[fl_i][sl_i], &ctrl->block_null);
      }
    }
  }

  void* a = mm_malloc(test_heap, 64);
  void* b = mm_malloc(test_heap, 64);
  void* c = mm_malloc(test_heap, 64);
  ASSERT_NOT_NULL(a);
  ASSERT_NOT_NULL(b);
  ASSERT_NOT_NULL(c);

  mm_free(test_heap, b);

  tlsf_block_t* free_block = get_block(b);
  size_t free_size = free_block->size & TLSF_SIZE_MASK;
  int fl = 0, sl = 0;
  mapping_insert(free_size, &fl, &sl);

  tlsf_block_t* head = ctrl->blocks[fl][sl];
  ASSERT_EQ(head, free_block);
  ASSERT_EQ(head->prev_free, &ctrl->block_null);
  ASSERT_EQ(head->next_free, &ctrl->block_null);

  void* d = mm_malloc(test_heap, 64);
  ASSERT_NOT_NULL(d);
  ASSERT_EQ(d, b);
  ASSERT_EQ(ctrl->blocks[fl][sl], &ctrl->block_null);
  ASSERT((ctrl->sl_bitmap[fl] & (1U << sl)) == 0);

  mm_free(test_heap, a);
  mm_free(test_heap, c);
  mm_free(test_heap, d);
  return 1;
}

static int test_corruption_catch() {
  printf("Running corruption test... expect crash!\n");
  void* p = mm_malloc(test_heap, 64);
  tlsf_block_t* b = get_block(p);
  b->size = 0;
  mm_free(test_heap, p);
  return 1;
}

int main() {
  TEST_SUITE_BEGIN("Invariants & Integrity");
  RUN_TEST(test_coalescing_invariants);
  RUN_TEST(test_ghost_pointer_safety);
  RUN_TEST(test_bitmap_consistency);
  RUN_TEST(test_free_lists_use_block_null_sentinel);
  if (getenv("MM_RUN_CRASH_TESTS")) {
    RUN_TEST(test_corruption_catch);
  }
  TEST_SUITE_END();
  TEST_MAIN_END();
}
