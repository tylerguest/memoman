/* SPDX-License-Identifier: MIT */
/* The system malloc, as a reference point. It ignores the arena (it uses its
** own heap and thread caches), so it is not bounded the way the others are. */
#define _POSIX_C_SOURCE 200112L
#include "../alloc_api.h"
#include <stdlib.h>

static size_t overhead(void) { return 0; }

static void* init(void* arena, size_t len) {
  (void)len;
  return arena;
}

static void* alloc(void* st, size_t size, size_t align) {
  (void)st;
  if (align <= 2 * sizeof(void*)) return malloc(size);
  void* p = NULL;
  return posix_memalign(&p, align, size) == 0 ? p : NULL;
}

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)st;
  (void)size;
  (void)align;
  free(p);
}

const bench_alloc_t bench_glibc = {"glibc malloc", "system", 1, overhead, init, alloc, dealloc};
