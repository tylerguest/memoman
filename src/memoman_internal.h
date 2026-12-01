/* SPDX-License-Identifier: MIT */
/*
** memoman internals: block layout, flags, mapping constants and the control
** structure. Shared by src/memoman.c and the white-box tests, so there is one
** definition of the layout. Not part of the public API; don't install it.
*/
#ifndef MEMOMAN_INTERNAL_H
#define MEMOMAN_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "memoman.h"

/* Internal control structure type. The public API uses opaque `tlsf_t` handles. */
typedef struct mm_allocator_t mm_allocator_t;

/* C99-compatible compile-time assertions. */
#define MM_STATIC_ASSERT(cond, name) typedef char mm_static_assert_##name[(cond) ? 1 : -1]

/*
** Block Layout (TLSF 3.1 semantics)
**
** A block pointer addresses the size word of the current block. The previous
** block pointer (prev_phys) is stored immediately before the size word, inside
** the previous block's payload.
**
** Used block:
**   [prev_phys (footer of previous)] [ size|flags ] [ user payload ... ]
**
** Free block:
**   [prev_phys] [ size|flags ] [ next_free ] [ prev_free ] [ payload slack ]
*/

typedef struct tlsf_block_t {
  size_t size; /* LSBs used for flags (TLSF_BLOCK_FREE, TLSF_PREV_FREE) */
  struct tlsf_block_t* next_free;
  struct tlsf_block_t* prev_free;
} tlsf_block_t;

/*
** Pool tracking.
**
** For TLSF-style tooling (`mm_walk_pool`, `mm_validate_pool`, `mm_remove_pool`) we must be able to operate on a
** specific pool without walking across pools.
*/
#define MM_MAX_POOLS 32

typedef struct mm_pool_desc_t {
  char* start;
  char* end;
  size_t bytes;
  int active;
  struct mm_pool_desc_t* next_global;
  struct mm_pool_desc_t* prev_global;
} mm_pool_desc_t;

/* The block header exposed to used blocks is a single size word. */
#define BLOCK_HEADER_OVERHEAD sizeof(size_t)
#define BLOCK_START_OFFSET BLOCK_HEADER_OVERHEAD

/* Flags stored in the size word. */
#define TLSF_BLOCK_FREE   (size_t)1
#define TLSF_PREV_FREE    (size_t)2
#define TLSF_SIZE_MASK    (~(TLSF_BLOCK_FREE | TLSF_PREV_FREE))

/* Default alignment (TLSF uses ALIGN_SIZE; we key off size_t). */
#define ALIGNMENT         sizeof(size_t)

/* Derived minimum payload required for a free block (TLSF 3.1 semantics):
** - `next_free`/`prev_free` stored at payload start (2 pointers).
** - Next block's `prev_phys` stored at payload end (1 pointer).
*/
#define MM_FREELIST_LINKS_BYTES (2 * sizeof(void*))
#define MM_PREV_PHYS_FOOTER_BYTES (sizeof(void*))
#define MM_MIN_FREE_PAYLOAD_BYTES (MM_FREELIST_LINKS_BYTES + MM_PREV_PHYS_FOOTER_BYTES)
#define TLSF_MIN_BLOCK_SIZE ((MM_MIN_FREE_PAYLOAD_BYTES + (ALIGNMENT - 1)) & ~(ALIGNMENT - 1))

/* TLSF-style mapping configuration (defaults match TLSF 3.1). */
#define SL_INDEX_COUNT_LOG2 5
#define SL_INDEX_COUNT (1 << SL_INDEX_COUNT_LOG2)
#if UINTPTR_MAX > 0xffffffffu
#define FL_INDEX_MAX 32
#else
#define FL_INDEX_MAX 30
#endif
#define MM_ALIGN_SHIFT \
  ((ALIGNMENT == 1) ? 0 : (ALIGNMENT == 2) ? 1 : (ALIGNMENT == 4) ? 2 : \
   (ALIGNMENT == 8) ? 3 : (ALIGNMENT == 16) ? 4 : (ALIGNMENT == 32) ? 5 : -1)
#define FL_INDEX_SHIFT (SL_INDEX_COUNT_LOG2 + MM_ALIGN_SHIFT)
#define FL_INDEX_COUNT (FL_INDEX_MAX - FL_INDEX_SHIFT + 1)
/* Aliases for compatibility with TLSF naming. */
#define TLSF_SLI          SL_INDEX_COUNT_LOG2
#define TLSF_SLI_COUNT    SL_INDEX_COUNT
#define TLSF_FLI_OFFSET   FL_INDEX_SHIFT
#define TLSF_FLI_MAX      FL_INDEX_COUNT

struct mm_allocator_t {
  tlsf_block_t block_null;
  unsigned int fl_bitmap;
  unsigned int sl_bitmap[FL_INDEX_COUNT];
  tlsf_block_t* blocks[FL_INDEX_COUNT][SL_INDEX_COUNT];
  size_t total_pool_size;
  mm_pool_desc_t pools[MM_MAX_POOLS];
};

/* Test hooks exposed by the implementation. */
void mm_get_mapping_indices(size_t size, int* fl, int* sl);
void mm_get_mapping_search_indices(size_t size, int* fl, int* sl);

#endif /* MEMOMAN_INTERNAL_H */
