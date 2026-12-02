/* SPDX-License-Identifier: MIT */
/*
** Corruption injection for mm_validate / mm_validate_pool (REVIEW.md #32).
** Each case damages one invariant of a known heap, expects validation to fail,
** restores a snapshot and expects it to pass again. This pins what the
** validator must catch, so the mm_validate rewrite (#13) can be checked
** against it.
**
** Heap shape (one pool, control structure outside it):
**   [A used 256] [B free 64] [C used 64] [D free 64] [E used 64] [T free tail] [epilogue]
** Free-list checks sit behind the physical walk, so to reach them some cases
** forge free blocks ("fakes") inside A's payload, which the walk never visits.
*/
#include "test_framework.h"
#include "memoman_test_internal.h"

#include <stdint.h>

static _Alignas(16) unsigned char control_mem[sizeof(mm_allocator_t)];
static _Alignas(16) unsigned char pool_mem[4096];
static _Alignas(16) unsigned char control_saved[sizeof(mm_allocator_t)];
static _Alignas(16) unsigned char pool_saved[sizeof(pool_mem)];
static _Alignas(16) unsigned char outside[256]; /* not part of any pool */

static mm_allocator_t* ctrl;
static pool_t pool;
static tlsf_block_t *A, *B, *C, *D, *E, *T, *EPI;
static unsigned char* a_payload;

static tlsf_block_t* blk(void* user) { return (tlsf_block_t*)((char*)user - BLOCK_START_OFFSET); }
static size_t bsize(const tlsf_block_t* b) { return b->size & TLSF_SIZE_MASK; }
static tlsf_block_t* bnext(tlsf_block_t* b) { return (tlsf_block_t*)((char*)b + BLOCK_HEADER_OVERHEAD + bsize(b)); }
/* prev_phys lives in the word just before the size word. */
static tlsf_block_t** prev_slot(tlsf_block_t* b) { return (tlsf_block_t**)((char*)b - sizeof(tlsf_block_t*)); }
static tlsf_block_t* sentinel(void) { return &ctrl->block_null; }

static void bucket(size_t size, int* fl, int* sl) { mm_get_mapping_indices(size, fl, sl); }

static void list_push(tlsf_block_t* f, int fl, int sl) {
  tlsf_block_t* head = ctrl->blocks[fl][sl];
  f->next_free = head;
  f->prev_free = sentinel();
  head->prev_free = f;
  ctrl->blocks[fl][sl] = f;
  ctrl->sl_bitmap[fl] |= 1u << sl;
  ctrl->fl_bitmap |= 1u << fl;
}

static void list_unlink(tlsf_block_t* b) {
  int fl, sl;
  bucket(bsize(b), &fl, &sl);
  b->prev_free->next_free = b->next_free;
  b->next_free->prev_free = b->prev_free;
  if (ctrl->blocks[fl][sl] == b) ctrl->blocks[fl][sl] = b->next_free;
  if (ctrl->blocks[fl][sl] == sentinel()) {
    ctrl->sl_bitmap[fl] &= ~(1u << sl);
    if (!ctrl->sl_bitmap[fl]) ctrl->fl_bitmap &= ~(1u << fl);
  }
}

/* A fake free block of `size` at `at`, followed by a block header that points back to it. */
static tlsf_block_t* forge(unsigned char* at, size_t size) {
  tlsf_block_t* f = (tlsf_block_t*)at;
  f->size = size | TLSF_BLOCK_FREE;
  tlsf_block_t* n = bnext(f);
  n->size = 64 | TLSF_PREV_FREE;
  *prev_slot(n) = f;
  return f;
}

static int build(void) {
  ctrl = (mm_allocator_t*)mm_create(control_mem);
  if (!ctrl) return 0;
  pool = mm_add_pool((tlsf_t)ctrl, pool_mem, sizeof(pool_mem));
  if (!pool) return 0;
  void* a = (mm_malloc)((tlsf_t)ctrl, 256);
  void* b = (mm_malloc)((tlsf_t)ctrl, 64);
  void* c = (mm_malloc)((tlsf_t)ctrl, 64);
  void* d = (mm_malloc)((tlsf_t)ctrl, 64);
  void* e = (mm_malloc)((tlsf_t)ctrl, 64);
  if (!a || !b || !c || !d || !e) return 0;
  (mm_free)((tlsf_t)ctrl, b);
  (mm_free)((tlsf_t)ctrl, d);
  A = blk(a), B = blk(b), C = blk(c), D = blk(d), E = blk(e);
  T = bnext(E);
  EPI = bnext(T);
  a_payload = (unsigned char*)a;
  if (bnext(A) != B || bnext(B) != C || bnext(C) != D || bnext(D) != E) return 0;
  if (!(T->size & TLSF_BLOCK_FREE) || bsize(EPI) != 0) return 0;
  if (!(mm_validate)((tlsf_t)ctrl)) return 0;
  memcpy(control_saved, control_mem, sizeof(control_mem));
  memcpy(pool_saved, pool_mem, sizeof(pool_mem));
  return 1;
}

