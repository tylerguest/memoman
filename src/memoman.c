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
/* Small helpers are always inlined: at -Os, GCC otherwise calls 13-byte functions on the hot path, which is
** both larger and slower. */
#if defined(__GNUC__) || defined(__clang__)
#define MM_INLINE static inline __attribute__((always_inline))
#else
#define MM_INLINE static inline
#endif
/* On wasm32, clang inlines the free-list operations and the split into every caller (mm_free alone grew to
** 700 B); one copy each, as rlsf does there (G3). Native builds are left to the compiler: inlining is faster. */
#if defined(__wasm__) && (defined(__GNUC__) || defined(__clang__))
#define MM_WASM_NOINLINE __attribute__((noinline))
#else
#define MM_WASM_NOINLINE
#endif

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
**
** Payloads are ALIGNMENT-aligned: a size word sits one word before an aligned address, and every block size
** plus its size word is a multiple of ALIGNMENT, so the next payload is aligned too (#34).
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

/*
** Configuration (compile-time; every setting is tested in `make check`):
**   MEMOMAN_ALIGN           alignment of every allocation: a power of two, at least sizeof(size_t).
**                           Default 2 * sizeof(size_t): 16 on 64-bit (malloc's max_align_t), 8 on 32-bit.
**   MEMOMAN_SL_LOG2         log2 of the size classes per power of two: 5 (32 classes, default) or 4.
**   MEMOMAN_MAX_BLOCK_LOG2  blocks are smaller than 2^this: default 32 on 64-bit, 30 on 32-bit. A smaller
**                           value shrinks the control structure (e.g. 16 for pools under 64 KiB).
** The control structure on 64-bit is 6,288 B by default, 1,232 B with MAX_BLOCK_LOG2 16 and SL_LOG2 4.
*/
#ifndef MEMOMAN_ALIGN
#define MEMOMAN_ALIGN (2 * sizeof(size_t))
#endif
#ifndef MEMOMAN_SL_LOG2
#define MEMOMAN_SL_LOG2 5
#endif
#ifndef MEMOMAN_MAX_BLOCK_LOG2
#if UINTPTR_MAX > 0xffffffffu
#define MEMOMAN_MAX_BLOCK_LOG2 32
#else
#define MEMOMAN_MAX_BLOCK_LOG2 30
#endif
#endif

#define ALIGNMENT ((size_t)(MEMOMAN_ALIGN))
/* The smallest block size >= s whose payload keeps the next one aligned (24, 40, 56, ... on 64-bit). */
#define BLOCK_ROUND(s) ((((s) + BLOCK_HEADER_OVERHEAD + ALIGNMENT - 1) & ~(ALIGNMENT - 1)) - BLOCK_HEADER_OVERHEAD)

/* Derived minimum payload required for a free block (TLSF 3.1 semantics):
** - `next_free`/`prev_free` stored at payload start (2 pointers).
** - Next block's `prev_phys` stored at payload end (1 pointer).
*/
#define MM_FREELIST_LINKS_BYTES (2 * sizeof(void*))
#define MM_PREV_PHYS_FOOTER_BYTES (sizeof(void*))
#define MM_MIN_FREE_PAYLOAD_BYTES (MM_FREELIST_LINKS_BYTES + MM_PREV_PHYS_FOOTER_BYTES)
#define TLSF_MIN_BLOCK_SIZE BLOCK_ROUND(MM_MIN_FREE_PAYLOAD_BYTES)

/* The block size for a request of `size` bytes (at most ALLOC_SIZE_MAX, so this cannot overflow). */
MM_INLINE size_t align_size(size_t size) {
  return size < TLSF_MIN_BLOCK_SIZE ? TLSF_MIN_BLOCK_SIZE : BLOCK_ROUND(size);
}

/* What a pool spends on itself, at most, when its size is a multiple of ALIGNMENT: the header, padding up
** to the first aligned payload, the first block's size word and the epilogue. */
#define POOL_OVERHEAD (sizeof(struct mm_pool) + ALIGNMENT + BLOCK_HEADER_OVERHEAD)

/* TLSF mapping: SL_INDEX_COUNT classes per power of two, linear below SMALL_BLOCK_SIZE. */
#define SL_INDEX_COUNT_LOG2 MEMOMAN_SL_LOG2
#define SL_INDEX_COUNT (1 << SL_INDEX_COUNT_LOG2)
#define FL_INDEX_MAX MEMOMAN_MAX_BLOCK_LOG2
#define MM_ALIGN_SHIFT \
  ((ALIGNMENT == 4) ? 2 : (ALIGNMENT == 8) ? 3 : (ALIGNMENT == 16) ? 4 : (ALIGNMENT == 32) ? 5 : \
   (ALIGNMENT == 64) ? 6 : -1)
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

/* A pool: its header, then the first block, whose payload is the first aligned address after the header and
** the block's size word. `end` is aligned, and the epilogue's size word sits just before it. */
MM_INLINE tlsf_block_t* pool_first_block(mm_pool_t pool) {
  const uintptr_t payload =
    ((uintptr_t)pool + sizeof(struct mm_pool) + BLOCK_HEADER_OVERHEAD + ALIGNMENT - 1) & ~(uintptr_t)(ALIGNMENT - 1);
  return (tlsf_block_t*)(payload - BLOCK_HEADER_OVERHEAD);
}

MM_INLINE tlsf_block_t* pool_epilogue(mm_pool_t pool) {
  return (tlsf_block_t*)(pool->end - BLOCK_HEADER_OVERHEAD);
}

static const size_t SMALL_BLOCK_SIZE = (size_t)1 << FL_INDEX_SHIFT;
static const size_t BLOCK_SIZE_MAX = (size_t)1 << FL_INDEX_MAX;
/* The largest request, and the largest block: with its size word it fills the last class exactly. */
static const size_t ALLOC_SIZE_MAX = ((size_t)1 << FL_INDEX_MAX) - BLOCK_HEADER_OVERHEAD;

/* Compile-time invariants. */
MM_STATIC_ASSERT((ALIGNMENT & (ALIGNMENT - 1)) == 0, alignment_power_of_two);
MM_STATIC_ASSERT(ALIGNMENT >= sizeof(size_t), alignment_ge_size_t);
MM_STATIC_ASSERT(MM_ALIGN_SHIFT >= 0, alignment_shift_supported);
MM_STATIC_ASSERT(SL_INDEX_COUNT_LOG2 >= 1 && SL_INDEX_COUNT_LOG2 <= 5, sl_log2_supported);
MM_STATIC_ASSERT(FL_INDEX_COUNT >= 2 && FL_INDEX_MAX < (int)(sizeof(size_t) * 8), max_block_supported);
MM_STATIC_ASSERT(BLOCK_HEADER_OVERHEAD == sizeof(size_t), header_overhead_is_size);
MM_STATIC_ASSERT(BLOCK_START_OFFSET == BLOCK_HEADER_OVERHEAD, payload_starts_after_size);
MM_STATIC_ASSERT(offsetof(tlsf_block_t, next_free) == BLOCK_START_OFFSET, freelist_links_in_payload);
MM_STATIC_ASSERT(offsetof(tlsf_block_t, prev_free) == (BLOCK_START_OFFSET + sizeof(void*)), freelist_prev_in_payload);
MM_STATIC_ASSERT(TLSF_MIN_BLOCK_SIZE >= (3 * sizeof(void*)), min_block_has_links_and_prev_footer);
MM_STATIC_ASSERT(SL_INDEX_COUNT <= (sizeof(unsigned int) * 8), sl_bitmap_fits_uint);
MM_STATIC_ASSERT(FL_INDEX_COUNT <= (sizeof(unsigned int) * 8), fl_bitmap_fits_uint);
MM_STATIC_ASSERT(sizeof(unsigned int) == 4, bit_scans_assume_32_bit_int);

/*
** Bit scans: ffs_u32 is the lowest set bit of a bitmap word (`unsigned int`, as in TLSF 3.1), fls_sizet the
** highest of a size; -1 for 0. GCC and Clang use builtins and MSVC intrinsics; other compilers, or
** MEMOMAN_NO_BUILTINS, get portable C (tested as its own configuration in `make check`).
*/
#if (defined(__GNUC__) || defined(__clang__)) && !defined(MEMOMAN_NO_BUILTINS)
MM_INLINE int ffs_u32(unsigned int w) { return w ? __builtin_ctz(w) : -1; }
#if SIZE_MAX > 0xffffffffu
MM_INLINE int fls_sizet(size_t w) { return w ? 63 - __builtin_clzll((unsigned long long)w) : -1; }
#else
MM_INLINE int fls_sizet(size_t w) { return w ? 31 - __builtin_clz((unsigned int)w) : -1; }
#endif
#elif defined(_MSC_VER) && !defined(MEMOMAN_NO_BUILTINS)
unsigned char _BitScanForward(unsigned long*, unsigned long);
#pragma intrinsic(_BitScanForward)
MM_INLINE int ffs_u32(unsigned int w) { unsigned long i; return _BitScanForward(&i, w) ? (int)i : -1; }
#if SIZE_MAX > 0xffffffffu
unsigned char _BitScanReverse64(unsigned long*, unsigned long long);
#pragma intrinsic(_BitScanReverse64)
MM_INLINE int fls_sizet(size_t w) { unsigned long i; return _BitScanReverse64(&i, w) ? (int)i : -1; }
#else
unsigned char _BitScanReverse(unsigned long*, unsigned long);
#pragma intrinsic(_BitScanReverse)
MM_INLINE int fls_sizet(size_t w) { unsigned long i; return _BitScanReverse(&i, w) ? (int)i : -1; }
#endif
#else
MM_INLINE int fls_u32(unsigned int w) {
  int bit = 31;
  if (!w) return -1;
  if (!(w & 0xffff0000u)) w <<= 16, bit -= 16;
  if (!(w & 0xff000000u)) w <<= 8, bit -= 8;
  if (!(w & 0xf0000000u)) w <<= 4, bit -= 4;
  if (!(w & 0xc0000000u)) w <<= 2, bit -= 2;
  return w & 0x80000000u ? bit : bit - 1;
}
MM_INLINE int ffs_u32(unsigned int w) { return fls_u32(w & (0u - w)); }
MM_INLINE int fls_sizet(size_t w) {
#if SIZE_MAX > 0xffffffffu
  if (w >> 32) return 32 + fls_u32((unsigned int)(w >> 32));
#endif
  return fls_u32((unsigned int)w);
}
#endif

MM_INLINE size_t block_size(tlsf_block_t* block) {
  return block->size & TLSF_SIZE_MASK;
}

MM_INLINE int block_is_free(tlsf_block_t* block) {
  return (block->size & TLSF_BLOCK_FREE) != 0;
}

MM_INLINE int block_is_prev_free(tlsf_block_t* block) {
  return (block->size & TLSF_PREV_FREE) != 0;
}

MM_INLINE void block_set_size(tlsf_block_t* block, size_t size) {
  size_t flags = block->size & ~TLSF_SIZE_MASK;
  block->size = size | flags;
}

MM_INLINE void block_set_free(tlsf_block_t* block) {
  block->size |= TLSF_BLOCK_FREE;
}

MM_INLINE void block_set_used(tlsf_block_t* block) {
  block->size &= ~TLSF_BLOCK_FREE;
}

MM_INLINE void block_set_prev_free(tlsf_block_t* block) {
  block->size |= TLSF_PREV_FREE;
}

MM_INLINE void block_set_prev_used(tlsf_block_t* block) {
  block->size &= ~TLSF_PREV_FREE;
}

MM_INLINE tlsf_block_t* block_prev(tlsf_block_t* block) {
  return *((tlsf_block_t**)((char*)block - sizeof(tlsf_block_t*)));
}

MM_INLINE void block_set_prev(tlsf_block_t* block, tlsf_block_t* prev) {
  *((tlsf_block_t**)((char*)block - sizeof(tlsf_block_t*))) = prev;
}

/*
** Mapping functions (size -> (fl, sl)).
**
** `mapping_insert` maps a block size to its bucket; block_locate_free searches from there.
*/
MM_INLINE void mapping_insert(size_t size, int* fli, int* sli) {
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

/*
** Free list operations.
*/
MM_WASM_NOINLINE static void remove_free_block(mm_t ctrl, tlsf_block_t* block) {
  int fl, sl;
  mapping_insert(block_size(block), &fl, &sl);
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

MM_WASM_NOINLINE static void insert_free_block(mm_t ctrl, tlsf_block_t* block) {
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

MM_INLINE void* block_to_user(tlsf_block_t* block) {
  return (void*)((char*)block + BLOCK_START_OFFSET);
}

/* An mm_memalign result can sit past the start of its block's payload (padding). The word before it then
** holds the block's address tagged with TLSF_BLOCK_FREE, a bit a used block's own size word never has. */
MM_INLINE tlsf_block_t* user_to_block(void* ptr) {
  const size_t word = *(size_t*)((char*)ptr - BLOCK_HEADER_OVERHEAD);
  if (word & TLSF_BLOCK_FREE) return (tlsf_block_t*)(word & ~TLSF_BLOCK_FREE);
  return (tlsf_block_t*)((char*)ptr - BLOCK_START_OFFSET);
}

/* Usable bytes from ptr to the end of its block (less than the block when ptr is padded). */
MM_INLINE size_t user_size(tlsf_block_t* block, void* ptr) {
  return block_size(block) - (size_t)((char*)ptr - (char*)block_to_user(block));
}



MM_INLINE tlsf_block_t* block_next(tlsf_block_t* block) {
  return (tlsf_block_t*)((char*)block + BLOCK_HEADER_OVERHEAD + block_size(block));
}

MM_INLINE tlsf_block_t* block_link_next(tlsf_block_t* block) {
  tlsf_block_t* next = block_next(block);
  block_set_prev(next, block);
  return next;
}

MM_INLINE tlsf_block_t* block_absorb(tlsf_block_t* block, tlsf_block_t* next) {
  size_t combined = block_size(block) + BLOCK_HEADER_OVERHEAD + block_size(next);
  block_set_size(block, combined);
  block_link_next(block);
  return block;
}

static void control_construct(mm_t ctrl) {
  memset(ctrl, 0, offsetof(struct mm_allocator, blocks));
  ctrl->block_null.next_free = ctrl->block_null.prev_free = &ctrl->block_null;
  tlsf_block_t** head = &ctrl->blocks[0][0];
#if defined(__clang__)
#pragma clang loop unroll(disable) vectorize(disable) /* runs once per mm_create: keep it small (G3) */
#endif
  for (unsigned i = 0; i < FL_INDEX_COUNT * SL_INDEX_COUNT; i++) head[i] = &ctrl->block_null;
}

MM_INLINE void block_mark_as_free(tlsf_block_t* block) {
  tlsf_block_t* next = block_link_next(block);
  block_set_prev_free(next);
  block_set_free(block);
}

MM_INLINE void block_mark_as_used(tlsf_block_t* block) {
  tlsf_block_t* next = block_next(block);
  block_set_prev_used(next);
  block_set_used(block);
}

MM_INLINE int block_can_split(tlsf_block_t* block, size_t size) {
  return block_size(block) >= size + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE;
}

MM_INLINE tlsf_block_t* split_block(tlsf_block_t* block, size_t size) {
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

MM_INLINE tlsf_block_t* block_merge_prev(mm_t ctrl, tlsf_block_t* block) {
  if (block_is_prev_free(block)) {
    tlsf_block_t* prev = block_prev(block);
    remove_free_block(ctrl, prev);
    block = block_absorb(prev, block);
  }
  return block;
}

MM_INLINE tlsf_block_t* block_merge_next(mm_t ctrl, tlsf_block_t* block) {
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

/* Takes a free block of at least `size` bytes off its list, or returns NULL. Good fit: the first non-empty
** class from the first one whose every block fits (the request's own class if linear or starting at `size`,
** else the next). If none, the head of the request's own class may still fit (#6). */
static tlsf_block_t* block_locate_free(mm_t ctrl, size_t size) {
  int fl, sl;
  mapping_insert(size, &fl, &sl);
  const int up = fl && (size & (((size_t)1 << (fl + MM_ALIGN_SHIFT - 1)) - 1)); /* not the class's smallest */
  tlsf_block_t* block = ctrl->blocks[fl][sl];
  unsigned int sl_map = ctrl->sl_bitmap[fl] & ((~0U << sl) << up);
  if (!sl_map) {
    const unsigned int fl_map = ctrl->fl_bitmap & (~1U << fl);
    if (fl_map) sl_map = ctrl->sl_bitmap[fl = ffs_u32(fl_map)];
  }
  if (sl_map) block = ctrl->blocks[fl][sl = ffs_u32(sl_map)];
  else if (block_size(block) < size) return NULL; /* an empty list's head is block_null, of size 0 */
  /* The block heads its list: pop it. */
  tlsf_block_t* const next = block->next_free;
  ctrl->blocks[fl][sl] = next;
  next->prev_free = &ctrl->block_null;
  if (next == &ctrl->block_null && !(ctrl->sl_bitmap[fl] &= ~(1U << sl))) ctrl->fl_bitmap &= ~(1U << fl);
  return block;
}

MM_WASM_NOINLINE static void* block_prepare_used(mm_t ctrl, tlsf_block_t* block, size_t size) {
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
MM_INLINE uintptr_t addr_mix(const void* p) {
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
  if (!p || (uintptr_t)p % sizeof(size_t) || (uintptr_t)p->end % ALIGNMENT) return 0;
  if ((uintptr_t)p->end < (uintptr_t)pool_first_block(p) + 2 * BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE) return 0;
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
    if ((size + BLOCK_HEADER_OVERHEAD) % ALIGNMENT || size < TLSF_MIN_BLOCK_SIZE) return 0;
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
  if (!mem || (uintptr_t)mem % sizeof(size_t)) return NULL;
  mm_t ctrl = (mm_t)mem;
  control_construct(ctrl);
  ctrl->total_pool_size = 0;
  ctrl->pools = NULL;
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
  if (!ctrl || !mem || (uintptr_t)mem % sizeof(size_t) || bytes > UINTPTR_MAX - (uintptr_t)mem) return NULL;
  /* The pool ends at the last aligned address in the buffer; any bytes after it stay unused. */
  const uintptr_t start = (uintptr_t)mem, end = (start + bytes) & ~(uintptr_t)(ALIGNMENT - 1);
  const uintptr_t first = (uintptr_t)pool_first_block(mem);
  /* The main block (between the first block's and the epilogue's size words) must be at least the minimum
  ** and fit a size class: a larger one maps past the bucket tables. One comparison: too small wraps. */
  if (end - first - 2 * BLOCK_HEADER_OVERHEAD - TLSF_MIN_BLOCK_SIZE >= BLOCK_SIZE_MAX - TLSF_MIN_BLOCK_SIZE) return NULL;

  /* Refuse overlap with any pool of this allocator; append, so mm_get_pool returns the first pool. */
  mm_pool_t* link = &ctrl->pools;
  for (; *link; link = &(*link)->next) {
    if (start < (uintptr_t)(*link)->end && end > (uintptr_t)*link) return NULL;
  }
  mm_pool_t pool = mem;
  pool->next = NULL;
  pool->end = (char*)end;
  *link = pool;
  pool_init_blocks(ctrl, pool);
  ctrl->total_pool_size += end - start;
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
  /* Bounded before rounding, so align_size cannot overflow and the search stays within the tables. bytes - 1
  ** wraps for 0, so one comparison rejects both 0 and oversize. */
  if (!ctrl || bytes - 1 >= ALLOC_SIZE_MAX) return NULL;
  bytes = align_size(bytes);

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
  const size_t current_size = user_size(block, ptr);
  const int padded = ptr != block_to_user(block);

  /* Same bounds as mm_malloc; on failure the original block is left untouched. */
  if (size > ALLOC_SIZE_MAX) return NULL;
  const size_t adjusted_size = align_size(size);

  tlsf_block_t* next = block_next(block);
  size_t combined = current_size + BLOCK_HEADER_OVERHEAD + block_size(next);

  /*
  ** Single decision: if the request needs more than the current block
  ** and we cannot satisfy it from the adjacent free next block, move.
  ** The pool epilogue (size 0, marked used) naturally forces the move branch,
  ** so multi-pool safety is retained without explicit boundary checks.
  */
  if (padded || (adjusted_size > current_size && (!block_is_free(next) || adjusted_size > combined))) {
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
  /* align: a power of two below BLOCK_SIZE_MAX, which can never be met (align - 1 wraps for 0). */
  if (align - 1 >= BLOCK_SIZE_MAX - 1 || (align & (align - 1))) return NULL;
  if (align <= ALIGNMENT) return mm_malloc(ctrl, bytes);
  /* Bounded first, so the sums below can't overflow. */
  if (!ctrl || bytes - 1 >= ALLOC_SIZE_MAX) return NULL;
  const size_t size = align_size(bytes);

  /* Pad inside one block rather than splitting off a gap block (#35): find room for the worst padding, then
  ** tag the word before the result so mm_free finds the block. The padded search can exceed every class. */
  const size_t search = size + align - ALIGNMENT;
  tlsf_block_t* const block = search < BLOCK_SIZE_MAX ? block_locate_free(ctrl, search) : NULL;
  if (!block) return NULL;
  char* const payload = block_to_user(block);
  char* const user = (char*)(((uintptr_t)payload + align - 1) & ~(uintptr_t)(align - 1));
  block_prepare_used(ctrl, block, (size_t)(user - payload) + size);
  if (user != payload) *(size_t*)(user - BLOCK_HEADER_OVERHEAD) = (size_t)block | TLSF_BLOCK_FREE;
  return user;
}

size_t mm_block_size(void* ptr) {
  if (!ptr) return 0;
  return user_size(user_to_block(ptr), ptr);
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
  return ALLOC_SIZE_MAX;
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
