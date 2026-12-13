/* SPDX-License-Identifier: MIT */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "memoman.h"

// TLSF: free blocks live in one list per size class, and a two-level bitmap says which lists are non-empty.
// NOTE: the tests #include this file to reach the internals

#define MM_STATIC_ASSERT(cond, name) typedef char mm_static_assert_##name[(cond) ? 1 : -1]

// at -Os GCC calls small helpers instead of inlining them, which is both slower and larger
#if defined(__GNUC__) || defined(__clang__)
#define MM_INLINE static inline __attribute__((always_inline))
#else
#define MM_INLINE static inline
#endif

// clang inlines these into every caller on wasm32. one copy each, like rlsf
#if defined(__wasm__) && (defined(__GNUC__) || defined(__clang__))
#define MM_WASM_NOINLINE __attribute__((noinline))
#else
#define MM_WASM_NOINLINE
#endif

// *** blocks ***

// a block pointer points at its size word, the payload follows. while a block is free, the last word of its
// payload points back at it (the next block's prev_phys), so a used block costs one word.
//   used: [ size|flags ] [ payload ...                                     ]
//   free: [ size|flags ] [ next_free ] [ prev_free ] ... [ next's prev_phys ]
typedef struct tlsf_block_t {
  size_t size; // payload bytes, low bits are flags
  struct tlsf_block_t* next_free;
  struct tlsf_block_t* prev_free;
} tlsf_block_t;

// a pool is [ next | end ] [ blocks ... ] [ epilogue ]. the epilogue is a used size word of 0
struct mm_pool {
  mm_pool_t next;
  char* end;
};

#define BLOCK_HEADER_OVERHEAD sizeof(size_t)
#define BLOCK_START_OFFSET BLOCK_HEADER_OVERHEAD

#define TLSF_BLOCK_FREE   (size_t)1
#define TLSF_PREV_FREE    (size_t)2
#define TLSF_SIZE_MASK    (~(TLSF_BLOCK_FREE | TLSF_PREV_FREE))

// *** config ***

// MEMOMAN_ALIGN: allocation alignment, a power of two >= sizeof(size_t). 16 on 64-bit, 8 on 32-bit
// MEMOMAN_SL_LOG2: size classes per power of two, 5 or 4
// MEMOMAN_MAX_BLOCK_LOG2: blocks are smaller than 2^this. lower it to shrink the control structure
// MEMOMAN_NO_BUILTINS: portable bit scans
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
// size plus the size word is a multiple of ALIGNMENT, so the next payload is aligned too
#define BLOCK_ROUND(s) ((((s) + BLOCK_HEADER_OVERHEAD + ALIGNMENT - 1) & ~(ALIGNMENT - 1)) - BLOCK_HEADER_OVERHEAD)

// a free block holds its two links and the next block's prev_phys
#define MM_FREELIST_LINKS_BYTES (2 * sizeof(void*))
#define MM_PREV_PHYS_FOOTER_BYTES (sizeof(void*))
#define MM_MIN_FREE_PAYLOAD_BYTES (MM_FREELIST_LINKS_BYTES + MM_PREV_PHYS_FOOTER_BYTES)
#define TLSF_MIN_BLOCK_SIZE BLOCK_ROUND(MM_MIN_FREE_PAYLOAD_BYTES)

// callers bound size by ALLOC_SIZE_MAX first, so this can't overflow
MM_INLINE size_t align_size(size_t size) {
  return size < TLSF_MIN_BLOCK_SIZE ? TLSF_MIN_BLOCK_SIZE : BLOCK_ROUND(size);
}

// header, padding to the first payload, the first size word and the epilogue
#define POOL_OVERHEAD (sizeof(struct mm_pool) + ALIGNMENT + BLOCK_HEADER_OVERHEAD)

// *** size classes ***

// fl >= 1 is one power of two split into SL_INDEX_COUNT classes. below SMALL_BLOCK_SIZE everything is fl 0,
// split into classes ALIGNMENT apart
#define SL_INDEX_COUNT_LOG2 MEMOMAN_SL_LOG2
#define SL_INDEX_COUNT (1 << SL_INDEX_COUNT_LOG2)
#define FL_INDEX_MAX MEMOMAN_MAX_BLOCK_LOG2
#define MM_ALIGN_SHIFT \
  ((ALIGNMENT == 4) ? 2 : (ALIGNMENT == 8) ? 3 : (ALIGNMENT == 16) ? 4 : (ALIGNMENT == 32) ? 5 : \
   (ALIGNMENT == 64) ? 6 : -1)
