/* SPDX-License-Identifier: MIT */
#ifndef INCLUDED_memoman
#define INCLUDED_memoman

// memoman: a TLSF allocator over memory you provide. no OS calls and no global state.
// an allocator is not thread-safe, separate allocators can be used from separate threads.
// memory passed in must be sizeof(size_t) aligned. layout options are macros at the top of memoman.c
// malloc, memalign, free and in-place realloc are O(1). pool functions and mm_reset are O(pools)

#include <stddef.h>

#define MEMOMAN_VERSION_MAJOR 0
#define MEMOMAN_VERSION_MINOR 1
#define MEMOMAN_VERSION_PATCH 0
#define MEMOMAN_VERSION "0.1.0"

#if defined(__cplusplus)
extern "C" {
#endif

typedef struct mm_allocator* mm_t;
typedef struct mm_pool* mm_pool_t;

// *** allocators ***

// mem holds the control structure (mm_size() bytes). NULL if mem is NULL or misaligned
mm_t mm_create(void* mem);
// The rest of bytes after the control structure becomes the first pool.
// On failure, the supplied buffer is left untouched.
mm_t mm_create_with_pool(void* mem, size_t bytes);
// does nothing, all memory is the caller's
void mm_destroy(mm_t mm);

// *** pools ***

// the end is rounded down to mm_align_size(). NULL if misaligned, too small, too large,
// or overlapping the control buffer or a registered pool
mm_pool_t mm_add_pool(mm_t mm, void* mem, size_t bytes);
// 1 if removed, 0 if the pool has live allocations or isn't one of mm's pools.
// A removed pool handle is invalid; its memory may be reused by the caller.
int mm_remove_pool(mm_t mm, mm_pool_t pool);
mm_pool_t mm_get_pool(mm_t mm);
mm_pool_t mm_get_pool_for_ptr(mm_t mm, const void* ptr);

// *** allocation ***

// NULL for 0 bytes, more than mm_block_size_max() bytes, or no free block that fits.
// NOTE: a request can fail while a block that fits sits deeper in its size class's list
void* mm_malloc(mm_t mm, size_t bytes);
// align must be a power of two and less than the configured block-size limit.
// Zero bytes, invalid alignments, or no fitting block return NULL. Alignments
// above mm_align_size() pad inside the block.
void* mm_memalign(mm_t mm, size_t align, size_t bytes);
// realloc(NULL, n) is malloc; realloc(p, 0) frees p and returns NULL.
// A moved result has mm_align_size() alignment; extra mm_memalign alignment is
// not preserved. On allocation failure, p and its contents remain unchanged.
void* mm_realloc(mm_t mm, void* ptr, size_t size);
// ptr must be a live allocation of mm, or NULL. anything else is undefined behavior
void mm_free(mm_t mm, void* ptr);
// Frees every allocation at once while retaining pools. All previous pointers
// to allocations become invalid.
void mm_reset(mm_t mm);
// Usable payload capacity in bytes (at least the requested size). ptr must be
// a live allocation returned by this allocator; NULL returns 0. Other pointers
// have undefined behavior.
size_t mm_block_size(void* ptr);

// *** sizes ***

size_t mm_size(void);           // control structure
size_t mm_align_size(void);     // alignment of every result
size_t mm_block_size_min(void);
size_t mm_block_size_max(void); // largest request that can succeed
size_t mm_pool_overhead(void);  // per pool, when it starts mm_align_size() aligned
size_t mm_alloc_overhead(void); // per allocation

// *** diagnostics ***

// mm_validate and mm_validate_pool return 1 if consistent. mm_check and mm_check_pool return 0 if consistent
// Walker size is the block's payload span, not the original requested size.
// For over-aligned allocations it can include leading alignment padding. used
// is nonzero for an allocated block and zero for a free block.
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
