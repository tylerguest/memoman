#include "test_framework.h"

static int test_basic_alignment(void) {
  void* ptr1 = mm_malloc(test_heap, 1);
  void* ptr2 = mm_malloc(test_heap, 7);
  void* ptr3 = mm_malloc(test_heap, 8);
  void* ptr4 = mm_malloc(test_heap, 9);
  void* ptr5 = mm_malloc(test_heap, 13);
  void* ptr6 = mm_malloc(test_heap, 16);
  void* ptr7 = mm_malloc(test_heap, 17);

  ASSERT_EQ((uintptr_t)ptr1 % ALIGNMENT, 0);
  ASSERT_EQ((uintptr_t)ptr2 % ALIGNMENT, 0);
  ASSERT_EQ((uintptr_t)ptr3 % ALIGNMENT, 0);
  ASSERT_EQ((uintptr_t)ptr4 % ALIGNMENT, 0);
  ASSERT_EQ((uintptr_t)ptr5 % ALIGNMENT, 0);
  ASSERT_EQ((uintptr_t)ptr6 % ALIGNMENT, 0);
  ASSERT_EQ((uintptr_t)ptr7 % ALIGNMENT, 0);
  return 1;
}

static int test_memalign_basic(void) {
  uint8_t backing[64 * 1024] __attribute__((aligned(16)));
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);

  void* p = mm_memalign(alloc, 64, 256);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ((uintptr_t)p % 64, 0);
  ASSERT_GE(mm_block_size(p), 256u);

  mm_free(alloc, p);
  ASSERT(mm_validate(alloc));
  mm_destroy(alloc);
  return 1;
}

static int test_memalign_pads_inside_block(void) {
  uint8_t backing[64 * 1024 + 64] __attribute__((aligned(16)));
  void* mem = NULL;
  size_t mem_bytes = 0;

  for (size_t offset = 0; offset < 64; offset += sizeof(size_t)) {
    uintptr_t pool_user = (uintptr_t)pool_first_block((mm_pool_t)(backing + offset + mm_size())) + BLOCK_HEADER_OVERHEAD;
    if (pool_user % 64) { /* the first payload is not 64-aligned, so memalign(64) must pad */
      mem = (void*)(backing + offset);
      mem_bytes = sizeof(backing) - offset;
      break;
    }
  }
  ASSERT_NOT_NULL(mem);

  mm_t alloc = mm_create_with_pool(mem, mem_bytes);
  ASSERT_NOT_NULL(alloc);

  void* p = mm_memalign(alloc, 64, 128);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ((uintptr_t)p % 64, 0);

  /* Padded (#35): p lies inside the pool's first block, past its payload start, and the word before p
  ** leads mm_free back to that block. */
  ASSERT_EQ(user_to_block(p), pool_first_block(mm_get_pool(alloc)));
  ASSERT((char*)p > (char*)block_to_user(user_to_block(p)));
  ASSERT_GE(mm_block_size(p), 128u);

  mm_free(alloc, p);
  ASSERT(mm_validate(alloc));
  mm_destroy(alloc);
  return 1;
}

static int test_memalign_no_prefix_when_aligned(void) {
  /* Every payload has the natural alignment, so memalign at that alignment needs no padding. */
  uint8_t backing[16 * 1024] __attribute__((aligned(16)));
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);

  void* p = mm_memalign(alloc, ALIGNMENT, 128);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ((uintptr_t)p % ALIGNMENT, 0);

  tlsf_block_t* block = (tlsf_block_t*)((char*)p - BLOCK_HEADER_OVERHEAD);
  ASSERT(!block_is_prev_free(block));

  mm_free(alloc, p);
  ASSERT(mm_validate(alloc));
  mm_destroy(alloc);
  return 1;
}

static int test_memalign_stress_pattern(void) {
  uint8_t backing[128 * 1024] __attribute__((aligned(16)));
  mm_t alloc = mm_create_with_pool(backing, sizeof(backing));
  ASSERT_NOT_NULL(alloc);

  const size_t aligns[] = {16, 32, 64, 128, 256, 512};
  const size_t sizes[] = {1, 7, 31, 63, 127, 255, 511, 1024, 2048, 4096};
  const size_t align_count = sizeof(aligns) / sizeof(aligns[0]);
  const size_t size_count = sizeof(sizes) / sizeof(sizes[0]);

  void* ptrs[32] = {0};
  size_t idx = 0;
  for (size_t i = 0; i < align_count; i++) {
    for (size_t j = 0; j < size_count; j++) {
      void* p = mm_memalign(alloc, aligns[i], sizes[j]);
      ASSERT_NOT_NULL(p);
      ASSERT_EQ((uintptr_t)p % aligns[i], 0);
      ASSERT_GE(mm_block_size(p), sizes[j]);

      ptrs[idx++] = p;
      if (idx == (sizeof(ptrs) / sizeof(ptrs[0]))) {
        for (size_t k = 0; k < idx; k++) mm_free(alloc, ptrs[k]);
        ASSERT(mm_validate(alloc));
        idx = 0;
      }
    }
  }

  for (size_t k = 0; k < idx; k++) mm_free(alloc, ptrs[k]);
  ASSERT(mm_validate(alloc));
  mm_destroy(alloc);
  return 1;
}

/* A padded mm_memalign result: mm_block_size counts from the pointer, and realloc (which moves it, to the
** default alignment) keeps the data, both growing and shrinking. */
static int test_realloc_of_padded_block(void) {
  for (size_t al = 2 * ALIGNMENT; al <= 1024; al <<= 1) {
    unsigned char* pad = mm_malloc(test_heap, 8); /* so the next payload is unlikely to be `al`-aligned */
    unsigned char* p = mm_memalign(test_heap, al, 100);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ((uintptr_t)p % al, 0);
    const size_t usable = mm_block_size(p);
    ASSERT_GE(usable, 100u);
    ASSERT((char*)p + usable == (char*)block_next(user_to_block(p))); /* usable bytes end at the block end */
    for (size_t i = 0; i < 100; i++) p[i] = (unsigned char)(i + al);

    unsigned char* q = mm_realloc(test_heap, p, 300);
    ASSERT_NOT_NULL(q);
    for (size_t i = 0; i < 100; i++) ASSERT_EQ(q[i], (unsigned char)(i + al));
    mm_free(test_heap, q);

    p = mm_memalign(test_heap, al, 100);
    ASSERT_NOT_NULL(p);
    for (size_t i = 0; i < 100; i++) p[i] = (unsigned char)(i * 3);
    q = mm_realloc(test_heap, p, 40);
    ASSERT_NOT_NULL(q);
    for (size_t i = 0; i < 40; i++) ASSERT_EQ(q[i], (unsigned char)(i * 3));
    mm_free(test_heap, q);
    mm_free(test_heap, pad);
    ASSERT(mm_validate(test_heap));
  }
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Alignment");
  RUN_TEST(test_basic_alignment);
  RUN_TEST(test_memalign_basic);
  RUN_TEST(test_memalign_pads_inside_block);
  RUN_TEST(test_memalign_no_prefix_when_aligned);
  RUN_TEST(test_memalign_stress_pattern);
  RUN_TEST(test_realloc_of_padded_block);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
