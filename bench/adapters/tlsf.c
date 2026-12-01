/* SPDX-License-Identifier: MIT */
/* Matthew Conte's TLSF 3.1 (github.com/mattconte/tlsf). */
#include "../alloc_api.h"
#include "tlsf.h"

static size_t overhead(void) { return tlsf_size(); }
static void* init(void* arena, size_t len) { return tlsf_create_with_pool(arena, len); }

static void* alloc(void* st, size_t size, size_t align) {
  return align > tlsf_align_size() ? tlsf_memalign((tlsf_t)st, align, size) : tlsf_malloc((tlsf_t)st, size);
}

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)size;
  (void)align;
  tlsf_free((tlsf_t)st, p);
}

const bench_alloc_t bench_tlsf = {"Conte TLSF", "deff9ab", 1, overhead, init, alloc, dealloc};
