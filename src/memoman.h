/* SPDX-License-Identifier: MIT */
#ifndef INCLUDED_memoman
#define INCLUDED_memoman

/* Caller-owned TLSF heap; no OS calls/global state; not thread-safe. */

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

/* Allocator */
mm_t mm_create(void *mem);                         /* Needs mm_size() bytes, sizeof(size_t)-aligned. */
mm_t mm_create_with_pool(void *mem, size_t bytes); /* Failure leaves mem untouched. */
void mm_destroy(mm_t mm);                          /* No-op. */
void mm_reset(mm_t mm);                            /* Frees all allocations; keeps pools. */

/* Pools */
mm_pool_t mm_add_pool(mm_t mm, void *mem, size_t bytes);
int mm_remove_pool(mm_t mm, mm_pool_t pool); /* 1 if empty pool removed. */
mm_pool_t mm_get_pool(mm_t mm);
mm_pool_t mm_get_pool_for_ptr(mm_t mm, const void *ptr);

/* Allocation */
void *mm_malloc(mm_t mm, size_t bytes);
void *mm_memalign(mm_t mm, size_t align, size_t bytes);
void *mm_realloc(mm_t mm, void *ptr, size_t size); /* NULL allocates; 0 frees; failure preserves ptr. */
void mm_free(mm_t mm, void *ptr);
size_t mm_block_size(void *ptr);

/* Layout */
size_t mm_size(void);
size_t mm_align_size(void);
size_t mm_block_size_min(void);
size_t mm_block_size_max(void);
size_t mm_pool_overhead(void);
size_t mm_alloc_overhead(void);

/* validate returns 1 on success; check returns 0. */
int mm_validate(mm_t mm);
int mm_validate_pool(mm_pool_t pool);
int mm_check(mm_t mm);
int mm_check_pool(mm_pool_t pool);

/* size is payload span; used is nonzero when allocated. */
typedef void (*mm_walker)(void *ptr, size_t size, int used, void *user);
void mm_walk_pool(mm_pool_t pool, mm_walker walker, void *user);

#if defined(__cplusplus)
}
#endif

#endif