#define FL_INDEX_SHIFT (SL_INDEX_COUNT_LOG2 + MM_ALIGN_SHIFT)
#define FL_INDEX_COUNT (FL_INDEX_MAX - FL_INDEX_SHIFT + 1)

struct mm_allocator {
  tlsf_block_t block_null; // every list ends here, empty heads point here
  unsigned int fl_bitmap;
  unsigned int sl_bitmap[FL_INDEX_COUNT];
  tlsf_block_t* blocks[FL_INDEX_COUNT][SL_INDEX_COUNT];
  size_t total_pool_size;
  mm_pool_t pools;
};

MM_INLINE tlsf_block_t* pool_first_block(mm_pool_t pool) {
  const uintptr_t payload =
    ((uintptr_t)pool + sizeof(struct mm_pool) + BLOCK_HEADER_OVERHEAD + ALIGNMENT - 1) & ~(uintptr_t)(ALIGNMENT - 1);
  return (tlsf_block_t*)(payload - BLOCK_HEADER_OVERHEAD);
}
MM_INLINE tlsf_block_t* pool_epilogue(mm_pool_t pool) { return (tlsf_block_t*)(pool->end - BLOCK_HEADER_OVERHEAD); }

static const size_t SMALL_BLOCK_SIZE = (size_t)1 << FL_INDEX_SHIFT;
static const size_t BLOCK_SIZE_MAX = (size_t)1 << FL_INDEX_MAX;
// with its size word, the largest block fills the last class exactly
static const size_t ALLOC_SIZE_MAX = ((size_t)1 << FL_INDEX_MAX) - BLOCK_HEADER_OVERHEAD;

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

// *** bit scans, -1 for 0 ***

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

// *** block helpers ***

MM_INLINE size_t block_size(tlsf_block_t* block) { return block->size & TLSF_SIZE_MASK; }
MM_INLINE int block_is_free(tlsf_block_t* block) { return (block->size & TLSF_BLOCK_FREE) != 0; }
MM_INLINE int block_is_prev_free(tlsf_block_t* block) { return (block->size & TLSF_PREV_FREE) != 0; }
MM_INLINE void block_set_size(tlsf_block_t* block, size_t size) {
  block->size = size | (block->size & ~TLSF_SIZE_MASK);
}
MM_INLINE void block_set_free(tlsf_block_t* block) { block->size |= TLSF_BLOCK_FREE; }
MM_INLINE void block_set_used(tlsf_block_t* block) { block->size &= ~TLSF_BLOCK_FREE; }
MM_INLINE void block_set_prev_free(tlsf_block_t* block) { block->size |= TLSF_PREV_FREE; }
MM_INLINE void block_set_prev_used(tlsf_block_t* block) { block->size &= ~TLSF_PREV_FREE; }
// prev_phys, only valid while the previous block is free
MM_INLINE tlsf_block_t** block_prev_slot(tlsf_block_t* block) { return (tlsf_block_t**)block - 1; }
MM_INLINE tlsf_block_t* block_prev(tlsf_block_t* block) { return *block_prev_slot(block); }
MM_INLINE void block_set_prev(tlsf_block_t* block, tlsf_block_t* prev) { *block_prev_slot(block) = prev; }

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

// *** free lists ***