static void restore(void) {
  memcpy(control_mem, control_saved, sizeof(control_mem));
  memcpy(pool_mem, pool_saved, sizeof(pool_mem));
}

/* ---- Physical layout (caught by the pool walk) ---- */

static void c_epi_free(void) { EPI->size |= TLSF_BLOCK_FREE; }
static void c_epi_size(void) { EPI->size |= 64; }
static void c_epi_prev_free_cleared(void) { EPI->size &= ~TLSF_PREV_FREE; }
static void c_b_too_small(void) { B->size = ALIGNMENT | TLSF_BLOCK_FREE; }
static void c_a_size_grown(void) { A->size += 2 * ALIGNMENT; }
static void c_c_marked_free(void) { C->size |= TLSF_BLOCK_FREE; }
static void c_c_prev_free_cleared(void) { C->size &= ~TLSF_PREV_FREE; }
static void c_c_prev_ptr(void) { *prev_slot(C) = A; }
static void c_b_prev_free_set(void) { B->size |= TLSF_PREV_FREE; }
static void c_a_prev_free_set(void) { A->size |= TLSF_PREV_FREE; }
static void c_t_marked_used(void) { T->size &= ~TLSF_BLOCK_FREE; }
static void c_epi_prev_ptr(void) { *prev_slot(EPI) = E; }
static void c_t_size_past_end(void) { T->size += 64; }

/* ---- Control structure and free lists (pools intact) ---- */

static void c_total_size(void) { ctrl->total_pool_size += ALIGNMENT; }
MM_STATIC_ASSERT(FL_INDEX_COUNT < 32, fl_bitmap_has_spare_bits);
static void c_fl_bit_out_of_range(void) { ctrl->fl_bitmap |= 1u << 31; }
static void c_fl_bit_cleared(void) {
  int fl, sl;
  bucket(bsize(B), &fl, &sl);
  ctrl->fl_bitmap &= ~(1u << fl);
}
static void c_fl_bit_spurious(void) {
  for (int fl = 0; fl < FL_INDEX_COUNT; fl++)
    if (!ctrl->sl_bitmap[fl]) { ctrl->fl_bitmap |= 1u << fl; return; }
}
static void c_sl_bit_cleared(void) {
  int fl, sl;
  bucket(bsize(B), &fl, &sl);
  ctrl->sl_bitmap[fl] &= ~(1u << sl);
  if (!ctrl->sl_bitmap[fl]) ctrl->fl_bitmap &= ~(1u << fl);
}
static void c_sl_bit_spurious(void) {
  int fl, sl;
  bucket(bsize(B), &fl, &sl);
  sl = (sl + 1) % SL_INDEX_COUNT; /* neighbouring bucket, empty in this heap */
  ctrl->sl_bitmap[fl] |= 1u << sl;
  ctrl->fl_bitmap |= 1u << fl;
}
static void c_used_in_list(void) {
  B->size &= ~TLSF_BLOCK_FREE; /* physically consistent: C no longer sees a free predecessor */
  C->size &= ~TLSF_PREV_FREE;
}
/* B and D share a bucket; whichever order they are in, point B's back link somewhere else. */
static void c_prev_free_link(void) { B->prev_free = B->prev_free == D ? sentinel() : D; }
static void c_self_loop(void) { B->next_free = B; }
static void c_null_next(void) { B->next_free = NULL; }
static void c_null_head(void) {
  int fl, sl;
  bucket(bsize(T), &fl, &sl);
  ctrl->blocks[fl][sl] = NULL;
}
static void c_dropped_from_list(void) { list_unlink(D); }

