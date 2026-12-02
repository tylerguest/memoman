/* SPDX-License-Identifier: MIT */
/*
** Randomized operation fuzzer.
**
** Each seed creates a heap and runs OPS_PER_SEED random malloc / memalign /
** realloc / free / add_pool / remove_pool / reset operations. Every live allocation
** carries a byte pattern, so overlap, corruption, lost realloc data,
** misalignment and mm_validate failures are all caught. A failure prints the
** seed and op index; replay one seed with `fuzz_ops 0 <seed>`.
**
** Usage: fuzz_ops [seconds=10] [first_seed=1]
**   seconds > 0: run consecutive seeds until the time is up
**   seconds = 0: run first_seed only (replay)
*/
#define _POSIX_C_SOURCE 200112L
#include "memoman.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SLOTS 256
#define NPOOLS 6
#define OPS_PER_SEED 20000u
#define POOL_BYTES ((size_t)4 << 20)

typedef struct {
  uint8_t* p;
  size_t n;
  size_t align;
  uint8_t pat;
} slot_t;

static uint64_t rs;

static uint64_t rnd(void) {
  rs ^= rs << 13;
  rs ^= rs >> 7;
  rs ^= rs << 17;
  return rs;
}

static size_t rsize(void) {
  switch (rnd() % 8) {
    case 0: return rnd() % 24 + 1;                     /* below the minimum block */
    case 1: return rnd() % 256 + 1;                    /* small classes */
    case 2: return rnd() % 4096 + 1;
    case 3: return rnd() % 65536 + 1;
    case 4: return (rnd() % 64 + 1) * 8;               /* exact multiples */
    case 5: return (size_t)256 << (rnd() % 8);         /* class boundaries */
    case 6: return ((size_t)256 << (rnd() % 8)) - 1 - rnd() % 8;
    default: return rnd() % 300000 + 1;                /* large */
  }
}

static void fill(slot_t* s) { memset(s->p, s->pat, s->n); }

static int intact(const slot_t* s) {
  for (size_t i = 0; i < s->n; i++)
    if (s->p[i] != s->pat) return 0;
  return 1;
}

#define FAIL(msg) do { \
  printf("FAIL seed=%llu op=%zu: %s (replay: fuzz_ops 0 %llu)\n", \
         (unsigned long long)seed, op, msg, (unsigned long long)seed); \
  return 0; \
} while (0)

/* Runs one seed on `mem`; returns 1 on success. */
static int run_seed(uint64_t seed, uint8_t* mem, size_t* ops_done, size_t* null_returns) {
  size_t op = 0;
  rs = seed * 0x9E3779B97F4A7C15ull + 1;
  /* Pools stay within the configuration's largest block (MEMOMAN_MAX_BLOCK_LOG2). */
  const size_t pool_bytes = POOL_BYTES < mm_block_size_max() ? POOL_BYTES : mm_block_size_max();
  mm_t mm = mm_create_with_pool(mem, mm_size() + pool_bytes);
  if (!mm) FAIL("mm_create_with_pool failed");

  mm_pool_t extra[NPOOLS] = {0};
  slot_t sl[SLOTS];
  memset(sl, 0, sizeof(sl));

  for (op = 0; op < OPS_PER_SEED; op++) {
    slot_t* s = &sl[rnd() % SLOTS];
    unsigned k = (unsigned)(rnd() % 100);
    if (k < 3) { /* add or remove an extra pool */
      int i = (int)(rnd() % (NPOOLS - 1)) + 1;
      if (!extra[i]) {
        /* Any word-aligned start and any size: add_pool rounds (#4). */
        size_t off = mm_size() + POOL_BYTES * (size_t)i + sizeof(size_t) * (rnd() % 4);
        size_t sz = pool_bytes - 64 - (size_t)(rnd() % 512);
        extra[i] = mm_add_pool(mm, mem + off, sz);
        if (!extra[i]) FAIL("mm_add_pool failed");
      } else {
        /* Removal succeeds exactly when the pool has no live blocks. */
        int live = 0;
        for (int j = 0; j < SLOTS; j++) live |= sl[j].p && mm_get_pool_for_ptr(mm, sl[j].p) == extra[i];
        if (mm_remove_pool(mm, extra[i]) == live) FAIL("mm_remove_pool result disagrees with the pool's live blocks");
        if (!live) extra[i] = 0;
      }
    } else if (k == 3 && rnd() % 16 == 0) { /* drop everything at once */
      mm_reset(mm);
      memset(sl, 0, sizeof(sl));
    } else if (!s->p) {
      s->n = rsize();
      s->pat = (uint8_t)(rnd() | 1);
      if (k < 70) {
        s->align = 0;
        s->p = mm_malloc(mm, s->n);
      } else {
        s->align = (size_t)16 << (rnd() % 9);
        s->p = mm_memalign(mm, s->align, s->n);
      }
      if (!s->p) {
        (*null_returns)++;
        continue;
      }
      size_t want = s->align ? s->align : mm_align_size();
      if ((uintptr_t)s->p % want) FAIL("misaligned");
      if (mm_block_size(s->p) < s->n) FAIL("mm_block_size < requested size");
      fill(s);
    } else if (k < 60) {
      if (!intact(s)) FAIL("pattern corrupted before free");
      mm_free(mm, s->p);
      s->p = NULL;
    } else {
      if (!intact(s)) FAIL("pattern corrupted before realloc");
      size_t nn = rsize();
      uint8_t* q = mm_realloc(mm, s->p, nn);
      if (!q) {
        (*null_returns)++;
        continue;
      }
      size_t keep = nn < s->n ? nn : s->n;
      for (size_t i = 0; i < keep; i++)
        if (q[i] != s->pat) FAIL("realloc lost data");
      s->p = q;
      s->n = nn;
      s->align = 0;
      fill(s);
    }
    if ((op & 63) == 0 && !mm_validate(mm)) FAIL("mm_validate");
  }

  for (int i = 0; i < SLOTS; i++) {
    if (!sl[i].p) continue;
    if (!intact(&sl[i])) FAIL("pattern corrupted at teardown");
    mm_free(mm, sl[i].p);
  }
  if (!mm_validate(mm)) FAIL("mm_validate at teardown");
  for (int i = 1; i < NPOOLS; i++)
    if (extra[i] && !mm_remove_pool(mm, extra[i])) FAIL("mm_remove_pool of an empty pool refused");
  if (!mm_remove_pool(mm, mm_get_pool(mm)) || mm_get_pool(mm)) FAIL("mm_remove_pool of the empty main pool refused");
  mm_destroy(mm);
  *ops_done += op;
  return 1;
}

int main(int argc, char** argv) {
  unsigned secs = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 10;
  uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 10) : 1;

  size_t total = mm_size() + POOL_BYTES * NPOOLS;
  void* mem = NULL;
  if (posix_memalign(&mem, 4096, (total + 4095) & ~(size_t)4095) != 0) {
    puts("FAIL: could not allocate the fuzz arena");
    return 1;
  }

  size_t ops = 0, nulls = 0, seeds = 0;
  time_t end = time(NULL) + (time_t)secs;
  do {
    if (!run_seed(seed, (uint8_t*)mem, &ops, &nulls)) {
      free(mem);
      return 1;
    }
    seeds++;
    seed++;
  } while (secs > 0 && time(NULL) < end);

  free(mem);
  printf("OK seeds=%zu ops=%zu null_returns=%zu\n", seeds, ops, nulls);
  return 0;
}
