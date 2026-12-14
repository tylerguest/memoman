/* SPDX-License-Identifier: MIT */
/*
** multi_heap: independent allocator instances, the standard TLSF usage pattern.
**
** Scenarios (each runs in an isolated child process with a timeout):
**   drop_arena  - an arena is unmapped without mm_destroy (normal for TLSF: the
**                 caller owns the memory), then another heap is created.
**   recreate    - an allocator is created twice on the same arena without
**                 mm_destroy, then a pool lookup is done for another pool.
**   threads_N   - N threads, each owning its own heap on its own arena, run
**                 create / random ops with payload checks / validate / destroy.
**
** Checks independent allocator instances and concurrent use. On the old registry-based allocator
** drop_arena crashed, recreate hung and threads_N>1 raced; each allocator now
** keeps its pool list in its own memory, so all of them must pass.
*/
#define _GNU_SOURCE
#include "ex_common.h"

#include <pthread.h>
#include <sys/mman.h>

#define ARENA_BYTES (256u * 1024u)
#define SLOTS 64
#define OPS_PER_ROUND 2000
#define THREAD_SECONDS 1.0

/* Failure bits, so the result says which check broke. */
#define FAIL_PAYLOAD 1   /* a live allocation's bytes changed */
#define FAIL_VALIDATE 2  /* mm_validate(heap) */
#define FAIL_POOL 4      /* mm_validate_pool(pool) */
#define FAIL_CREATE 8    /* mm_create_with_pool */

typedef struct {
  volatile uint64_t ops;
  volatile uint64_t rounds;
  volatile int fail_bits;
} shared_result_t;

static void* map_arena(size_t bytes) {
  void* p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}

/* --- drop_arena -------------------------------------------------------- */

static int scenario_drop_arena(void* unused) {
  (void)unused;
  void* a = map_arena(ARENA_BYTES);
  void* b = map_arena(ARENA_BYTES);
  if (!a || !b) return 10;

  mm_t ha = mm_create_with_pool(a, ARENA_BYTES);
  if (!ha || !mm_malloc(ha, 128)) return 11;

  /* Caller reclaims the arena without mm_destroy. */
  munmap(a, ARENA_BYTES);

  mm_t hb = mm_create_with_pool(b, ARENA_BYTES);
  if (!hb) return 12;
  void* p = mm_malloc(hb, 256);
  if (!p) return 13;
  memset(p, 0x5a, 256);
  mm_free(hb, p);
  if (!mm_validate(hb)) return 14;
  if (!mm_validate_pool(mm_get_pool(hb))) return 15;
  return 0;
}

/* --- recreate ---------------------------------------------------------- */

static int scenario_recreate(void* unused) {
  (void)unused;
  void* a = map_arena(ARENA_BYTES);
  void* b = map_arena(ARENA_BYTES);
  if (!a || !b) return 10;

  /* Re-initialising an arena in place, e.g. on a level/session restart. */
  mm_t h1 = mm_create_with_pool(a, ARENA_BYTES);
  if (!h1) return 11;
  mm_t h2 = mm_create_with_pool(a, ARENA_BYTES);
  if (!h2) return 12;

  mm_t hb = mm_create_with_pool(b, ARENA_BYTES);
  if (!hb) return 13;
  mm_pool_t pb = mm_get_pool(hb);
  mm_destroy(hb);

  /* A pool handle of a heap that was destroyed. */
  (void)mm_validate_pool(pb);

  void* p = mm_malloc(h2, 512);
  if (!p) return 14;
  mm_free(h2, p);
  if (!mm_validate(h2)) return 15;
  return 0;
}

/* --- threads_N --------------------------------------------------------- */

typedef struct {
  uint64_t seed;
  double deadline;
  shared_result_t* out;
} thread_arg_t;

typedef struct {
  uint8_t* p;
  size_t n;
  uint8_t pat;
} slot_t;

static int check_slot(const slot_t* s) {
  for (size_t i = 0; i < s->n; i++)
    if (s->p[i] != s->pat) return 0;
  return 1;
}

