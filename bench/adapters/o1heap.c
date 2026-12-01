/* SPDX-License-Identifier: MIT */
/* o1heap (github.com/pavel-kirienko/o1heap): constant-time half-fit allocator.
** Every block is aligned to O1HEAP_ALIGNMENT (16 on 64-bit); there is no
** aligned-allocation API, so 32-byte requests get 16. */
#include "../alloc_api.h"
#include "o1heap.h"

static size_t overhead(void) { return 0; }

static void* init(void* arena, size_t len) { return o1heapInit(arena, len); }

static void* alloc(void* st, size_t size, size_t align) {
  (void)align;
  return o1heapAllocate((O1HeapInstance*)st, size);
}

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)size;
  (void)align;
  o1heapFree((O1HeapInstance*)st, p);
}

const bench_alloc_t bench_o1heap = {"o1heap", "3.0.0", 0, overhead, init, alloc, dealloc};
