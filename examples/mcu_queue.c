/* SPDX-License-Identifier: MIT */
/*
** mcu_queue: a small-RAM embedded workload on a 64 KiB arena.
**
** A producer (think: receive ISR) allocates packet buffers, mostly small; a
** consumer (think: protocol task) frees them in FIFO order with a varying lag,
** so the queue depth swings between idle and bursts. A few long-lived
** "connection" buffers pin memory in between, which is what fragments small
** heaps in practice.
**
** Built with the small layout (Makefile: MEMOMAN_MAX_BLOCK_LOG2=16, MEMOMAN_SL_LOG2=4), as a microcontroller
** heap would be.
**
** Reports control structure overhead, usable bytes, packet allocation failure
** causes, latency, and heap shape. Tracks REVIEW.md #6, #20, and #30.
*/
#define _GNU_SOURCE
#include "ex_common.h"

#define ARENA_BYTES (64u * 1024u)
#define QUEUE_CAP 512u
#define CONN_SLOTS 12u
#define OPS 2000000u
#define WORKLOAD_SEED UINT64_C(0xD1B54A32D192ED03)
#define VALIDATE_EVERY 10000u

typedef struct {
  uint8_t* p;
  uint16_t n;
  uint8_t pat;
} buf_t;

static uint8_t arena[ARENA_BYTES] __attribute__((aligned(16)));
static buf_t queue[QUEUE_CAP];
static buf_t conns[CONN_SLOTS];

static int check_buf(const buf_t* b) {
  for (uint16_t i = 0; i < b->n; i++)
    if (b->p[i] != b->pat) return 0;
  return 1;
}

static size_t packet_size(uint64_t* rs) {
  unsigned k = (unsigned)(ex_rand(rs) % 100);
  if (k < 70) return 16 + (size_t)(ex_rand(rs) % 49);   /* 16..64: acks, control */
  if (k < 95) return 65 + (size_t)(ex_rand(rs) % 192);  /* 65..256: typical payload */
  return 512 + (size_t)(ex_rand(rs) % 1025);            /* 512..1536: MTU-sized frame */
}