static void* thread_main(void* argp) {
  thread_arg_t* arg = (thread_arg_t*)argp;
  uint64_t rs = arg->seed;
  uint64_t ops = 0, rounds = 0;

  while (ex_wall_s() < arg->deadline) {
    uint8_t* arena = (uint8_t*)aligned_alloc(16, ARENA_BYTES);
    if (!arena) break;
    mm_t mm = mm_create_with_pool(arena, ARENA_BYTES);
    if (!mm) {
      __atomic_or_fetch(&arg->out->fail_bits, FAIL_CREATE, __ATOMIC_RELAXED);
      free(arena);
      break;
    }

    slot_t slots[SLOTS];
    memset(slots, 0, sizeof(slots));
    for (int op = 0; op < OPS_PER_ROUND; op++, ops++) {
      slot_t* s = &slots[ex_rand(&rs) % SLOTS];
      if (s->p) {
        if (!check_slot(s)) __atomic_or_fetch(&arg->out->fail_bits, FAIL_PAYLOAD, __ATOMIC_RELAXED);
        mm_free(mm, s->p);
        s->p = NULL;
      } else {
        s->n = (size_t)(ex_rand(&rs) % 2048) + 1;
        s->pat = (uint8_t)(ex_rand(&rs) | 1);
        s->p = (uint8_t*)mm_malloc(mm, s->n);
        if (s->p) memset(s->p, s->pat, s->n);
      }
    }
    for (int i = 0; i < SLOTS; i++) {
      if (slots[i].p) {
        if (!check_slot(&slots[i])) __atomic_or_fetch(&arg->out->fail_bits, FAIL_PAYLOAD, __ATOMIC_RELAXED);
        mm_free(mm, slots[i].p);
      }
    }
      if (!mm_validate(mm)) __atomic_or_fetch(&arg->out->fail_bits, FAIL_VALIDATE, __ATOMIC_RELAXED);
    if (!mm_validate_pool(mm_get_pool(mm))) __atomic_or_fetch(&arg->out->fail_bits, FAIL_POOL, __ATOMIC_RELAXED);
    mm_destroy(mm);
    free(arena);
    rounds++;
  }
  __atomic_add_fetch(&arg->out->ops, ops, __ATOMIC_RELAXED);
  __atomic_add_fetch(&arg->out->rounds, rounds, __ATOMIC_RELAXED);
  return NULL;
}

typedef struct {
  int threads;
  shared_result_t* out;
} threads_cfg_t;

static int scenario_threads(void* cfgp) {
  threads_cfg_t* cfg = (threads_cfg_t*)cfgp;
  pthread_t tid[64];
  thread_arg_t args[64];
  double deadline = ex_wall_s() + THREAD_SECONDS;
  for (int i = 0; i < cfg->threads; i++) {
    args[i].seed = 0x9E3779B97F4A7C15ull * (uint64_t)(i + 1);
    args[i].deadline = deadline;
    args[i].out = cfg->out;
    if (pthread_create(&tid[i], NULL, thread_main, &args[i]) != 0) return 20;
  }
  for (int i = 0; i < cfg->threads; i++) pthread_join(tid[i], NULL);
  return cfg->out->fail_bits ? 20 + cfg->out->fail_bits : 0;
}

int main(void) {
  char drop_status[32], recreate_status[32];
  ex_run_isolated(scenario_drop_arena, NULL, 5, drop_status, sizeof(drop_status));
  ex_run_isolated(scenario_recreate, NULL, 5, recreate_status, sizeof(recreate_status));

  static const int counts[] = {1, 2, 4, 8};
  enum { NCOUNTS = sizeof(counts) / sizeof(counts[0]) };
  char thread_status[NCOUNTS][32];
  shared_result_t results[NCOUNTS];

  shared_result_t* shared = mmap(NULL, sizeof(shared_result_t) * NCOUNTS, PROT_READ | PROT_WRITE,
    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (shared == MAP_FAILED) {
    fprintf(stderr, "mmap failed\n");
    return 1;
  }
  memset(shared, 0, sizeof(shared_result_t) * NCOUNTS);

  for (int i = 0; i < NCOUNTS; i++) {
    threads_cfg_t cfg = {counts[i], &shared[i]};
    ex_run_isolated(scenario_threads, &cfg, (unsigned)THREAD_SECONDS + 10, thread_status[i], sizeof(thread_status[i]));
    results[i] = shared[i];
  }

  int all_ok = !strcmp(drop_status, "ok") && !strcmp(recreate_status, "ok");
  printf("{\"example\":\"multi_heap\",\"drop_arena\":\"%s\",\"recreate\":\"%s\",\"threads\":[", drop_status, recreate_status);
  for (int i = 0; i < NCOUNTS; i++) {
    if (strcmp(thread_status[i], "ok")) all_ok = 0;
    int fb = results[i].fail_bits;
    char checks[96] = "";
    if (fb & FAIL_PAYLOAD) strcat(checks, ",\"payload\"");
    if (fb & FAIL_VALIDATE) strcat(checks, ",\"validate\"");
    if (fb & FAIL_POOL) strcat(checks, ",\"validate_pool\"");
    if (fb & FAIL_CREATE) strcat(checks, ",\"create\"");
    printf("%s{\"n\":%d,\"status\":\"%s\",\"failed_checks\":[%s],\"ops_per_s\":%.0f,\"heap_rounds\":%llu}",
      i ? "," : "", counts[i], thread_status[i], checks[0] ? checks + 1 : "",
      (double)results[i].ops / THREAD_SECONDS, (unsigned long long)results[i].rounds);
  }
  printf("],\"all_ok\":%s}\n", all_ok ? "true" : "false");
  munmap(shared, sizeof(shared_result_t) * NCOUNTS);
  return 0;
}