// doubly linked, ending at block_null. writes to block_null are harmless, so there are no end checks
#if defined(MEMOMAN_EXPERIMENT_OUTLINE_UNLINK) && (defined(__GNUC__) || defined(__clang__))
static __attribute__((noinline))
#elif defined(__wasm32__)
MM_WASM_NOINLINE static
#else
MM_INLINE
#endif
void remove_free_block(mm_t ctrl, tlsf_block_t* block) {
#ifndef MEMOMAN_EXPERIMENT_UNLINK_HEAD
  int fl, sl;
  mapping_insert(block_size(block), &fl, &sl);
#endif
  tlsf_block_t* prev = block->prev_free;
  tlsf_block_t* next = block->next_free;
  next->prev_free = prev;
  prev->next_free = next;
#ifdef MEMOMAN_EXPERIMENT_UNLINK_HEAD
  if (prev == &ctrl->block_null) {
    int fl, sl;
    mapping_insert(block_size(block), &fl, &sl);
#else
  if (ctrl->blocks[fl][sl] == block) {
#endif
    ctrl->blocks[fl][sl] = next;
    if (next == &ctrl->block_null) {
      ctrl->sl_bitmap[fl] &= ~(1U << sl);
      if (ctrl->sl_bitmap[fl] == 0) ctrl->fl_bitmap &= ~(1U << fl);
    }
  }
}

MM_WASM_NOINLINE static void insert_free_block(mm_t ctrl, tlsf_block_t* block) {
  int fl, sl;
  mapping_insert(block_size(block), &fl, &sl);
  tlsf_block_t* head = ctrl->blocks[fl][sl];
  block->next_free = head;
  block->prev_free = &ctrl->block_null;
  head->prev_free = block;
  ctrl->blocks[fl][sl] = block;
  ctrl->sl_bitmap[fl] |= (1U << sl);
  ctrl->fl_bitmap |= (1U << fl);
}

MM_INLINE void* block_to_user(tlsf_block_t* block) { return (void*)((char*)block + BLOCK_START_OFFSET); }

// a padded mm_memalign result is preceded by its block's address tagged with TLSF_BLOCK_FREE.
// a used block's own size word never has that bit
MM_INLINE tlsf_block_t* user_to_block(void* ptr) {
  const size_t word = *(size_t*)((char*)ptr - BLOCK_HEADER_OVERHEAD);
  if (word & TLSF_BLOCK_FREE) return (tlsf_block_t*)(word & ~TLSF_BLOCK_FREE);
  return (tlsf_block_t*)((char*)ptr - BLOCK_START_OFFSET);
}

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
  block_set_size(block, block_size(block) + BLOCK_HEADER_OVERHEAD + block_size(next));
  block_link_next(block);
  return block;
}

// empties every list. mm_reset keeps the pools
static void control_construct(mm_t ctrl) {
  memset(ctrl, 0, offsetof(struct mm_allocator, blocks));
  ctrl->block_null.next_free = ctrl->block_null.prev_free = &ctrl->block_null;
  tlsf_block_t** head = &ctrl->blocks[0][0];
#if defined(__clang__)
#pragma clang loop unroll(disable) vectorize(disable) // runs once, keep it small
#endif
  for (unsigned i = 0; i < FL_INDEX_COUNT * SL_INDEX_COUNT; i++) head[i] = &ctrl->block_null;
}

#ifdef MEMOMAN_AB_LEGACY_FREE
MM_INLINE void block_mark_as_free(tlsf_block_t* block) {
  tlsf_block_t* next = block_link_next(block);
  block_set_prev_free(next);
  block_set_free(block);
}
#endif

MM_INLINE void block_mark_as_used(tlsf_block_t* block) {
  tlsf_block_t* next = block_next(block);
  block_set_prev_used(next);
  block_set_used(block);
}

// *** split and merge ***

MM_INLINE int block_can_split(tlsf_block_t* block, size_t size) {
  return block_size(block) >= size + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE;
}

// returns the free remainder, not yet on a list
MM_INLINE tlsf_block_t* split_block(tlsf_block_t* block, size_t size) {
  if (!block_can_split(block, size)) return NULL;
  size_t remainder_size = block_size(block) - size - BLOCK_HEADER_OVERHEAD;
  block_set_size(block, size);
  tlsf_block_t* remainder = (tlsf_block_t*)((char*)block + BLOCK_HEADER_OVERHEAD + size);
  block_set_size(remainder, remainder_size);
  block_set_free(remainder);
  block_set_prev_used(remainder);
  tlsf_block_t* next = block_link_next(remainder);
  block_set_prev_free(next);
  return remainder;
}

#ifdef MEMOMAN_AB_LEGACY_FREE
MM_INLINE tlsf_block_t* block_merge_prev(mm_t ctrl, tlsf_block_t* block) {
  if (block_is_prev_free(block)) {
    tlsf_block_t* prev = block_prev(block);
    remove_free_block(ctrl, prev);
    block = block_absorb(prev, block);
  }
  return block;
}
#endif

MM_INLINE tlsf_block_t* block_merge_next(mm_t ctrl, tlsf_block_t* block) {
  tlsf_block_t* next = block_next(block);
  if (block_is_free(next)) {
    remove_free_block(ctrl, next);
    block = block_absorb(block, next);
  }
  return block;
}