/* Largest single allocation a fresh heap can satisfy. */
static size_t usable_bytes(void) {
  static uint8_t probe_arena[ARENA_BYTES] __attribute__((aligned(16)));
  mm_t mm = mm_create_with_pool(probe_arena, sizeof(probe_arena));
  if (!mm) return 0;
  size_t lo = 0, hi = ARENA_BYTES;
  while (lo < hi) {
    size_t mid = lo + (hi - lo + 1) / 2;
    void* p = mm_malloc(mm, mid);
    if (p) {
      mm_free(mm, p);
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  mm_destroy(mm);
  return lo;
}

int main(void) {
  uint64_t rs = WORKLOAD_SEED;
  size_t usable = usable_bytes();

  memset(arena, 0, sizeof(arena)); /* prefault: keep page faults out of the latency numbers */
  mm_t mm = mm_create_with_pool(arena, sizeof(arena));
  if (!mm) {
    printf("{\"example\":\"mcu_queue\",\"error\":\"create_failed\",\"control_bytes\":%zu}\n", mm_size());
    return 1;
  }
  mm_pool_t pool = mm_get_pool(mm);
  const size_t alignment = mm_align_size();
  const size_t overhead = mm_alloc_overhead();
  const size_t minimum = mm_block_size_min();

  ex_lat_t lat_malloc, lat_free;
  ex_lat_init(&lat_malloc, OPS);
  ex_lat_init(&lat_free, OPS);
  uint64_t timer_overhead = ex_timer_overhead();

  unsigned head = 0, tail = 0, depth = 0, peak_depth = 0;
  unsigned long long attempts = 0, fail_capacity = 0, fail_fragmentation = 0, fail_fit = 0;
  unsigned long long integrity_errors = 0, validate_errors = 0;
  size_t peak_used = 0;
  /* Target queue depth follows bursts: idle, ramp, burst, drain. */
  unsigned target = 32;

  for (unsigned op = 1; op <= OPS; op++) {
    if (op % 5000 == 0) target = (unsigned)(ex_rand(&rs) % QUEUE_CAP);

    /* Occasionally replace a long-lived connection buffer. */
    if (ex_rand(&rs) % 1000 == 0) {
      buf_t* c = &conns[ex_rand(&rs) % CONN_SLOTS];
      if (c->p) {
        if (!check_buf(c)) integrity_errors++;
        mm_free(mm, c->p);
        c->p = NULL;
      }
      c->n = (uint16_t)(128 + ex_rand(&rs) % 1921);
      c->pat = (uint8_t)(ex_rand(&rs) | 1);
      c->p = (uint8_t*)mm_malloc(mm, c->n);
      if (c->p) memset(c->p, c->pat, c->n);
    }

    int produce = depth < target ? (ex_rand(&rs) % 4 != 0) : (ex_rand(&rs) % 4 == 0);
    if (produce && depth < QUEUE_CAP) {
      size_t n = packet_size(&rs);
      attempts++;
      uint64_t a = ex_now();
      uint8_t* p = (uint8_t*)mm_malloc(mm, n);
      ex_lat_add(&lat_malloc, ex_now() - a);
      if (!p) {
        /* Requests in this workload are valid, bounded sizes. Blocks occupy
         * an aligned span including the allocation header. */
        const size_t rounded = ((n + overhead + alignment - 1) & ~(alignment - 1)) - overhead;
        const size_t needed = rounded < minimum ? minimum : rounded;
        ex_heap_t h = ex_heap_shape(pool);
        if (h.largest_free >= needed) fail_fit++;
        else if (h.free_bytes < needed) fail_capacity++;
        else fail_fragmentation++;
        continue;
      }
      buf_t* b = &queue[head];
      b->p = p;
      b->n = (uint16_t)n;
      b->pat = (uint8_t)(ex_rand(&rs) | 1);
      memset(p, b->pat, n);
      head = (head + 1) % QUEUE_CAP;
      depth++;
      if (depth > peak_depth) peak_depth = depth;
    } else if (depth > 0) {
      buf_t* b = &queue[tail];
      if (!check_buf(b)) integrity_errors++;
      uint64_t a = ex_now();
      mm_free(mm, b->p);
      ex_lat_add(&lat_free, ex_now() - a);
      b->p = NULL;
      tail = (tail + 1) % QUEUE_CAP;
      depth--;
    }

    if (op % 1000 == 0) {
      ex_heap_t h = ex_heap_shape(pool);
      if (h.used_bytes > peak_used) peak_used = h.used_bytes;
    }
    if (op % VALIDATE_EVERY == 0 && !mm_validate(mm)) validate_errors++;
  }

  printf("{\"example\":\"mcu_queue\",\"arena_bytes\":%u,\"control_bytes\":%zu,\"control_pct\":%.1f,"
         "\"usable_bytes\":%zu,\"usable_pct\":%.1f,\"timer\":\"%s\",\"ticks_per_ns\":%.3f,\"timer_overhead\":%llu,",
    ARENA_BYTES, mm_size(), 100.0 * (double)mm_size() / ARENA_BYTES, usable, 100.0 * (double)usable / ARENA_BYTES,
    EX_TIMER_UNIT, ex_ticks_per_ns(), (unsigned long long)timer_overhead);
  printf("\"seed\":\"0x%016llx\",\"operations\":%u,", (unsigned long long)WORKLOAD_SEED, OPS);
  /* Keep the combined counter for comparisons against older run data. */
  const unsigned long long no_fit = fail_capacity + fail_fragmentation;
  printf("\"alloc_attempts\":%llu,\"fail_capacity\":%llu,\"fail_fragmentation\":%llu,"
         "\"fail_out_of_memory\":%llu,\"fail_block_existed\":%llu,\"fail_pct\":%.2f,"
         "\"peak_queue_depth\":%u,\"peak_used_bytes\":%zu,\"integrity_errors\":%llu,\"validate_errors\":%llu,",
    attempts, fail_capacity, fail_fragmentation, no_fit, fail_fit,
    attempts ? 100.0 * (double)(no_fit + fail_fit) / (double)attempts : 0.0,
    peak_depth, peak_used, integrity_errors, validate_errors);
  ex_lat_json("malloc", &lat_malloc);
  printf(",");
  ex_lat_json("free", &lat_free);
  printf(",");
  ex_heap_json("shape_end", pool);
  printf("}\n");

  ex_lat_free(&lat_malloc);
  ex_lat_free(&lat_free);
  mm_destroy(mm);
  return (integrity_errors || validate_errors) ? 1 : 0;
}
