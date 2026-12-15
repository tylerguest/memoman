/* SPDX-License-Identifier: MIT */
#ifndef INCLUDED_memoman
#define INCLUDED_memoman

/*
 * MemoMan is a TLSF allocator over memory supplied by the caller. It makes no
 * operating-system calls and uses no global state. Allocator instances are not
 * thread-safe; separate instances may be used by separate threads.
 *
 * The control buffer and pool memory must be aligned to sizeof(size_t). The
 * layout can be configured with the macros documented in memoman.c.
 * mm_malloc(), mm_memalign(), mm_free(), and in-place mm_realloc() take O(1)
 * time. A moving realloc also copies the preserved payload. Pool management and
 * mm_reset() take O(number of pools).
 */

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

/* Initializes a control structure in mm_size() bytes at mem. Returns NULL if
 * mem is NULL or misaligned. */
mm_t mm_create(void *mem);

/*
 * Places the control structure at mem and uses the remaining bytes as the
 * first pool. On failure, the supplied buffer is left untouched.
 */
mm_t mm_create_with_pool(void *mem, size_t bytes);

/* Does nothing; all memory remains owned by the caller. */
void mm_destroy(mm_t mm);

/* Releases every allocation while retaining all pools. Existing pointers
 * become invalid. Runs in O(number of pools). */
void mm_reset(mm_t mm);

/* Pool management */

/*
 * Adds a caller-owned memory region as a pool. The end is rounded down to
 * mm_align_size(). Returns NULL if the region is misaligned, too small, too
 * large, or overlaps the control structure or another registered pool.
 */
mm_pool_t mm_add_pool(mm_t mm, void *mem, size_t bytes);

/* Removes an empty pool. Returns 1 on success, or 0 if it has live allocations
 * or does not belong to mm. A removed pool handle is invalid. */
int mm_remove_pool(mm_t mm, mm_pool_t pool);

/* Returns the first registered pool, or NULL when mm has no pools. */
mm_pool_t mm_get_pool(mm_t mm);

/* Returns the pool containing ptr, or NULL if no pool contains it. */
mm_pool_t mm_get_pool_for_ptr(mm_t mm, const void *ptr);

/* Allocation */

/*
 * Allocates bytes of naturally aligned storage. Returns NULL for a zero-byte
 * request, a request larger than mm_block_size_max(), or when no free block
 * fits. A request may fail if a fitting block is deeper in its size-class list.
 */
void *mm_malloc(mm_t mm, size_t bytes);

/*
 * Allocates bytes aligned to align. align must be a nonzero power of two below
 * the configured block-size limit. Returns NULL for zero bytes, invalid
 * alignment, or when no free block fits. Alignments above mm_align_size() use
 * padding inside the block.
 */
void *mm_memalign(mm_t mm, size_t align, size_t bytes);

/*
 * Reallocates ptr to size bytes. ptr must be NULL or a live allocation returned
 * by mm. A NULL ptr behaves like mm_malloc(); a zero size frees ptr and returns
 * NULL. If realloc moves the allocation, the new pointer has mm_align_size()
 * alignment; extra alignment from mm_memalign() is not preserved. On allocation
 * failure, ptr and its contents are unchanged.
 */
void *mm_realloc(mm_t mm, void *ptr, size_t size);

/* ptr must be NULL or a live allocation returned by mm. Other pointers and
 * double frees have undefined behavior. */
void mm_free(mm_t mm, void *ptr);

/* Returns the usable payload capacity of a live allocation. NULL returns 0;
 * any other invalid pointer has undefined behavior. */
size_t mm_block_size(void *ptr);

/* Layout and capacity */

size_t mm_size(void);            /* Size of the allocator control structure. */
size_t mm_align_size(void);      /* Alignment of every mm_malloc() result. */
size_t mm_block_size_min(void);  /* Smallest usable block payload. */
size_t mm_block_size_max(void);  /* Largest request that can succeed. */
size_t mm_pool_overhead(void);   /* Overhead for an aligned pool. */
size_t mm_alloc_overhead(void);  /* Header overhead per allocation. */

/* Diagnostics */

/* The validators return 1 when consistent. The check functions return 0 when
 * consistent, matching the convention of returning zero on success. */
int mm_validate(mm_t mm);
int mm_validate_pool(mm_pool_t pool);
int mm_check(mm_t mm);
int mm_check_pool(mm_pool_t pool);

/*
 * Walker size is the block's payload span, not the original requested size.
 * For over-aligned allocations, it can include leading alignment padding.
 * used is nonzero for allocated blocks and zero for free blocks.
 */
typedef void (*mm_walker)(void *ptr, size_t size, int used, void *user);
void mm_walk_pool(mm_pool_t pool, mm_walker walker, void *user);

#if defined(__cplusplus)
}
#endif

#endif
