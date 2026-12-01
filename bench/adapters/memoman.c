/* SPDX-License-Identifier: MIT */
#include "../alloc_api.h"
#include "memoman.h"

static size_t overhead(void) { return mm_size(); }
static void* init(void* arena, size_t len) { return mm_create_with_pool(arena, len); }

static void* alloc(void* st, size_t size, size_t align) {
  return align > mm_align_size() ? mm_memalign((tlsf_t)st, align, size) : mm_malloc((tlsf_t)st, size);
}

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)size;
  (void)align;
  mm_free((tlsf_t)st, p);
}

const bench_alloc_t bench_memoman = {"memoman", BENCH_MEMOMAN_VERSION, 1, overhead, init, alloc, dealloc};
