/* SPDX-License-Identifier: MIT */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "memoman.h"

/*
** memoman
**
** Pool-based TLSF allocator targeting TLSF 3.1 semantics:
** - O(1) hot-path operations (bounded by FL/SL bitmaps).
** - No OS allocation APIs in core (caller provides memory pools).
** - Free-list pointers live in the user payload when a block is free.
**
** The tests compile this file into their own translation unit (tests/test_framework.h), so they see these
** definitions directly and there is one copy of the layout.
*/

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
** Pools. Each pool starts with this header, which links it into its allocator's list, so the allocator can
** enumerate its pools with no global state and no cap. The pool handle (`mm_pool_t`) points at the header.
**
**   [ next | end ] [ first block ... ] [ epilogue: size 0, used ]
*/
struct mm_pool {
  mm_pool_t next;
  char* end; /* one past the pool's last byte */
};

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

/* What a pool spends on itself: its header, the first block's size word and the epilogue. */
#define POOL_OVERHEAD (sizeof(struct mm_pool) + 2 * BLOCK_HEADER_OVERHEAD)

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

struct mm_allocator {
  tlsf_block_t block_null;
  unsigned int fl_bitmap;
  unsigned int sl_bitmap[FL_INDEX_COUNT];
  tlsf_block_t* blocks[FL_INDEX_COUNT][SL_INDEX_COUNT];
  size_t total_pool_size;
  mm_pool_t pools; /* in the order they were added */
};

static inline tlsf_block_t* pool_first_block(mm_pool_t pool) {
  return (tlsf_block_t*)((char*)pool + sizeof(struct mm_pool));
}

static inline tlsf_block_t* pool_epilogue(mm_pool_t pool) {
  return (tlsf_block_t*)(pool->end - BLOCK_HEADER_OVERHEAD);
}

static const size_t SMALL_BLOCK_SIZE = (size_t)1 << FL_INDEX_SHIFT;
static const size_t BLOCK_SIZE_MAX = (size_t)1 << FL_INDEX_MAX;

/* Compile-time invariants. */
MM_STATIC_ASSERT((ALIGNMENT & (ALIGNMENT - 1)) == 0, alignment_power_of_two);
MM_STATIC_ASSERT(ALIGNMENT >= sizeof(void*), alignment_ge_pointer);
MM_STATIC_ASSERT(MM_ALIGN_SHIFT >= 0, alignment_shift_supported);
MM_STATIC_ASSERT(BLOCK_HEADER_OVERHEAD == sizeof(size_t), header_overhead_is_size);
MM_STATIC_ASSERT(BLOCK_START_OFFSET == BLOCK_HEADER_OVERHEAD, payload_starts_after_size);
MM_STATIC_ASSERT(offsetof(tlsf_block_t, next_free) == BLOCK_START_OFFSET, freelist_links_in_payload);
MM_STATIC_ASSERT(offsetof(tlsf_block_t, prev_free) == (BLOCK_START_OFFSET + sizeof(void*)), freelist_prev_in_payload);
MM_STATIC_ASSERT((TLSF_MIN_BLOCK_SIZE % ALIGNMENT) == 0, min_block_aligned);
MM_STATIC_ASSERT(TLSF_MIN_BLOCK_SIZE >= (2 * sizeof(void*)), min_block_has_freelist_links);
MM_STATIC_ASSERT(TLSF_MIN_BLOCK_SIZE >= (3 * sizeof(void*)), min_block_has_prev_footer);
MM_STATIC_ASSERT(SL_INDEX_COUNT <= (sizeof(unsigned int) * 8), sl_bitmap_fits_uint);
MM_STATIC_ASSERT(FL_INDEX_COUNT <= (sizeof(unsigned int) * 8), fl_bitmap_fits_uint);
MM_STATIC_ASSERT((sizeof(struct mm_pool) % ALIGNMENT) == 0, pool_header_keeps_alignment);

