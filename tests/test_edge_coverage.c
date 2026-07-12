#include "test_framework.h"
#include "memoman_test_internal.h"
#include <stdint.h>

/*
** Edge-case coverage from docs/improvement-plan.md section 3.
** Uses explicit allocator handles throughout, so this file deliberately
** does NOT use TEST_SUITE_BEGIN/END (which would spin up the shared
** _test_allocator and free its pool without mm_destroy registration cleanup).
*/

static uint8_t backing[256 * 1024] __attribute__((aligned(16)));

static int malloc_zero_returns_null(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  ASSERT_NULL((mm_malloc)(mm, 0));
  (mm_destroy)(mm);
  return 1;
}

static int malloc_block_size_max_graceful(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);

  size_t max = mm_block_size_max();
  /* The pool is far smaller than max, so this must return NULL, not crash. */
  ASSERT_NULL((mm_malloc)(mm, max));
  /* One byte over max also NULL. */
  ASSERT_NULL((mm_malloc)(mm, max + 1));

  (mm_destroy)(mm);
  return 1;
}

static int memalign_align_zero_returns_null(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  ASSERT_NULL((mm_memalign)(mm, 0, 64));
  (mm_destroy)(mm);
  return 1;
}

static int memalign_align_one_delegates_to_malloc(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  void* p = (mm_memalign)(mm, 1, 100);
  ASSERT_NOT_NULL(p);
  ASSERT_GE((mm_block_size)(p), 100u);
  (mm_free)(mm, p);
  (mm_destroy)(mm);
  return 1;
}

static int memalign_non_power_of_two_returns_null(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  ASSERT_NULL((mm_memalign)(mm, 3, 64));
  ASSERT_NULL((mm_memalign)(mm, 5, 64));
  ASSERT_NULL((mm_memalign)(mm, 6, 64));
  ASSERT_NULL((mm_memalign)(mm, 7, 64));
  (mm_destroy)(mm);
  return 1;
}

static int memalign_zero_bytes_returns_null(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  ASSERT_NULL((mm_memalign)(mm, 64, 0));
  (mm_destroy)(mm);
  return 1;
}

static void count_used_walker(void* ptr, size_t size, int used, void* user) {
  (void)ptr; (void)size;
  if (used) (*(int*)user)++;
}

static int walk_pool_no_live_used_blocks(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  pool_t p = mm_get_pool(mm);
  ASSERT_NOT_NULL(p);

  int used = 0;
  mm_walk_pool(p, count_used_walker, &used);
  ASSERT_EQ(used, 0);

  (mm_destroy)(mm);
  return 1;
}

static int walk_pool_counts_live_blocks(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  pool_t p = mm_get_pool(mm);
  ASSERT_NOT_NULL(p);

  void* a = (mm_malloc)(mm, 1024);
  ASSERT_NOT_NULL(a);
  void* b = (mm_malloc)(mm, 2048);
  ASSERT_NOT_NULL(b);

  int used = 0;
  mm_walk_pool(p, count_used_walker, &used);
  ASSERT_EQ(used, 2);

  (mm_free)(mm, a);
  (mm_free)(mm, b);
  (mm_destroy)(mm);
  return 1;
}

static int check_corrupted_heap_returns_nonzero(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);

  void* p = (mm_malloc)(mm, 256);
  ASSERT_NOT_NULL(p);
  size_t* hdr = (size_t*)((char*)p - sizeof(size_t));

  /* Save the real header, then mark the allocated block as free without
     inserting it into a free list. This breaks the physical/logical
     free-block count invariant that mm_validate checks. */
  size_t saved = *hdr;
  *hdr |= TLSF_BLOCK_FREE;

  ASSERT_NE(mm_check(mm), 0); /* TLSF-style: returns nonzero on failure. */

  /* Restore the header so cleanup leaves a consistent heap. */
  *hdr = saved;
  ASSERT_EQ(mm_check(mm), 0);
  (mm_free)(mm, p);
  (mm_destroy)(mm);
  return 1;
}

static int check_pool_corrupted_returns_nonzero(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  pool_t p = mm_get_pool(mm);
  ASSERT_NOT_NULL(p);

  void* blk = (mm_malloc)(mm, 256);
  ASSERT_NOT_NULL(blk);
  size_t* hdr = (size_t*)((char*)blk - sizeof(size_t));

  size_t saved = *hdr;
  *hdr |= TLSF_BLOCK_FREE; /* mark free while still allocated */

  ASSERT_NE(mm_check_pool(p), 0);

  /* Restore header before cleanup. */
  *hdr = saved;
  ASSERT_EQ(mm_check_pool(p), 0);
  (mm_free)(mm, blk);
  (mm_destroy)(mm);
  return 1;
}