// a used block's tail can border a free block, merge them first
static void block_trim_used(mm_t ctrl, tlsf_block_t* block, size_t size) {
  if (block_can_split(block, size)) {
    tlsf_block_t* remainder = split_block(block, size);
    remainder = block_merge_next(ctrl, remainder);
    insert_free_block(ctrl, remainder);
  }
}

// *** search ***

// good fit: the first non-empty class from the first one where every block fits.
// if there is none, the head of the request's own class may still fit
static tlsf_block_t* block_locate_free(mm_t ctrl, size_t size) {
  int fl, sl;
  mapping_insert(size, &fl, &sl);
#ifdef MEMOMAN_NO_BUILTINS
  if ((unsigned)fl >= FL_INDEX_COUNT || (unsigned)sl >= SL_INDEX_COUNT) return NULL;
#endif
  // start one class up, unless size is the smallest of its class or the classes are linear
  // Rounded payloads are alignment multiples minus the header. When the
  // header is smaller than alignment, they cannot hit a logarithmic bin boundary.
#ifdef MEMOMAN_EXPERIMENT_CLASS_START
  const int up = fl && (ALIGNMENT > BLOCK_HEADER_OVERHEAD ||
                        (size & (((size_t)1 << (fl + MM_ALIGN_SHIFT - 1)) - 1)));
#else
  const int up = fl && (size & (((size_t)1 << (fl + MM_ALIGN_SHIFT - 1)) - 1));
#endif
#ifdef MEMOMAN_AB_EAGER_BIN_HEAD
  tlsf_block_t* block = ctrl->blocks[fl][sl];
#endif
  unsigned int sl_map = ctrl->sl_bitmap[fl] & ((~0U << sl) << up);
  if (!sl_map) {
    const unsigned int fl_map = ctrl->fl_bitmap & (~1U << fl);
    if (fl_map) {
      const int next_fl = ffs_u32(fl_map);
#ifdef MEMOMAN_NO_BUILTINS
      if ((unsigned)next_fl >= FL_INDEX_COUNT) return NULL;
#endif
      fl = next_fl;
      sl_map = ctrl->sl_bitmap[fl];
    }
  }
#ifndef MEMOMAN_AB_EAGER_BIN_HEAD
  if (sl_map) {
    const int next_sl = ffs_u32(sl_map);
#ifdef MEMOMAN_NO_BUILTINS
    if ((unsigned)next_sl >= SL_INDEX_COUNT) return NULL;
#endif
    sl = next_sl;
  }
  tlsf_block_t* block = ctrl->blocks[fl][sl];
  if (!sl_map && block_size(block) < size) return NULL;
#else
  if (sl_map) {
    const int next_sl = ffs_u32(sl_map);
#ifdef MEMOMAN_NO_BUILTINS
    if ((unsigned)next_sl >= SL_INDEX_COUNT) return NULL;
#endif
    block = ctrl->blocks[fl][sl = next_sl];
  }
  else if (block_size(block) < size) return NULL; // block_null has size 0
#endif
  // pop the head
  tlsf_block_t* const next = block->next_free;
  ctrl->blocks[fl][sl] = next;
  next->prev_free = &ctrl->block_null;
  if (next == &ctrl->block_null && !(ctrl->sl_bitmap[fl] &= ~(1U << sl))) ctrl->fl_bitmap &= ~(1U << fl);
  return block;
}

MM_WASM_NOINLINE static void* block_prepare_used(mm_t ctrl, tlsf_block_t* block, size_t size) {
  if (block) {
#ifndef MEMOMAN_AB_LEGACY_ALLOC_SPLIT
    // Write the final headers directly. The remainder follows a used block.
    const size_t original = block_size(block);
    if (original >= size + BLOCK_HEADER_OVERHEAD + TLSF_MIN_BLOCK_SIZE) {
      tlsf_block_t* remainder = (tlsf_block_t*)((char*)block + BLOCK_HEADER_OVERHEAD + size);
      block->size = size | (block->size & TLSF_PREV_FREE);
      remainder->size = (original - size - BLOCK_HEADER_OVERHEAD) | TLSF_BLOCK_FREE;
      block_set_prev_free(block_link_next(remainder));
      insert_free_block(ctrl, remainder);
    } else {
      block_mark_as_used(block);
    }
#else
    tlsf_block_t* remainder = split_block(block, size);
    if (remainder) insert_free_block(ctrl, remainder);
    block_mark_as_used(block);
#endif
    return block_to_user(block);
  }
  return NULL;
}

