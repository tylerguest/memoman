#include "test_framework.h"

static int ref_fls_u32(unsigned int word) {
  if (!word) return -1;
  int bit = 31;
  while ((word & (1U << bit)) == 0) bit--;
  return bit;
}

static int ref_fls_sizet(size_t size) {
  if (!size) return -1;
#if SIZE_MAX > 0xffffffffu
  unsigned int high = (unsigned int)(size >> 32);
  if (high) return 32 + ref_fls_u32(high);
  return ref_fls_u32((unsigned int)(size & 0xffffffffu));
#else
  return ref_fls_u32((unsigned int)size);
#endif
}

/* Reference TLSF 3.1 mapping, written independently of the allocator. */
static void ref_mapping_insert(size_t size, int* fli, int* sli) {
  const size_t small_block_size = (size_t)1 << FL_INDEX_SHIFT;
  int fl, sl;

  if (size < small_block_size) {
    fl = 0;
    sl = (int)size / (int)(small_block_size / SL_INDEX_COUNT);
  } else {
    fl = ref_fls_sizet(size);
    sl = (int)(size >> (fl - SL_INDEX_COUNT_LOG2)) ^ (1 << SL_INDEX_COUNT_LOG2);
    fl -= (FL_INDEX_SHIFT - 1);
  }

  *fli = fl;
  *sli = sl;
}

static int check_mapping_insert(size_t size) {
  int got_fl, got_sl;
  int exp_fl, exp_sl;

  mapping_insert(size, &got_fl, &got_sl);
  ref_mapping_insert(size, &exp_fl, &exp_sl);

  if (got_fl != exp_fl || got_sl != exp_sl) {
    printf("    [FAIL] insert size %zu: got (%d,%d) expected (%d,%d)\n", size, got_fl, got_sl, exp_fl, exp_sl);
    return 0;
  }
  return 1;
}

static int test_small_blocks(void) {
  /* Exact parity spot checks. */
  static const size_t sizes[] = {0, 1, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, 255};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    if (!check_mapping_insert(sizes[i])) return 0;
  }
  return 1;
}

static int test_large_blocks(void) {
  static const size_t sizes[] = {256, 257, 511, 512, 513, 1023, 1024, 4095, 4096};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    if (!check_mapping_insert(sizes[i])) return 0;
  }
  return 1;
}

static int test_automated_coverage(void) {
  /* Sweep sizes deterministically and compare to the reference mapping. */
  for (size_t s = 0; s < 1024 * 1024; s += (s < 512 ? 1 : 64)) {
    if (!check_mapping_insert(s)) return 0;
  }
  return 1;
}

/* The bit scans of whichever branch is compiled (the portable one under MEMOMAN_NO_BUILTINS, #10) against
** the reference: zero, every single bit, every low and high mask, and pseudo-random words. */
static int check_bit_scans(size_t word) {
  const unsigned int w32 = (unsigned int)word;
  const int ref_ffs = w32 ? ref_fls_u32(w32 & (0u - w32)) : -1;
  if (ffs_u32(w32) != ref_ffs || fls_sizet(word) != ref_fls_sizet(word)) {
    printf("    [FAIL] bit scans of %zx: ffs %d/%d fls_sizet %d/%d\n", word, ffs_u32(w32), ref_ffs, fls_sizet(word),
           ref_fls_sizet(word));
    return 0;
  }
  return 1;
}

static int test_bit_scans(void) {
  ASSERT(check_bit_scans(0));
  for (unsigned i = 0; i < sizeof(size_t) * 8; i++) {
    ASSERT(check_bit_scans((size_t)1 << i));
    ASSERT(check_bit_scans(((size_t)1 << i) - 1));
    ASSERT(check_bit_scans(~(size_t)0 << i));
  }
  uint64_t x = 0x9E3779B97F4A7C15ull;
  for (int i = 0; i < 100000; i++) {
    x ^= x << 13, x ^= x >> 7, x ^= x << 17;
    ASSERT(check_bit_scans((size_t)(x >> (x & 31))));
  }
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("TLSF Mapping Parity");
  RUN_TEST(test_small_blocks);
  RUN_TEST(test_large_blocks);
  RUN_TEST(test_automated_coverage);
  RUN_TEST(test_bit_scans);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
