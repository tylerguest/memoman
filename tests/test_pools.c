#include "test_framework.h"
#include "../src/memoman.h"
#include <stdint.h>

static int test_allocation_across_pools(void) {
  /* Pool 1: the control structure plus ~4 KB for allocation (12 KB on 64-bit, where mm_size() is ~8 KB). */
  uint8_t pool1[12288] __attribute__((aligned(8)));
  const size_t pool1_bytes = mm_size() + 4216;
  ASSERT_LE(pool1_bytes, sizeof(pool1));
  mm_t alloc = mm_create_with_pool(pool1, pool1_bytes);
  
  /* Fill Pool 1 */
  void* p1 = mm_malloc(alloc, 3000);
  ASSERT_NOT_NULL(p1);

  /* Try to alloc another 3000 - should fail */
  void* p2 = mm_malloc(alloc, 3000);
  ASSERT_NULL(p2);

  /* Add Pool 2: 8KB */
  uint8_t pool2[8192] __attribute__((aligned(8)));
  ASSERT_NOT_NULL(mm_add_pool(alloc, pool2, sizeof(pool2)));

  /* Now alloc should succeed (from Pool 2) */
  p2 = mm_malloc(alloc, 3000);
  ASSERT_NOT_NULL(p2);

  /* Verify pointers are in different regions */
  uintptr_t addr1 = (uintptr_t)p1;
  uintptr_t addr2 = (uintptr_t)p2;
  uintptr_t diff = (addr1 > addr2) ? (addr1 - addr2) : (addr2 - addr1);
  ASSERT_GT(diff, 4096);

  mm_destroy(alloc);
  return 1;
}

static int test_add_pool_rejects_misaligned_start(void) {
  uint8_t backing[64 * 1024] __attribute__((aligned(16)));
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);

  uint8_t pool2[8192] __attribute__((aligned(16)));
  void* misaligned = (void*)((uintptr_t)pool2 + 1);
  ASSERT_NULL(mm_add_pool(alloc, misaligned, sizeof(pool2) - 1));
  ASSERT(mm_validate(alloc));
  mm_destroy(alloc);
  return 1;
}

static int test_add_pool_rejects_overlap(void) {
  uint8_t backing[64 * 1024] __attribute__((aligned(16)));
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);

  size_t offset = mm_size() + 1024;
  size_t align = mm_align_size();
  offset = (offset + (align - 1)) & ~(align - 1);

  mm_pool_t overlap = mm_add_pool(alloc, backing + offset, 4096);
  ASSERT_NULL(overlap);
  ASSERT(mm_validate(alloc));
  mm_destroy(alloc);
  return 1;
}

static int test_add_pool_rejects_control_overlap(void) {
  uint8_t backing[16384] __attribute__((aligned(64)));
  uint8_t* control = backing + 4096;
  const size_t control_size = mm_size();
  const size_t alignment = mm_align_size();
  ASSERT_LE(control_size, sizeof(backing) - 8192);

  mm_t alloc = mm_create(control);
  ASSERT_NOT_NULL(alloc);

  /* Reject a pool crossing either end of the control buffer. */
  ASSERT_NULL(mm_add_pool(alloc, backing, 4096 + alignment));
  ASSERT_NULL(mm_add_pool(alloc, control + control_size - sizeof(size_t), 4096));
  ASSERT_NULL(mm_get_pool(alloc));
  ASSERT(mm_validate(alloc));

  /* Touching either boundary is legal. */
  ASSERT_NOT_NULL(mm_add_pool(alloc, backing, 4096));
  ASSERT_NOT_NULL(mm_add_pool(alloc, control + control_size, 4096));
  void* ptr = mm_malloc(alloc, 128);
  ASSERT_NOT_NULL(ptr);
  mm_free(alloc, ptr);
  ASSERT(mm_validate(alloc));
  return 1;
}

static int test_pool_layout_prev_phys_outside_pool(void) {
  uint8_t backing[64 * 1024] __attribute__((aligned(16)));
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);

  mm_pool_t pool = mm_get_pool(alloc);
  ASSERT_NOT_NULL(pool);

  /* The pool starts with its header; the first block follows, and its prev-phys slot is the header's last word. */
  mm_pool_t hdr = pool;
  ASSERT_EQ((char*)hdr->end, (char*)backing + sizeof(backing));
  tlsf_block_t* first = (tlsf_block_t*)((char*)pool + sizeof(struct mm_pool));
  ASSERT_EQ(block_is_prev_free(first), 0);

  tlsf_block_t* epilogue = (tlsf_block_t*)(hdr->end - BLOCK_HEADER_OVERHEAD);
  ASSERT(block_size(epilogue) == 0);
  ASSERT(block_is_prev_free(epilogue));
  mm_destroy(alloc);
  return 1;
}

int main(void) {
  /* 
   * Note: These tests use stack-allocated pools and do not use the 
   * global test instance from test_framework.h
   */
  printf("\n" COLOR_BOLD "=== Discontiguous Pools ===" COLOR_RESET "\n");
  
  RUN_TEST(test_allocation_across_pools);
  RUN_TEST(test_add_pool_rejects_misaligned_start);
  RUN_TEST(test_add_pool_rejects_overlap);
  RUN_TEST(test_add_pool_rejects_control_overlap);
  RUN_TEST(test_pool_layout_prev_phys_outside_pool);
  
  TEST_MAIN_END();
}
