/* SPDX-License-Identifier: MIT */
#include "../alloc_api.h"
#include "memoman.h"

#ifndef BENCH_MEMOMAN_NAME
#define BENCH_MEMOMAN_NAME "memoman"
#endif

static size_t overhead(void) { return mm_size(); }
static void* init(void* arena, size_t len) { return mm_create_with_pool(arena, len); }

static void* alloc(void* st, size_t size, size_t align) {
  return mm_memalign((mm_t)st, align, size);
}

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)size;
  (void)align;
  mm_free((mm_t)st, p);
}

const bench_alloc_t bench_memoman = {BENCH_MEMOMAN_NAME, BENCH_MEMOMAN_VERSION, 1, overhead, init, alloc, dealloc};