static inline size_t align_size(size_t size) {
  return (size + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
}

/*
** Bit operations (ffs/fls).
**
** Note: our bitmaps are `unsigned int`, mirroring TLSF 3.1.
*/
static inline int fls_u32(unsigned int word) {
  if (!word) return -1;
  return 31 - __builtin_clz(word);
}

static inline int ffs_u32(unsigned int word) {
  if (!word) return -1;
  return __builtin_ctz(word);
}

static inline int fls_sizet(size_t word) {
  if (!word) return -1;
#if SIZE_MAX > 0xffffffffu
  return 63 - __builtin_clzll((unsigned long long)word);
#else
  return fls_u32((unsigned int)word);
#endif
}

static inline size_t block_size(tlsf_block_t* block) {
  return block->size & TLSF_SIZE_MASK;
}

static inline int block_is_free(tlsf_block_t* block) {
  return (block->size & TLSF_BLOCK_FREE) != 0;
}

static inline int block_is_prev_free(tlsf_block_t* block) {
  return (block->size & TLSF_PREV_FREE) != 0;
}

static inline void block_set_size(tlsf_block_t* block, size_t size) {
  size_t flags = block->size & ~TLSF_SIZE_MASK;
  block->size = size | flags;
}

static inline void block_set_free(tlsf_block_t* block) {
  block->size |= TLSF_BLOCK_FREE;
}

static inline void block_set_used(tlsf_block_t* block) {
  block->size &= ~TLSF_BLOCK_FREE;
}

static inline void block_set_prev_free(tlsf_block_t* block) {
  block->size |= TLSF_PREV_FREE;
}

static inline void block_set_prev_used(tlsf_block_t* block) {
  block->size &= ~TLSF_PREV_FREE;
}

static inline tlsf_block_t* block_prev(tlsf_block_t* block) {
  return *((tlsf_block_t**)((char*)block - sizeof(tlsf_block_t*)));
}

static inline void block_set_prev(tlsf_block_t* block, tlsf_block_t* prev) {
  *((tlsf_block_t**)((char*)block - sizeof(tlsf_block_t*))) = prev;
}

/*
** Mapping functions (size -> (fl, sl)).
**
** `mapping_insert` maps a block size to its exact bucket.
** `mapping_search` rounds up to the next size class then maps.
*/
static inline void mapping_insert(size_t size, int* fli, int* sli) {
  int fl, sl;
  if (size < SMALL_BLOCK_SIZE) {
    fl = 0;
    sl = (int)size / (int)(SMALL_BLOCK_SIZE / SL_INDEX_COUNT);
  } else {
    fl = fls_sizet(size);
    sl = (int)(size >> (fl - SL_INDEX_COUNT_LOG2)) ^ (1 << SL_INDEX_COUNT_LOG2);
    fl -= (FL_INDEX_SHIFT - 1);
  }
  *fli = fl;
  *sli = sl;
}

static inline void mapping_search(size_t size, int* fli, int* sli) {
  if (size >= SMALL_BLOCK_SIZE) {
    const int fl = fls_sizet(size);
    const size_t round = ((size_t)1 << (fl - SL_INDEX_COUNT_LOG2)) - 1;
    if (size <= SIZE_MAX - round) size += round;
  }
  mapping_insert(size, fli, sli);
}

static inline tlsf_block_t* search_suitable_block(mm_t ctrl, size_t size, int* fli, int* sli) {
  mapping_search(size, fli, sli);

  int fl = *fli;
  int sl = *sli;

  /* Rounding in mapping_search can push a request into a bucket above the
     largest supported size class; such a request can never be satisfied. */
  if (fl >= FL_INDEX_COUNT) return NULL;

  unsigned int sl_map = ctrl->sl_bitmap[fl] & (~0U << sl);
  if (!sl_map) {
    const unsigned int fl_map = ctrl->fl_bitmap & (~0U << (fl + 1));
    if (!fl_map) return NULL;
    fl = ffs_u32(fl_map);
    *fli = fl;
    sl_map = ctrl->sl_bitmap[fl];
  }

  sl = ffs_u32(sl_map);
  *sli = sl;
  return ctrl->blocks[fl][sl];
}

/*
** Free list operations.
*/
static void remove_free_block_direct(mm_t ctrl, tlsf_block_t* block, int fl, int sl) {
  tlsf_block_t* prev = block->prev_free;
  tlsf_block_t* next = block->next_free;

  next->prev_free = prev;
  prev->next_free = next;

  if (ctrl->blocks[fl][sl] == block) {
    ctrl->blocks[fl][sl] = next;

    /* If the list is now empty, update the bitmaps. */
    if (next == &ctrl->block_null) {
      ctrl->sl_bitmap[fl] &= ~(1U << sl);
      if (ctrl->sl_bitmap[fl] == 0) {
        ctrl->fl_bitmap &= ~(1U << fl);
      }
    }
  }
}

static void remove_free_block(mm_t ctrl, tlsf_block_t* block) {
  int fl, sl;
  mapping_insert(block_size(block), &fl, &sl);
  remove_free_block_direct(ctrl, block, fl, sl);
}

static void insert_free_block(mm_t ctrl, tlsf_block_t* block) {
  int fl, sl;
  mapping_insert(block_size(block), &fl, &sl);

  tlsf_block_t* sentinel = &ctrl->block_null;
  tlsf_block_t* head = ctrl->blocks[fl][sl];

  block->next_free = head;
  block->prev_free = sentinel;
  head->prev_free = block;

  ctrl->blocks[fl][sl] = block;

  /* Update bitmaps. */
  ctrl->sl_bitmap[fl] |= (1U << sl);
  ctrl->fl_bitmap |= (1U << fl);
}

static inline void* block_to_user(tlsf_block_t* block) {
  return (void*)((char*)block + BLOCK_START_OFFSET);
}

static inline tlsf_block_t* user_to_block(void* ptr) {
  return (tlsf_block_t*)((char*)ptr - BLOCK_START_OFFSET);
}



static inline tlsf_block_t* block_next(tlsf_block_t* block) {
  return (tlsf_block_t*)((char*)block + BLOCK_HEADER_OVERHEAD + block_size(block));
}

static inline tlsf_block_t* block_link_next(tlsf_block_t* block) {
  tlsf_block_t* next = block_next(block);
  block_set_prev(next, block);
  return next;
}

static inline tlsf_block_t* block_absorb(tlsf_block_t* block, tlsf_block_t* next) {
  size_t combined = block_size(block) + BLOCK_HEADER_OVERHEAD + block_size(next);
  block_set_size(block, combined);
  block_link_next(block);
  return block;
}

static void control_construct(mm_t ctrl) {
  ctrl->block_null.next_free = &ctrl->block_null;
  ctrl->block_null.prev_free = &ctrl->block_null;

  ctrl->fl_bitmap = 0;
  memset(ctrl->sl_bitmap, 0, sizeof(ctrl->sl_bitmap));
  for (int fl = 0; fl < FL_INDEX_COUNT; fl++) {
    for (int sl = 0; sl < SL_INDEX_COUNT; sl++) {
      ctrl->blocks[fl][sl] = &ctrl->block_null;
    }
  }
}

static inline void block_mark_as_free(tlsf_block_t* block) {
  tlsf_block_t* next = block_link_next(block);
  block_set_prev_free(next);
  block_set_free(block);
}

static inline void block_mark_as_used(tlsf_block_t* block) {
  tlsf_block_t* next = block_next(block);
  block_set_prev_used(next);
  block_set_used(block);
}

static inline int block_can_split(tlsf_block_t* block, size_t size) {
  return block_size(block) >= size + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE;
}

static inline tlsf_block_t* split_block(tlsf_block_t* block, size_t size) {
  if (!block_can_split(block, size)) return NULL;

  size_t block_total_size = block_size(block);
  size_t remainder_size = block_total_size - size - BLOCK_HEADER_OVERHEAD;
  block_set_size(block, size);

  tlsf_block_t* remainder = (tlsf_block_t*)((char*)block + BLOCK_HEADER_OVERHEAD + size);
  block_set_size(remainder, remainder_size);
  block_set_free(remainder);
  block_set_prev_used(remainder); /* Block before remainder is now used. */

  tlsf_block_t* next = block_link_next(remainder);
  block_set_prev_free(next); /* Block before next is now free (remainder). */
  return remainder;
}

static inline tlsf_block_t* block_merge_prev(mm_t ctrl, tlsf_block_t* block) {
  if (block_is_prev_free(block)) {
    tlsf_block_t* prev = block_prev(block);
    remove_free_block(ctrl, prev);
    block = block_absorb(prev, block);
  }
  return block;
}

static inline tlsf_block_t* block_merge_next(mm_t ctrl, tlsf_block_t* block) {
  tlsf_block_t* next = block_next(block);
  if (block_is_free(next)) {
    remove_free_block(ctrl, next);
    block = block_absorb(block, next);
  }
  return block;
}

static void block_trim_free(mm_t ctrl, tlsf_block_t* block, size_t size) {
  if (block_can_split(block, size)) {
    tlsf_block_t* remainder = split_block(block, size);
    insert_free_block(ctrl, remainder);
  }
}

static void block_trim_used(mm_t ctrl, tlsf_block_t* block, size_t size) {
  if (block_can_split(block, size)) {
    tlsf_block_t* remainder = split_block(block, size);
    remainder = block_merge_next(ctrl, remainder);
    insert_free_block(ctrl, remainder);
  }
}

static tlsf_block_t* block_locate_free(mm_t ctrl, size_t size) {
  int fl, sl;
  tlsf_block_t* block = search_suitable_block(ctrl, size, &fl, &sl);
  if (block) {
    remove_free_block_direct(ctrl, block, fl, sl);
  }
  return block;
}

static void* block_prepare_used(mm_t ctrl, tlsf_block_t* block, size_t size) {
  if (block) {
    block_trim_free(ctrl, block, size);
    block_mark_as_used(block);
    return block_to_user(block);
  }
  return NULL;
}

/* Makes the whole pool one free block, followed by the epilogue (size 0, used). */
static void pool_init_blocks(mm_t ctrl, mm_pool_t pool) {
  tlsf_block_t* block = pool_first_block(pool);
  tlsf_block_t* epilogue = pool_epilogue(pool);
  /* The first block's prev-phys slot is the header's last word; it is never read, as the block is prev-used. */
  block->size = (size_t)((char*)epilogue - (char*)block - BLOCK_HEADER_OVERHEAD) | TLSF_BLOCK_FREE;
  epilogue->size = TLSF_PREV_FREE;
  block_set_prev(epilogue, block);
  insert_free_block(ctrl, block);
}

/* mm_validate compares the free blocks found by walking the pools with those in the free lists: same count
** and same sum of these mixed addresses (an order-independent hash of the set). */
static inline uintptr_t addr_mix(const void* p) {
  uintptr_t x = (uintptr_t)p * (uintptr_t)0x9E3779B97F4A7C15ull;
  return x ^ (x >> 16);
}

/*
** Validation: O(blocks) time and O(1) stack. Diagnostic only; never on the hot path.
*/
int mm_validate(mm_t ctrl) {
  if (!ctrl) return 0;

  /* 1. Pools, physically. Their bytes can't exceed the total, so a cycle in the list fails too. */
  size_t pool_bytes = 0, phys_blocks = 0;
  uintptr_t phys_hash = 0;
  for (mm_pool_t pool = ctrl->pools; pool; pool = pool->next) {
    if (!mm_validate_pool(pool)) return 0;
    pool_bytes += (size_t)(pool->end - (char*)pool);
    if (pool_bytes > ctrl->total_pool_size) return 0;
    for (tlsf_block_t* b = pool_first_block(pool); b != pool_epilogue(pool); b = block_next(b)) {
      if (!block_is_free(b)) continue;
      phys_blocks++;
      phys_hash += addr_mix(b);
    }
  }
  if (pool_bytes != ctrl->total_pool_size) return 0;

  /* 2. Bitmaps: no bits past the tables, and a first-level bit exactly where a second-level map is nonzero. */
  if (ctrl->fl_bitmap >> (FL_INDEX_COUNT - 1) >> 1) return 0;
  for (int fl = 0; fl < FL_INDEX_COUNT; fl++) {
    if (ctrl->sl_bitmap[fl] >> (SL_INDEX_COUNT - 1) >> 1) return 0;
    if (!ctrl->sl_bitmap[fl] != !(ctrl->fl_bitmap & (1u << fl))) return 0;
  }

  /* 3. Free lists: a bitmap bit exactly for each non-empty list, doubly linked, each node in its size class's
  ** bucket. Matching the physical free blocks (count and hash) makes every node one that step 1 checked. */
  const size_t max_list_nodes = ctrl->total_pool_size / TLSF_MIN_BLOCK_SIZE;
  const tlsf_block_t* sentinel = &ctrl->block_null;
  size_t list_blocks = 0;
  uintptr_t list_hash = 0;
  for (int fl = 0; fl < FL_INDEX_COUNT; fl++) {
    for (int sl = 0; sl < SL_INDEX_COUNT; sl++) {
      const int has_bit = (ctrl->sl_bitmap[fl] >> sl) & 1;
      if (has_bit != (ctrl->blocks[fl][sl] != sentinel)) return 0;
      const tlsf_block_t* list_prev = sentinel;
      for (tlsf_block_t* b = ctrl->blocks[fl][sl]; b != sentinel; list_prev = b, b = b->next_free) {
        if (!b || ++list_blocks > max_list_nodes || b->prev_free != list_prev) return 0;
        int mfl, msl;
        mapping_insert(block_size(b), &mfl, &msl);
        if (mfl != fl || msl != sl) return 0;
        list_hash += addr_mix(b);
      }
    }
  }
  return list_blocks == phys_blocks && list_hash == phys_hash;
}

int mm_validate_pool(mm_pool_t p) {
  if (!p || (uintptr_t)p % ALIGNMENT || (uintptr_t)p->end % ALIGNMENT) return 0;
  if ((uintptr_t)p->end < (uintptr_t)p + POOL_OVERHEAD + TLSF_MIN_BLOCK_SIZE) return 0;
  tlsf_block_t* epilogue = pool_epilogue(p);
  if (epilogue->size & ~TLSF_PREV_FREE) return 0; /* size 0 and used */

  /* Each block's PREV_FREE flag (and, if set, its prev-phys link) must match the block before it; the first
  ** block has none. With immediate coalescing, no two free blocks are adjacent. */
  tlsf_block_t* prev = NULL;
  for (tlsf_block_t* block = pool_first_block(p);; prev = block, block = block_next(block)) {
    const int prev_free = prev && block_is_free(prev);
    if (block_is_prev_free(block) != prev_free) return 0;
    if (prev_free && (block_prev(block) != prev || block_is_free(block))) return 0;
    if (block == epilogue) return 1;
    const size_t size = block_size(block);
    if (size % ALIGNMENT || size < TLSF_MIN_BLOCK_SIZE) return 0;
    if (size > (size_t)((char*)epilogue - (char*)block) - BLOCK_HEADER_OVERHEAD) return 0;
  }
}

int mm_check(mm_t ctrl) {
  return mm_validate(ctrl) ? 0 : 1;
}

int mm_check_pool(mm_pool_t pool) {
  return mm_validate_pool(pool) ? 0 : 1;
}

/*
** Public API.
*/
mm_t mm_create(void* mem) {
  if (!mem || (uintptr_t)mem % ALIGNMENT) return NULL;
  mm_t ctrl = (mm_t)mem;
  memset(ctrl, 0, sizeof(*ctrl));
  control_construct(ctrl);
  return ctrl;
}

mm_t mm_create_with_pool(void* mem, size_t bytes) {
  if (bytes < sizeof(struct mm_allocator)) return NULL;
  mm_t ctrl = mm_create(mem);
  if (!ctrl || !mm_add_pool(ctrl, (char*)mem + sizeof(struct mm_allocator), bytes - sizeof(struct mm_allocator))) return NULL;
  return ctrl;
}

void mm_destroy(mm_t ctrl) {
  /* Nothing to release: all state lives in the caller's memory. */
  (void)ctrl;
}

/*
** Extensions.
*/
void mm_reset(mm_t ctrl) {
  if (!ctrl) return;
  control_construct(ctrl);
  for (mm_pool_t pool = ctrl->pools; pool; pool = pool->next) pool_init_blocks(ctrl, pool);
}

mm_pool_t mm_get_pool(mm_t ctrl) {
  return ctrl ? ctrl->pools : NULL;
}

mm_pool_t mm_get_pool_for_ptr(mm_t ctrl, const void* ptr) {
  if (!ctrl || !ptr) return NULL;
  for (mm_pool_t pool = ctrl->pools; pool; pool = pool->next) {
    if ((uintptr_t)ptr > (uintptr_t)pool_first_block(pool) && (uintptr_t)ptr < (uintptr_t)pool->end) return pool;
  }
  return NULL;
}

mm_pool_t mm_add_pool(mm_t ctrl, void* mem, size_t bytes) {
  if (!ctrl || !mem) return NULL;
  if ((uintptr_t)mem % ALIGNMENT || bytes % ALIGNMENT) return NULL;
  if (bytes < POOL_OVERHEAD + TLSF_MIN_BLOCK_SIZE) return NULL;
  /* The main block must fit a size class: a larger one maps past the bucket tables. */
  if (bytes - POOL_OVERHEAD > BLOCK_SIZE_MAX - ALIGNMENT) return NULL;

  /* Refuse overlap with any pool of this allocator; append, so mm_get_pool returns the first pool. */
  const uintptr_t start = (uintptr_t)mem, end = start + bytes;
  mm_pool_t* link = &ctrl->pools;
  for (; *link; link = &(*link)->next) {
    if (start < (uintptr_t)(*link)->end && end > (uintptr_t)*link) return NULL;
  }
  mm_pool_t pool = mem;
  pool->next = NULL;
  pool->end = (char*)mem + bytes;
  *link = pool;
  pool_init_blocks(ctrl, pool);
  ctrl->total_pool_size += bytes;
  return pool;
}

int mm_remove_pool(mm_t ctrl, mm_pool_t pool) {
  if (!ctrl) return 0;
  mm_pool_t* link = &ctrl->pools;
  while (*link && *link != pool) link = &(*link)->next;
  if (!pool || !*link) return 0;
  /* Coalescing is immediate, so a pool without live allocations is exactly one free block. */
  tlsf_block_t* block = pool_first_block(pool);
  if (!block_is_free(block) || block_next(block) != pool_epilogue(pool)) return 0;
  remove_free_block(ctrl, block);
  *link = pool->next;
  ctrl->total_pool_size -= (size_t)(pool->end - (char*)pool);
  return 1;
}

void* mm_malloc(mm_t ctrl, size_t bytes) {
  if (!ctrl || bytes == 0) return NULL;

  if (bytes < TLSF_MIN_BLOCK_SIZE) bytes = TLSF_MIN_BLOCK_SIZE;
  /* Bounded before rounding, so align_size cannot overflow; rounding can still reach BLOCK_SIZE_MAX. */
  if (bytes >= BLOCK_SIZE_MAX) return NULL;
  bytes = align_size(bytes);
  if (bytes >= BLOCK_SIZE_MAX) return NULL;

  tlsf_block_t* block = block_locate_free(ctrl, bytes);
  return block_prepare_used(ctrl, block, bytes);
}

void mm_free(mm_t ctrl, void* ptr) {
  if (!ptr || !ctrl) return;

  tlsf_block_t* block = user_to_block(ptr);

  block_mark_as_free(block);
  block = block_merge_prev(ctrl, block);
  block = block_merge_next(ctrl, block);
  insert_free_block(ctrl, block);
}

void* mm_realloc(mm_t ctrl, void* ptr, size_t size) {

  if (!ptr) return mm_malloc(ctrl, size);
  if (size == 0) {
    mm_free(ctrl, ptr);
    return NULL;
  }
  if (!ctrl) return NULL;
  if ((uintptr_t)ptr % ALIGNMENT != 0) return NULL;

  tlsf_block_t* block = user_to_block(ptr);
  size_t current_size = block_size(block);

  /* Same bounds as mm_malloc; on failure the original block is left untouched. */
  if (size >= BLOCK_SIZE_MAX) return NULL;
  size_t adjusted_size = (size < TLSF_MIN_BLOCK_SIZE) ? TLSF_MIN_BLOCK_SIZE : size;
  adjusted_size = align_size(adjusted_size);
  if (adjusted_size >= BLOCK_SIZE_MAX) return NULL;

  tlsf_block_t* next = block_next(block);
  size_t combined = current_size + BLOCK_HEADER_OVERHEAD + block_size(next);

  /*
  ** Single decision: if the request needs more than the current block
  ** and we cannot satisfy it from the adjacent free next block, move.
  ** The pool epilogue (size 0, marked used) naturally forces the move branch,
  ** so multi-pool safety is retained without explicit boundary checks.
  */
  if (adjusted_size > current_size && (!block_is_free(next) || adjusted_size > combined)) {
    void* new_ptr = mm_malloc(ctrl, size);
    if (new_ptr) {
      size_t copy_size = (current_size < size) ? current_size : size;
      memcpy(new_ptr, ptr, copy_size);
      mm_free(ctrl, ptr);
    }
    return new_ptr;
  }

  /* In-place path: grow into the adjacent free next block if we need to. */
  if (adjusted_size > current_size) {
    block_merge_next(ctrl, block);
    block_mark_as_used(block);
  }

  block_trim_used(ctrl, block, adjusted_size);
  return ptr;
}

void* mm_memalign(mm_t ctrl, size_t align, size_t bytes) {
  if (!ctrl) return NULL;
  if (align == 0 || (align & (align - 1)) != 0) return NULL; /* must be power of two */
  if (bytes == 0) return NULL;

  /* If alignment is <= default alignment, regular malloc suffices. */
  if (align <= ALIGNMENT) return mm_malloc(ctrl, bytes);

  /* Bound both inputs before any arithmetic: then every sum below stays under 4 * BLOCK_SIZE_MAX and cannot
  ** overflow. An alignment of BLOCK_SIZE_MAX or more can never be satisfied. */
  if (bytes >= BLOCK_SIZE_MAX || align >= BLOCK_SIZE_MAX) return NULL;
  size_t requested_size = (bytes < TLSF_MIN_BLOCK_SIZE) ? TLSF_MIN_BLOCK_SIZE : bytes;
  requested_size = align_size(requested_size);

  const size_t gap_minimum = BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE;
  const size_t align_mask = align - 1;
  size_t aligned_size = (requested_size + align + gap_minimum + align_mask) & ~align_mask;
  if (aligned_size >= BLOCK_SIZE_MAX) return NULL;

  tlsf_block_t* block = block_locate_free(ctrl, aligned_size);
  if (!block) return NULL;

  size_t orig_size = block_size(block);
  uintptr_t user_addr = (uintptr_t)block_to_user(block);
  uintptr_t aligned_user = (user_addr + (align - 1)) & ~(align - 1);
  size_t gap = (size_t)(aligned_user - user_addr);

  if (gap && gap < gap_minimum) {
    size_t gap_remain = gap_minimum - gap;
    size_t offset = (gap_remain > align) ? gap_remain : align;
    uintptr_t next_aligned = aligned_user + offset;
    aligned_user = (next_aligned + (align - 1)) & ~(align - 1);
    gap = (size_t)(aligned_user - user_addr);
  }

  tlsf_block_t* aligned_block = block;

  if (gap) {
    if (gap < gap_minimum) {
      insert_free_block(ctrl, block);
      return NULL;
    }

    size_t prefix_payload = gap - BLOCK_HEADER_OVERHEAD;
    block_set_size(block, prefix_payload);
    block_set_free(block);

    aligned_block = (tlsf_block_t*)((char*)block + gap);
    aligned_block->size = 0;
    size_t aligned_payload = orig_size - gap;
    block_set_size(aligned_block, aligned_payload);
    block_set_free(aligned_block);
    block_set_prev_free(aligned_block);
    block_set_prev(aligned_block, block);

    tlsf_block_t* next = block_link_next(aligned_block);
    block_set_prev_free(next);

    insert_free_block(ctrl, block);
  }

  if (block_size(aligned_block) < requested_size) {
    insert_free_block(ctrl, aligned_block);
    return NULL;
  }

  return block_prepare_used(ctrl, aligned_block, requested_size);
}

size_t mm_block_size(void* ptr) {
  if (!ptr) return 0;
  tlsf_block_t* block = user_to_block(ptr);
  return block_size(block);
}

size_t mm_size(void) {
  return sizeof(struct mm_allocator);
}

size_t mm_align_size(void) {
  return ALIGNMENT;
}

size_t mm_block_size_min(void) {
  return TLSF_MIN_BLOCK_SIZE;
}

size_t mm_block_size_max(void) {
  /* Must be < BLOCK_SIZE_MAX and remain aligned after rounding. */
  return BLOCK_SIZE_MAX - ALIGNMENT;
}

size_t mm_pool_overhead(void) {
  return POOL_OVERHEAD;
}

size_t mm_alloc_overhead(void) {
  /* Returned pointer is immediately after the size word. */
  return BLOCK_START_OFFSET;
}

void mm_walk_pool(mm_pool_t pool, mm_walker walker, void* user) {
  if (!pool || !walker) return;
  for (tlsf_block_t* b = pool_first_block(pool); (uintptr_t)b < (uintptr_t)pool_epilogue(pool); b = block_next(b)) {
    walker(block_to_user(b), block_size(b), !block_is_free(b), user);
  }
}