static void push_fake(tlsf_block_t* f) {
  int fl, sl;
  bucket(bsize(f), &fl, &sl);
  list_push(f, fl, sl);
}
static void c_fake_extra(void) { push_fake(forge(a_payload + 16, 32)); }
static void c_fake_outside_pool(void) { push_fake(forge(outside + 16, 32)); }
static void c_fake_unaligned(void) {
  tlsf_block_t* f = forge(a_payload + 16, 32);
  push_fake(f);
  f->size = (32 + 4) | TLSF_BLOCK_FREE; /* 4 survives TLSF_SIZE_MASK */
}
static void c_fake_too_small(void) {
  tlsf_block_t* f = forge(a_payload + 16, 32);
  push_fake(f);
  f->size = (TLSF_MIN_BLOCK_SIZE - ALIGNMENT) | TLSF_BLOCK_FREE;
}
static void c_fake_wrong_bucket(void) {
  tlsf_block_t* f = forge(a_payload + 16, 32);
  int fl, sl;
  bucket(64, &fl, &sl);
  list_push(f, fl, sl);
}
static void c_fake_next_not_prev_free(void) {
  tlsf_block_t* f = forge(a_payload + 16, 32);
  push_fake(f);
  bnext(f)->size &= ~TLSF_PREV_FREE;
}
static void c_fake_next_prev_ptr(void) {
  tlsf_block_t* f = forge(a_payload + 16, 32);
  push_fake(f);
  *prev_slot(bnext(f)) = A;
}
static void c_fake_huge(void) {
  tlsf_block_t* f = forge(a_payload + 16, 32);
  push_fake(f);
  f->size = (SIZE_MAX & TLSF_SIZE_MASK & ~(size_t)(ALIGNMENT - 1)) | TLSF_BLOCK_FREE;
}
/* Same free bytes, one block more: B (64) replaced by two 32-byte fakes. */
static void c_split_count(void) {
  list_unlink(B);
  tlsf_block_t* f1 = forge(a_payload + 16, 32);
  tlsf_block_t* f2 = forge((unsigned char*)bnext(f1), 32);
  f2->size |= TLSF_PREV_FREE;
  push_fake(f2);
  push_fake(f1);
}
/* Same free bytes and block count, different buckets: B and D (64 each) replaced by 32 + 96. */
static void c_bucket_counts(void) {
  list_unlink(B);
  list_unlink(D);
  tlsf_block_t* f1 = forge(a_payload + 16, 32);
  tlsf_block_t* f2 = forge((unsigned char*)bnext(f1), 96);
  f2->size |= TLSF_PREV_FREE;
  push_fake(f2);
  push_fake(f1);
}

typedef struct {
  const char* name;
  void (*corrupt)(void);
} corruption_t;

static const corruption_t CASES[] = {
  {"epilogue marked free", c_epi_free},
  {"epilogue size nonzero", c_epi_size},
  {"epilogue lost PREV_FREE", c_epi_prev_free_cleared},
  {"epilogue prev pointer", c_epi_prev_ptr},
  {"block below minimum size", c_b_too_small},
  {"block size grown over neighbour", c_a_size_grown},
  {"tail size runs past the pool", c_t_size_past_end},
  {"two adjacent free blocks", c_c_marked_free},
  {"free block's successor lost PREV_FREE", c_c_prev_free_cleared},
  {"successor's prev pointer", c_c_prev_ptr},
  {"PREV_FREE set after a used block", c_b_prev_free_set},
  {"first block claims a free predecessor", c_a_prev_free_set},
  {"free tail marked used", c_t_marked_used},
  {"total_pool_size", c_total_size},
  {"FL bitmap out-of-range bit", c_fl_bit_out_of_range},
  {"FL bit cleared, SL bits set", c_fl_bit_cleared},
  {"FL bit set, SL bits clear", c_fl_bit_spurious},
  {"SL bit cleared, list not empty", c_sl_bit_cleared},
  {"SL bit set, list empty", c_sl_bit_spurious},
  {"used block in a free list", c_used_in_list},
  {"free-list prev link", c_prev_free_link},
  {"free-list self loop", c_self_loop},
  {"free-list NULL next", c_null_next},
  {"bucket head NULL", c_null_head},
  {"free block missing from its list", c_dropped_from_list},
  {"extra block in a free list", c_fake_extra},
  {"free-list block outside every pool", c_fake_outside_pool},
  {"free-list block size unaligned", c_fake_unaligned},
  {"free-list block below minimum", c_fake_too_small},
  {"free-list block in the wrong bucket", c_fake_wrong_bucket},
  {"free-list block's successor lost PREV_FREE", c_fake_next_not_prev_free},
  {"free-list block's successor prev pointer", c_fake_next_prev_ptr},
  {"free-list block with impossible size", c_fake_huge},
  {"block count differs, bytes equal", c_split_count},
  {"bucket counts differ, totals equal", c_bucket_counts},
};

static int test_baseline_valid(void) {
  ASSERT(build());
  ASSERT((mm_validate)((tlsf_t)ctrl));
  ASSERT(mm_validate_pool(pool));
  return 1;
}

static int test_each_corruption_detected(void) {
  int ok = 1;
  for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
    const corruption_t* c = &CASES[i];
    restore();
    c->corrupt();
    if ((mm_validate)((tlsf_t)ctrl)) {
      printf("  not detected: %s\n", c->name);
      ok = 0;
    }
    restore();
    if (!(mm_validate)((tlsf_t)ctrl)) {
      printf("  snapshot restore failed after: %s\n", c->name);
      return 0;
    }
  }
  return ok;
}

static int test_cleanup(void) {
  restore();
  (mm_destroy)((tlsf_t)ctrl);
  return 1;
}

int main(void) {
  TEST_SUITE_BEGIN("mm_validate corruption injection");
  RUN_TEST(test_baseline_valid);
  RUN_TEST(test_each_corruption_detected);
  RUN_TEST(test_cleanup);
  TEST_SUITE_END();
  TEST_MAIN_END();
}