static int remove_pool_primary_succeeds(void) {
  uint8_t pool[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool, sizeof(pool));
  ASSERT_NOT_NULL(mm);
  pool_t primary = mm_get_pool(mm);
  ASSERT_NOT_NULL(primary);

  /* Primary pool is all-free at this point; removal should succeed. */
  mm_remove_pool(mm, primary);
  /* After removal, no active pools remain. */
  ASSERT_NULL(mm_get_pool(mm));

  (mm_destroy)(mm);
  return 1;
}

static int reset_multi_pool_mixed_liveness_fails(void) {
  static unsigned char pool_a[64 * 1024] __attribute__((aligned(16)));
  static unsigned char pool_b[64 * 1024] __attribute__((aligned(16)));
  tlsf_t mm = mm_create_with_pool(pool_a, sizeof(pool_a));
  ASSERT_NOT_NULL(mm);
  ASSERT_NOT_NULL(mm_add_pool(mm, pool_b, sizeof(pool_b)));

  void* live = (mm_malloc)(mm, 512);
  ASSERT_NOT_NULL(live);

  /* Reset must refuse: a live allocation exists. */
  ASSERT_EQ(mm_reset(mm), 0);

  (mm_free)(mm, live);
  /* Now fully free -> reset should succeed. */
  ASSERT_EQ(mm_reset(mm), 1);

  (mm_destroy)(mm);
  return 1;
}

static int create_misaligned_mem_returns_null(void) {
  /* backing is 16-aligned; offset by 1 to break sizeof(size_t) alignment. */
  void* misaligned = (void*)((uintptr_t)backing + 1);
  ASSERT_NULL(mm_create(misaligned));
  return 1;
}

static int create_with_pool_misaligned_returns_null(void) {
  void* misaligned = (void*)((uintptr_t)backing + 1);
  ASSERT_NULL(mm_create_with_pool(misaligned, sizeof(backing) - 1));
  return 1;
}

static int init_in_place_null_returns_null(void) {
  ASSERT_NULL(mm_init_in_place(NULL, 1024));
  return 1;
}

static int init_in_place_too_small_returns_null(void) {
  static unsigned char tiny[32] __attribute__((aligned(16)));
  ASSERT_NULL(mm_init_in_place(tiny, sizeof(tiny)));
  return 1;
}

static int init_in_place_misaligned_returns_null(void) {
  void* misaligned = (void*)((uintptr_t)backing + 1);
  ASSERT_NULL(mm_init_in_place(misaligned, 1024));
  return 1;
}

int main(void) {
  printf("\n" COLOR_BOLD "=== Edge coverage ===" COLOR_RESET "\n");
  mm_init(); /* framework also builds the shared allocator; harmless here. */

  TEST_SECTION("malloc");
  RUN_TEST(malloc_zero_returns_null);
  RUN_TEST(malloc_block_size_max_graceful);
  TEST_SECTION("memalign");
  RUN_TEST(memalign_align_zero_returns_null);
  RUN_TEST(memalign_align_one_delegates_to_malloc);
  RUN_TEST(memalign_non_power_of_two_returns_null);
  RUN_TEST(memalign_zero_bytes_returns_null);
  TEST_SECTION("walk_pool");
  RUN_TEST(walk_pool_no_live_used_blocks);
  RUN_TEST(walk_pool_counts_live_blocks);
  TEST_SECTION("check / check_pool corruption");
  RUN_TEST(check_corrupted_heap_returns_nonzero);
  RUN_TEST(check_pool_corrupted_returns_nonzero);
  TEST_SECTION("pool lifecycle");
  RUN_TEST(remove_pool_primary_succeeds);
  RUN_TEST(reset_multi_pool_mixed_liveness_fails);
  TEST_SECTION("create / init_in_place inputs");
  RUN_TEST(create_misaligned_mem_returns_null);
  RUN_TEST(create_with_pool_misaligned_returns_null);
  RUN_TEST(init_in_place_null_returns_null);
  RUN_TEST(init_in_place_too_small_returns_null);
  RUN_TEST(init_in_place_misaligned_returns_null);

  /* Clean up the shared allocator we never used, but the framework owns it. */
  _test_destroy();

  printf("\n" COLOR_BOLD "=== Results ===" COLOR_RESET "\n");
  printf("Passed: " COLOR_GREEN "%d" COLOR_RESET "\n", _tests_passed);
  printf("Failed: %s%d" COLOR_RESET "\n", _tests_failed > 0 ? COLOR_RED : "", _tests_failed);
  TEST_MAIN_END();
}