/* SPDX-License-Identifier: MIT */
#ifndef INCLUDED_memoman
#define INCLUDED_memoman

/* Caller-owned TLSF heap; no OS calls or global state. Instances are not thread-safe.
 * Control and pool memory must be sizeof(size_t)-aligned. See memoman.c for layout options.
 * malloc, memalign, free and in-place realloc are O(1); pool operations are O(pools). */

#include <stddef.h>

#define MEMOMAN_VERSION_MAJOR 0
#define MEMOMAN_VERSION_MINOR 1
#define MEMOMAN_VERSION_PATCH 0
#define MEMOMAN_VERSION "0.1.0"

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct mm_allocator *mm_t;
typedef struct mm_pool *mm_pool_t;

/* Allocator lifecycle */
mm_t mm_create(void *mem);                         /* mm_size() bytes; NULL if NULL or misaligned. */
mm_t mm_create_with_pool(void *mem, size_t bytes); /* Failure leaves mem untouched. */
void mm_destroy(mm_t mm);                          /* No-op; memory remains caller-owned. */
void mm_reset(mm_t mm);                            /* Invalidates allocations; keeps pools. */

/* Pools */
mm_pool_t mm_add_pool(mm_t mm, void *mem, size_t bytes); /* NULL if invalid/overlapping; end rounded down. */
int mm_remove_pool(mm_t mm, mm_pool_t pool);             /* 1 if empty pool removed, else 0. */
mm_pool_t mm_get_pool(mm_t mm);
mm_pool_t mm_get_pool_for_ptr(mm_t mm, const void *ptr);

/* Allocation */
void *mm_malloc(mm_t mm, size_t bytes); /* NULL for 0, oversized, or unavailable requests. */
void *mm_memalign(mm_t mm, size_t align, size_t bytes); /* Power-of-two below limit; extra padding is internal. */
void *mm_realloc(mm_t mm, void *ptr, size_t size); /* NULL alloc; 0 frees; failed growth preserves ptr. */
void mm_free(mm_t mm, void *ptr);       /* NULL or live allocation from mm; otherwise undefined. */
size_t mm_block_size(void *ptr);        /* Usable capacity; NULL returns 0. */

/* Layout */
size_t mm_size(void);
size_t mm_align_size(void);
size_t mm_block_size_min(void);
size_t mm_block_size_max(void);
size_t mm_pool_overhead(void);
size_t mm_alloc_overhead(void);

/* Diagnostics: validate returns 1 on success; check returns 0 on success. */
int mm_validate(mm_t mm);
int mm_validate_pool(mm_pool_t pool);
int mm_check(mm_t mm);
int mm_check_pool(mm_pool_t pool);

/* size is the block payload span (may include alignment padding); used is nonzero for allocated blocks. */
typedef void (*mm_walker)(void *ptr, size_t size, int used, void *user);
void mm_walk_pool(mm_pool_t pool, mm_walker walker, void *user);

#if defined(__cplusplus)
}
#endif

#endif
