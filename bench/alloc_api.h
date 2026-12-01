/* SPDX-License-Identifier: MIT */
/*
** The interface every benchmarked allocator implements, one adapter per file
** (bench/adapters/). Keeping each allocator in its own translation unit avoids
** clashes such as memoman and Conte's TLSF both defining `tlsf_t`.
*/
#ifndef BENCH_ALLOC_API_H
#define BENCH_ALLOC_API_H

#include <stddef.h>

typedef struct {
  const char* name;
  /* Version or commit of the allocator, shown in the results. */
  const char* version;
  /* 1 if alloc() honours `align`; 0 if the allocator has no aligned allocation
  ** and the request is served with its natural alignment (as rlsf's own
  ** benchmark does for umm_malloc). */
  int honors_align;
  /* Bytes the allocator's control structure takes out of the arena, or 0 if
  ** not applicable. */
  size_t (*overhead)(void);
  /* Takes over `arena` (len bytes); returns the allocator state or NULL. */
  void* (*init)(void* arena, size_t len);
  void* (*alloc)(void* state, size_t size, size_t align);
  void (*free)(void* state, void* ptr, size_t size, size_t align);
} bench_alloc_t;

#endif
