/* SPDX-License-Identifier: MIT */
/*
** Regression test for REVIEW.md #1: a pool whose main block exceeds
** mm_block_size_max() mapped to fl == FL_INDEX_COUNT and wrote past the
** control structure's bucket tables (segfault). Such pools must be rejected;
** the largest pool that fits must still work.
**
** Pools are MAP_NORESERVE mappings: only the pages holding block headers are
** ever touched, so multi-GiB pools cost a few KiB of real memory.
*/
#define _DEFAULT_SOURCE
#include "test_framework.h"
#include "memoman_test_internal.h"

#include <stdint.h>
#include <sys/mman.h>

/* Main block = pool bytes minus the first block's header and the epilogue. */
#define POOL_FOR_BLOCK(block) ((block) + 2 * BLOCK_HEADER_OVERHEAD)

static size_t max_pool(void) { return POOL_FOR_BLOCK(mm_block_size_max()); }

static void* map_noreserve(size_t bytes) {
  void* p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}

/* A test that skips its cases proves nothing. On 64-bit, NORESERVE mappings of a few GiB always fit in the
** address space, so failing to map (e.g. under `ulimit -v`) fails the test. 32-bit may legitimately lack the
** address space; there the case is skipped. */
static int map_failed(size_t bytes) {
  printf("  cannot map %zu bytes%s\n", bytes, sizeof(void*) >= 8 ? " (raise ulimit -v)" : ", skipped on 32-bit");
  return sizeof(void*) < 8;
}

/* Control structure lives outside the pool so the pool size is exact. */
static _Alignas(16) unsigned char control_mem[sizeof(mm_allocator_t)];

/* The largest pool is accepted, usable, and validates. */
static int test_max_pool_accepted(void) {
  size_t bytes = max_pool();
  void* mem = map_noreserve(bytes);
  if (!mem) return map_failed(bytes);
  tlsf_t alloc = mm_create(control_mem);
  ASSERT_NOT_NULL(alloc);
  pool_t pool = mm_add_pool(alloc, mem, bytes);
  ASSERT_NOT_NULL(pool);
  ASSERT((mm_validate)(alloc));
  void* p = (mm_malloc)(alloc, 1 << 20);
  ASSERT_NOT_NULL(p);
  memset(p, 0xA5, 64);
  (mm_free)(alloc, p);
  ASSERT((mm_validate)(alloc));
  (mm_destroy)(alloc);
  munmap(mem, bytes);
  return 1;
}

/* One alignment step past the largest pool, and the confirmed 5 GiB crash, are rejected. */
static int test_oversized_pools_rejected(void) {
  const size_t sizes[] = {
    max_pool() + ALIGNMENT,
    max_pool() + mm_block_size_max() / 4, /* 5 GiB on 64-bit: the confirmed crash */
  };
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    size_t bytes = sizes[i] & ~(size_t)(ALIGNMENT - 1);
    void* mem = map_noreserve(bytes);
    if (!mem) {
      if (!map_failed(bytes)) return 0;
      continue;
    }
    tlsf_t alloc = mm_create(control_mem);
    ASSERT_NOT_NULL(alloc);
    ASSERT_NULL(mm_add_pool(alloc, mem, bytes));
    ASSERT((mm_validate)(alloc));
    /* The allocator stays usable: a valid pool can still be added afterwards. */
    static _Alignas(16) unsigned char small[64 * 1024];
    ASSERT_NOT_NULL(mm_add_pool(alloc, small, sizeof(small)));
    void* p = (mm_malloc)(alloc, 100);
    ASSERT_NOT_NULL(p);
    (mm_free)(alloc, p);
    ASSERT((mm_validate)(alloc));
    (mm_destroy)(alloc);
    munmap(mem, bytes);
  }
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("Regression #1: pool size limit");
  RUN_TEST(test_max_pool_accepted);
  RUN_TEST(test_oversized_pools_rejected);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
