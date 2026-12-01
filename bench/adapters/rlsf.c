/* SPDX-License-Identifier: MIT */
/* rlsf (crates.io/crates/rlsf) through the C ABI in bench/rlsf_ffi. */
#include "../alloc_api.h"
#include <stddef.h>

void* rlsf_bench_init(void* arena, size_t len);
void* rlsf_bench_alloc(void* state, size_t size, size_t align);
void rlsf_bench_free(void* state, void* ptr, size_t align);
size_t rlsf_bench_control_size(void);

static size_t overhead(void) { return rlsf_bench_control_size(); }
static void* init(void* arena, size_t len) { return rlsf_bench_init(arena, len); }
static void* alloc(void* st, size_t size, size_t align) { return rlsf_bench_alloc(st, size, align); }

static void dealloc(void* st, void* p, size_t size, size_t align) {
  (void)size;
  rlsf_bench_free(st, p, align);
}

const bench_alloc_t bench_rlsf = {"rlsf", "0.2.3", 1, overhead, init, alloc, dealloc};