// the whole pool becomes one free block. its prev_phys slot is never read
static void pool_init_blocks(mm_t ctrl, mm_pool_t pool) {
  tlsf_block_t* block = pool_first_block(pool);
  tlsf_block_t* epilogue = pool_epilogue(pool);
  block->size = (size_t)((char*)epilogue - (char*)block - BLOCK_HEADER_OVERHEAD) | TLSF_BLOCK_FREE;
  epilogue->size = TLSF_PREV_FREE;
  block_set_prev(epilogue, block);
  insert_free_block(ctrl, block);
}

// *** diagnostics ***

// free blocks found in the pools and on the lists must match by count and by this order-independent hash
MM_INLINE uintptr_t addr_mix(const void* p) {
  uintptr_t x = (uintptr_t)p * (uintptr_t)0x9E3779B97F4A7C15ull;
  return x ^ (x >> 16);
}

int mm_validate(mm_t ctrl) {
  if (!ctrl) return 0;

  // pools. the byte total also catches a cycle in the pool list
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

  // bitmaps: no stray bits, and an fl bit exactly where its sl word is nonzero
  if (ctrl->fl_bitmap >> (FL_INDEX_COUNT - 1) >> 1) return 0;
  for (int fl = 0; fl < FL_INDEX_COUNT; fl++) {
    if (ctrl->sl_bitmap[fl] >> (SL_INDEX_COUNT - 1) >> 1) return 0;
    if (!ctrl->sl_bitmap[fl] != !(ctrl->fl_bitmap & (1u << fl))) return 0;
  }

  // lists: a bit exactly for each non-empty list, links agree both ways, every block in its own class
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
  if (epilogue->size & ~TLSF_PREV_FREE) return 0;

  // every PREV_FREE and prev_phys matches the block before. no two free blocks touch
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

int mm_check(mm_t ctrl) { return mm_validate(ctrl) ? 0 : 1; }
int mm_check_pool(mm_pool_t pool) { return mm_validate_pool(pool) ? 0 : 1; }

// *** allocators and pools ***

mm_t mm_create(void* mem) {
  if (!mem || (uintptr_t)mem % sizeof(size_t)) return NULL;
  mm_t ctrl = (mm_t)mem;
  control_construct(ctrl);
  ctrl->total_pool_size = 0;
  ctrl->pools = NULL;
  return ctrl;
}

MM_INLINE int pool_span_fits(mm_pool_t pool, uintptr_t end) {
  const uintptr_t first = (uintptr_t)pool_first_block(pool);
  // An undersized span wraps outside the valid block range.
  return end - first - 2 * BLOCK_HEADER_OVERHEAD - TLSF_MIN_BLOCK_SIZE <
         BLOCK_SIZE_MAX - TLSF_MIN_BLOCK_SIZE;
}

MM_INLINE void pool_register(mm_t ctrl, mm_pool_t* link, mm_pool_t pool, uintptr_t end) {
  pool->next = NULL;
  pool->end = (char*)end;
  *link = pool;
  pool_init_blocks(ctrl, pool);
  ctrl->total_pool_size += end - (uintptr_t)pool;
}

mm_t mm_create_with_pool(void* mem, size_t bytes) {
  if (bytes < sizeof(struct mm_allocator)) return NULL;
  mm_t ctrl = mm_create(mem);
  if (!ctrl || bytes > UINTPTR_MAX - (uintptr_t)mem) return NULL;
  // A fresh allocator's adjacent first pool cannot overlap any registered pool.
  mm_pool_t pool = (mm_pool_t)((char*)mem + sizeof(*ctrl));
  const uintptr_t end = ((uintptr_t)mem + bytes) & ~(uintptr_t)(ALIGNMENT - 1);
  if (!pool_span_fits(pool, end)) return NULL;
  pool_register(ctrl, &ctrl->pools, pool, end);
  return ctrl;
}

void mm_destroy(mm_t ctrl) { (void)ctrl; }

void mm_reset(mm_t ctrl) {
  if (!ctrl) return;
  control_construct(ctrl);
  for (mm_pool_t pool = ctrl->pools; pool; pool = pool->next) pool_init_blocks(ctrl, pool);
}

mm_pool_t mm_get_pool(mm_t ctrl) { return ctrl ? ctrl->pools : NULL; }

mm_pool_t mm_get_pool_for_ptr(mm_t ctrl, const void* ptr) {
  if (!ctrl || !ptr) return NULL;
  for (mm_pool_t pool = ctrl->pools; pool; pool = pool->next) {
    if ((uintptr_t)ptr > (uintptr_t)pool_first_block(pool) && (uintptr_t)ptr < (uintptr_t)pool->end) return pool;
  }
  return NULL;
}

mm_pool_t mm_add_pool(mm_t ctrl, void* mem, size_t bytes) {
  if (!ctrl || !mem || (uintptr_t)mem % sizeof(size_t) || bytes > UINTPTR_MAX - (uintptr_t)mem) return NULL;
  const uintptr_t start = (uintptr_t)mem, limit = start + bytes;
  const uintptr_t control = (uintptr_t)ctrl;
  if (start < control + sizeof(*ctrl) && limit > control) return NULL;
  const uintptr_t end = limit & ~(uintptr_t)(ALIGNMENT - 1);
  if (!pool_span_fits(mem, end)) return NULL;

  // no overlap. append, so mm_get_pool returns the first pool
  mm_pool_t* link = &ctrl->pools;
  for (; *link; link = &(*link)->next) {
    if (start < (uintptr_t)(*link)->end && end > (uintptr_t)*link) return NULL;
  }
  mm_pool_t pool = mem;
  pool_register(ctrl, link, pool, end);
  return pool;
}

int mm_remove_pool(mm_t ctrl, mm_pool_t pool) {
  if (!ctrl) return 0;
  mm_pool_t* link = &ctrl->pools;
  while (*link && *link != pool) link = &(*link)->next;
  if (!pool || !*link) return 0;
  // coalescing is immediate, so an unused pool is one free block
  tlsf_block_t* block = pool_first_block(pool);
  if (!block_is_free(block) || block_next(block) != pool_epilogue(pool)) return 0;
  remove_free_block(ctrl, block);
  *link = pool->next;
  ctrl->total_pool_size -= (size_t)(pool->end - (char*)pool);
  return 1;
}

// *** allocation ***

#ifndef MEMOMAN_EXPERIMENT_SHARED_ALLOC
void* mm_malloc(mm_t ctrl, size_t bytes) {
  if (!ctrl || bytes - 1 >= ALLOC_SIZE_MAX) return NULL; // 0 wraps
  bytes = align_size(bytes);
  return block_prepare_used(ctrl, block_locate_free(ctrl, bytes), bytes);
}
#endif

void mm_free(mm_t ctrl, void* ptr) {
  if (!ptr || !ctrl) return;
  tlsf_block_t* block = user_to_block(ptr);
#ifndef MEMOMAN_AB_LEGACY_FREE
  size_t size = block_size(block);
  tlsf_block_t* next = block_next(block);
  if (block_is_prev_free(block)) {
    block = block_prev(block);
    remove_free_block(ctrl, block);
    size += BLOCK_HEADER_OVERHEAD + block_size(block);
  }
  if (block_is_free(next)) {
    remove_free_block(ctrl, next);
    size += BLOCK_HEADER_OVERHEAD + block_size(next);
    next = block_next(next);
  }
  // The merged block has no free predecessor. Link only its final successor.
  block->size = size | TLSF_BLOCK_FREE;
  block_set_prev(next, block);
  block_set_prev_free(next);
#else
  block_mark_as_free(block);
  block = block_merge_prev(ctrl, block);
  block = block_merge_next(ctrl, block);
#endif
  insert_free_block(ctrl, block);
}

void* mm_realloc(mm_t ctrl, void* ptr, size_t size) {
  if (!ptr) return mm_malloc(ctrl, size);
  if (size == 0) {
    mm_free(ctrl, ptr);
    return NULL;
  }
  if (!ctrl || (uintptr_t)ptr % ALIGNMENT != 0) return NULL;

  tlsf_block_t* block = user_to_block(ptr);
  const size_t current_size = user_size(block, ptr);
  const int padded = ptr != block_to_user(block);
  if (size > ALLOC_SIZE_MAX) return NULL;
  const size_t adjusted_size = align_size(size);
  tlsf_block_t* next = block_next(block);
  size_t combined = current_size + BLOCK_HEADER_OVERHEAD + block_size(next);

  // move if padded, or if the free next block isn't enough. the epilogue is used, so a pool's last block moves
  if (padded || (adjusted_size > current_size && (!block_is_free(next) || adjusted_size > combined))) {
    void* new_ptr = mm_malloc(ctrl, size);
    if (new_ptr) {
      memcpy(new_ptr, ptr, current_size < size ? current_size : size);
      mm_free(ctrl, ptr);
    }
    return new_ptr;
  }
  if (adjusted_size > current_size) {
    block_merge_next(ctrl, block);
    block_mark_as_used(block);
  }
  block_trim_used(ctrl, block, adjusted_size);
  return ptr;
}

#ifdef MEMOMAN_EXPERIMENT_SHARED_ALLOC
static void* alloc_aligned(mm_t ctrl, size_t align, size_t bytes) {
#else
void* mm_memalign(mm_t ctrl, size_t align, size_t bytes) {
  if (align - 1 >= BLOCK_SIZE_MAX - 1 || (align & (align - 1))) return NULL; // a power of two, 0 wraps
  if (align <= ALIGNMENT) return mm_malloc(ctrl, bytes);
#endif
  if (!ctrl || bytes - 1 >= ALLOC_SIZE_MAX) return NULL;
  const size_t size = align_size(bytes);

#ifdef MEMOMAN_EXPERIMENT_ALIGN32_HEAD
  if (ALIGNMENT == 16 && align == 32) {
    int fl, sl;
    mapping_insert(size, &fl, &sl);
    tlsf_block_t* head = ctrl->blocks[fl][sl];
    if (head != &ctrl->block_null && block_size(head) >= size &&
        ((uintptr_t)block_to_user(head) & 31u) == 0) {
      remove_free_block(ctrl, head);
      return block_prepare_used(ctrl, head, size);
    }
  }
#endif

  // pad inside one block: search with room for the worst padding, then tag the result for user_to_block
#ifdef MEMOMAN_EXPERIMENT_SHARED_ALLOC
  const size_t search = size + (align > ALIGNMENT ? align - ALIGNMENT : 0);
#else
  const size_t search = size + align - ALIGNMENT;
#endif
  tlsf_block_t* const block = search < BLOCK_SIZE_MAX ? block_locate_free(ctrl, search) : NULL;
  if (!block) return NULL;
  char* const payload = block_to_user(block);
  char* const user = (char*)(((uintptr_t)payload + align - 1) & ~(uintptr_t)(align - 1));
  block_prepare_used(ctrl, block, (size_t)(user - payload) + size);
  if (user != payload) *(size_t*)(user - BLOCK_HEADER_OVERHEAD) = (size_t)block | TLSF_BLOCK_FREE;
  return user;
}

#ifdef MEMOMAN_EXPERIMENT_SHARED_ALLOC
void* mm_malloc(mm_t ctrl, size_t bytes) {
  return alloc_aligned(ctrl, ALIGNMENT, bytes);
}

void* mm_memalign(mm_t ctrl, size_t align, size_t bytes) {
  if (align - 1 >= BLOCK_SIZE_MAX - 1 || (align & (align - 1))) return NULL;
  return alloc_aligned(ctrl, align < ALIGNMENT ? ALIGNMENT : align, bytes);
}
#endif

size_t mm_block_size(void* ptr) {
  if (!ptr) return 0;
  return user_size(user_to_block(ptr), ptr);
}

// *** sizes ***

size_t mm_size(void) { return sizeof(struct mm_allocator); }
size_t mm_align_size(void) { return ALIGNMENT; }
size_t mm_block_size_min(void) { return TLSF_MIN_BLOCK_SIZE; }
size_t mm_block_size_max(void) { return ALLOC_SIZE_MAX; }
size_t mm_pool_overhead(void) { return POOL_OVERHEAD; }
size_t mm_alloc_overhead(void) { return BLOCK_START_OFFSET; }

void mm_walk_pool(mm_pool_t pool, mm_walker walker, void* user) {
  if (!pool || !walker) return;
  for (tlsf_block_t* b = pool_first_block(pool); (uintptr_t)b < (uintptr_t)pool_epilogue(pool); b = block_next(b)) {
    walker(block_to_user(b), block_size(b), !block_is_free(b), user);
  }
}
