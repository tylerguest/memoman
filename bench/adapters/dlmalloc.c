/* SPDX-License-Identifier: MIT */
/* Doug Lea's malloc 2.8.6 as an mspace on the benchmark arena: no mmap, no
** morecore, no locks, so it never leaves the arena. */
#include "../alloc_api.h"
#include <stddef.h>

typedef void* mspace;
mspace create_mspace_with_base(void* base, size_t capacity, int locked);
void* mspace_malloc(mspace msp, size_t bytes);
void* mspace_memalign(mspace msp, size_t alignment, size_t bytes);
void mspace_free(mspace msp, void* mem);

static size_t overhead(void) { return 0; }
static void* init(void* arena, size_t len) { return create_mspace_with_base(arena, len, 0); }

static void* alloc(void* st, size_t size, size_t align) {
  return align > 2 * sizeof(void*) ? mspace_memalign(st, align, size) : mspace_malloc(st, size);
}

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)size;
  (void)align;
  mspace_free(st, p);
}

const bench_alloc_t bench_dlmalloc = {"dlmalloc", "2.8.6", 1, overhead, init, alloc, dealloc};
