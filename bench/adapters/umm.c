/* SPDX-License-Identifier: MIT */
/* umm_malloc (github.com/rhempel/umm_malloc), default configuration (best fit).
** A single global heap with 8-byte blocks; no aligned-allocation API. */
#include "../alloc_api.h"
#include "umm_malloc.h"
#include <stdint.h>

/* umm_malloc's own umm_init() (unused here; we call umm_init_heap) expects the
** port to define a default heap. */
void* UMM_MALLOC_CFG_HEAP_ADDR = 0;
uint32_t UMM_MALLOC_CFG_HEAP_SIZE = 0;

static size_t overhead(void) { return 0; }

static void* init(void* arena, size_t len) {
  umm_init_heap(arena, len);
  return arena;
}

static void* alloc(void* st, size_t size, size_t align) {
  (void)st;
  (void)align;
  return umm_malloc(size);
}

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)st;
  (void)size;
  (void)align;
  umm_free(p);
}

const bench_alloc_t bench_umm = {"umm_malloc", "v1.1.2", 0, overhead, init, alloc, dealloc};
