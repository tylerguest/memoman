/* SPDX-License-Identifier: MIT */
#ifndef INCLUDED_memoman
#define INCLUDED_memoman

/*
** memoman: a TLSF allocator (TLSF 3.1 semantics) over memory the caller provides.
**
** - All state lives in the caller's memory: the control structure (mm_size() bytes) and one or more pools,
**   each starting with a small header that links it into its allocator's list. memoman never calls the OS and
**   has no global state, so separate instances can be used from separate threads. One instance is not
**   thread-safe: lock around it if it is shared.
** - Memory passed in (control structure, pools) must start at a multiple of sizeof(size_t); other addresses
**   are rejected. A pool may have any size: its end is rounded down to a multiple of mm_align_size().
** - Layout options (alignment, size classes, largest block) are compile-time macros; see src/memoman.c.
**
** Complexity: mm_malloc, mm_memalign, mm_free and an in-place mm_realloc are O(1); a moving mm_realloc adds
** an O(size) copy. mm_add_pool, mm_remove_pool, mm_get_pool_for_ptr and mm_reset are O(pools). The
** diagnostics (mm_validate, mm_validate_pool, mm_walk_pool) are O(blocks).
*/

#include <stddef.h>

#define MEMOMAN_VERSION_MAJOR 0
#define MEMOMAN_VERSION_MINOR 1
#define MEMOMAN_VERSION_PATCH 0
#define MEMOMAN_VERSION "0.1.0"

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct mm_allocator* mm_t; /* an allocator */
typedef struct mm_pool* mm_pool_t; /* one of its pools */

/*
** Creating an allocator. `mem` holds the control structure (mm_size() bytes). mm_create adds no pool;
** mm_create_with_pool uses the rest of `bytes` as the first pool. NULL if `mem` is NULL or misaligned, or
** the pool is rejected (see mm_add_pool). Creating over a live allocator forgets it.
** mm_destroy does nothing: the caller owns all memory and may reuse it at any time.
*/
mm_t mm_create(void* mem);
mm_t mm_create_with_pool(void* mem, size_t bytes);
void mm_destroy(mm_t mm);

/*
** Pools.
** mm_add_pool returns NULL if `mem` is misaligned, the pool is smaller than
**   mm_pool_overhead() + mm_block_size_min(), its block would exceed mm_block_size_max(), or it overlaps one
**   of this allocator's pools.
** mm_remove_pool returns 1 if the pool was removed, 0 if it has live allocations or isn't one of this
**   allocator's pools.
** mm_get_pool returns the first pool added, mm_get_pool_for_ptr the pool containing `ptr`; NULL if none.
*/
mm_pool_t mm_add_pool(mm_t mm, void* mem, size_t bytes);
int mm_remove_pool(mm_t mm, mm_pool_t pool);
mm_pool_t mm_get_pool(mm_t mm);
mm_pool_t mm_get_pool_for_ptr(mm_t mm, const void* ptr);

/*
** Allocation. mm_malloc, mm_memalign and mm_realloc return NULL for size 0, for sizes above
** mm_block_size_max(), and when no free block is large enough. Free blocks are found by size class (good
** fit), then by checking the first block of the request's own class; so a request can still fail while a
** block of its size is free further down a list.
** mm_malloc's result is aligned to mm_align_size() (2 * sizeof(size_t) by default: 16 B on 64-bit).
** mm_memalign returns NULL unless `align` is a power of two. Above mm_align_size() it pads inside the block,
**   so it needs a free block up to `align` - mm_align_size() bytes larger than `bytes`.
** mm_realloc(mm, NULL, n) is mm_malloc(mm, n); mm_realloc(mm, p, 0) frees p and returns NULL. It resizes in
**   place when it can. When it has to move, the result is aligned to mm_align_size() only, even if p came
**   from mm_memalign. On failure p is left untouched.
** mm_free(mm, NULL) does nothing.
** Pointers passed to mm_free and mm_realloc must be live allocations of the same allocator. Anything else
** (interior or stale pointers, double frees) is undefined behaviour; the diagnostics below don't catch it.
*/
void* mm_malloc(mm_t mm, size_t bytes);
void* mm_memalign(mm_t mm, size_t align, size_t bytes);
void* mm_realloc(mm_t mm, void* ptr, size_t size);
void mm_free(mm_t mm, void* ptr);

/* Drops every allocation at once: each pool becomes one free block again. */
void mm_reset(mm_t mm);

/* The usable size of an allocation: at least what was requested. */
size_t mm_block_size(void* ptr);

/* Sizes and limits. */
size_t mm_size(void);           /* bytes of the control structure */
size_t mm_align_size(void);     /* alignment of every result */
size_t mm_block_size_min(void); /* smallest block */
size_t mm_block_size_max(void); /* largest request that can succeed */
size_t mm_pool_overhead(void);  /* bytes a pool spends on itself, when it starts mm_align_size()-aligned */
size_t mm_alloc_overhead(void); /* bytes an allocation spends on itself */

/*
** Diagnostics. mm_validate checks a whole allocator (every pool and the free lists), mm_validate_pool one
** pool; both return 1 if consistent, 0 if not. mm_check / mm_check_pool return the reverse (0 if consistent),
** like TLSF's tlsf_check. mm_walk_pool calls `walker` for every block of the pool.
*/
typedef void (*mm_walker)(void* ptr, size_t size, int used, void* user);
int mm_validate(mm_t mm);
int mm_validate_pool(mm_pool_t pool);
int mm_check(mm_t mm);
int mm_check_pool(mm_pool_t pool);
void mm_walk_pool(mm_pool_t pool, mm_walker walker, void* user);

#if defined(__cplusplus)
};
#endif

#endif
