/* SPDX-License-Identifier: MIT */
/*
** frame_loop: a game-style frame loop on one memoman heap.
**
** Each frame:
**   - persistent entities (64 B .. 1 KiB) spawn and despawn with random lifetimes,
**   - transient allocations (command buffers grown with realloc, 64-byte aligned
**     audio/SIMD buffers, small scratch objects) live only for the frame,
**   - at the end of the frame every transient allocation is released.
**
** Reports per-op latency, end-of-frame cleanup cost, fragmentation drift
** (heap shape at several frame counts) and payload integrity.
** Tracks REVIEW.md #21 (frame reset), #22 (WCET), #30 (fragmentation).
*/
#define _GNU_SOURCE
#include "ex_common.h"

#define ARENA_BYTES (4u * 1024u * 1024u)
#define FRAMES 10000u
#define MAX_ENTITIES 4096u
#define MAX_TRANSIENT 1024u
#define VALIDATE_EVERY 500u

typedef struct {
  uint8_t* p;
  size_t n;
  uint8_t pat;
  unsigned despawn_frame;
} entity_t;

typedef struct {
  uint8_t* p;
  size_t n;
  uint8_t pat;
} transient_t;

static uint8_t arena[ARENA_BYTES] __attribute__((aligned(64)));
static entity_t entities[MAX_ENTITIES];
static transient_t transients[MAX_TRANSIENT];

/* Share of mm_malloc results that are 16-byte aligned (REVIEW.md #5). */
static unsigned long long malloc_calls, malloc_align16;

static void count_align16(const void* p) {
  malloc_calls++;
  if (((uintptr_t)p & 15u) == 0) malloc_align16++;
}

static int check_bytes(const uint8_t* p, size_t n, uint8_t pat) {
  for (size_t i = 0; i < n; i++)
    if (p[i] != pat) return 0;
  return 1;
}

int main(void) {
  uint64_t rs = 0x2545F4914F6CDD1Dull;
  memset(arena, 0, sizeof(arena)); /* prefault: keep page faults out of the latency numbers */
  mm_t mm = mm_create_with_pool(arena, sizeof(arena));
  if (!mm) {
    printf("{\"example\":\"frame_loop\",\"error\":\"create_failed\"}\n");
    return 1;
  }
  mm_pool_t pool = mm_get_pool(mm);

  ex_lat_t lat_malloc, lat_free, lat_realloc, lat_memalign, lat_cleanup;
  ex_lat_init(&lat_malloc, 4000000);
  ex_lat_init(&lat_free, 4000000);
  ex_lat_init(&lat_realloc, 1000000);
  ex_lat_init(&lat_memalign, 1000000);
  ex_lat_init(&lat_cleanup, FRAMES);
  uint64_t timer_overhead = ex_timer_overhead();

  unsigned long long failures = 0, integrity_errors = 0, validate_errors = 0;
  unsigned long long realloc_calls = 0, realloc_in_place = 0;
  size_t live_entities = 0, peak_used = 0;
  ex_heap_t shape_100, shape_1000, shape_end;
  memset(&shape_100, 0, sizeof(shape_100));
  memset(&shape_1000, 0, sizeof(shape_1000));
  double t0 = ex_wall_s();

  for (unsigned frame = 1; frame <= FRAMES; frame++) {
    /* 1. Despawn expired entities, spawn new ones (target ~2000 live). */
    for (unsigned i = 0; i < MAX_ENTITIES; i++) {
      entity_t* e = &entities[i];
      if (e->p && e->despawn_frame <= frame) {
        if (!check_bytes(e->p, e->n, e->pat)) integrity_errors++;
        uint64_t a = ex_now();
        mm_free(mm, e->p);
        ex_lat_add(&lat_free, ex_now() - a);
        e->p = NULL;
        live_entities--;
      }
    }
    unsigned spawns = 20 + (unsigned)(ex_rand(&rs) % 40);
    for (unsigned k = 0; k < spawns && live_entities < 2000; k++) {
      entity_t* e = &entities[ex_rand(&rs) % MAX_ENTITIES];
      if (e->p) continue;
      e->n = 64 + (size_t)(ex_rand(&rs) % 961);
      e->pat = (uint8_t)(ex_rand(&rs) | 1);
      e->despawn_frame = frame + 1 + (unsigned)(ex_rand(&rs) % 300);
      uint64_t a = ex_now();
      e->p = (uint8_t*)mm_malloc(mm, e->n);
      ex_lat_add(&lat_malloc, ex_now() - a);
      if (!e->p) {
        failures++;
        continue;
      }
      count_align16(e->p);
      memset(e->p, e->pat, e->n);
      live_entities++;
    }

    /* 2. Transient per-frame allocations. */
    unsigned nt = 0;
    unsigned scratch = 200 + (unsigned)(ex_rand(&rs) % 400);
    for (unsigned k = 0; k < scratch && nt < MAX_TRANSIENT; k++) {
      transient_t* t = &transients[nt];
      unsigned kind = (unsigned)(ex_rand(&rs) % 100);
      t->pat = (uint8_t)(ex_rand(&rs) | 1);
      uint64_t a = ex_now();
      if (kind < 5) {
        t->n = 2048 + (size_t)(ex_rand(&rs) % 6144); /* audio / SIMD */
        t->p = (uint8_t*)mm_memalign(mm, 64, t->n);
        ex_lat_add(&lat_memalign, ex_now() - a);
        if (t->p && ((uintptr_t)t->p & 63u)) integrity_errors++;
      } else {
        t->n = 16 + (size_t)(ex_rand(&rs) % 496);
        t->p = (uint8_t*)mm_malloc(mm, t->n);
        ex_lat_add(&lat_malloc, ex_now() - a);
        if (t->p) count_align16(t->p);
      }
      if (!t->p) {
        failures++;
        continue;
      }
      memset(t->p, t->pat, t->n);
      nt++;
    }
    /* Command buffer grown by realloc through the frame. */
    if (nt < MAX_TRANSIENT) {
      transient_t* t = &transients[nt];
      t->n = 256;
      t->pat = 0xC3;
      t->p = (uint8_t*)mm_malloc(mm, t->n);
      if (t->p) {
        count_align16(t->p);
        memset(t->p, t->pat, t->n);
        unsigned grows = 1 + (unsigned)(ex_rand(&rs) % 5);
        for (unsigned g = 0; g < grows; g++) {
          size_t nn = t->n * 2;
          uint64_t a = ex_now();
          uint8_t* q = (uint8_t*)mm_realloc(mm, t->p, nn);
          ex_lat_add(&lat_realloc, ex_now() - a);
          realloc_calls++;
          if (!q) {
            failures++;
            break;
          }
          if (q == t->p) realloc_in_place++;
          if (!check_bytes(q, t->n, t->pat)) integrity_errors++;
          memset(q, t->pat, nn);
          t->p = q;
          t->n = nn;
        }
        nt++;
      } else {
        failures++;
      }
    }

    {
      ex_heap_t h = ex_heap_shape(pool);
      if (h.used_bytes > peak_used) peak_used = h.used_bytes;
    }

    /* 3. End of frame: release every transient allocation. */
    for (unsigned k = 0; k < nt; k++)
      if (!check_bytes(transients[k].p, transients[k].n, transients[k].pat)) integrity_errors++;
    uint64_t c0 = ex_now();
    for (unsigned k = 0; k < nt; k++) mm_free(mm, transients[k].p);
    ex_lat_add(&lat_cleanup, ex_now() - c0);

    if (frame % VALIDATE_EVERY == 0 && !mm_validate(mm)) validate_errors++;
    if (frame == 100) shape_100 = ex_heap_shape(pool);
    if (frame == 1000) shape_1000 = ex_heap_shape(pool);
  }
  double elapsed = ex_wall_s() - t0;
  shape_end = ex_heap_shape(pool);

  for (unsigned i = 0; i < MAX_ENTITIES; i++) {
    if (entities[i].p) {
      if (!check_bytes(entities[i].p, entities[i].n, entities[i].pat)) integrity_errors++;
      mm_free(mm, entities[i].p);
    }
  }
  if (!mm_validate(mm)) validate_errors++;
  ex_heap_t empty = ex_heap_shape(pool);

  printf("{\"example\":\"frame_loop\",\"frames\":%u,\"arena_bytes\":%u,\"elapsed_s\":%.3f,\"timer\":\"%s\",\"ticks_per_ns\":%.3f,\"timer_overhead\":%llu,",
    FRAMES, ARENA_BYTES, elapsed, EX_TIMER_UNIT, ex_ticks_per_ns(), (unsigned long long)timer_overhead);
  printf("\"alloc_failures\":%llu,\"integrity_errors\":%llu,\"validate_errors\":%llu,", failures, integrity_errors, validate_errors);
  printf("\"malloc_calls\":%llu,\"malloc_align16_pct\":%.1f,",
    malloc_calls, malloc_calls ? 100.0 * (double)malloc_align16 / (double)malloc_calls : 0.0);
  printf("\"realloc_calls\":%llu,\"realloc_in_place_pct\":%.1f,\"peak_used_bytes\":%zu,",
    realloc_calls, realloc_calls ? 100.0 * (double)realloc_in_place / (double)realloc_calls : 0.0, peak_used);
  ex_lat_json("malloc", &lat_malloc);
  printf(",");
  ex_lat_json("free", &lat_free);
  printf(",");
  ex_lat_json("realloc", &lat_realloc);
  printf(",");
  ex_lat_json("memalign64", &lat_memalign);
  printf(",");
  ex_lat_json("frame_cleanup", &lat_cleanup);
  printf(",\"shape\":{");
  const ex_heap_t* shapes[] = {&shape_100, &shape_1000, &shape_end};
  const char* names[] = {"frame_100", "frame_1000", "frame_end"};
  for (int i = 0; i < 3; i++) {
    const ex_heap_t* h = shapes[i];
    printf("%s\"%s\":{\"used_bytes\":%zu,\"free_bytes\":%zu,\"free_blocks\":%zu,\"largest_over_free\":%.4f}", i ? "," : "", names[i],
      h->used_bytes, h->free_bytes, h->free_blocks, h->free_bytes ? (double)h->largest_free / (double)h->free_bytes : 0.0);
  }
  printf("},\"empty_heap_free_blocks\":%zu}\n", empty.free_blocks);

  ex_lat_free(&lat_malloc);
  ex_lat_free(&lat_free);
  ex_lat_free(&lat_realloc);
  ex_lat_free(&lat_memalign);
  ex_lat_free(&lat_cleanup);
  mm_destroy(mm);
  return (integrity_errors || validate_errors) ? 1 : 0;
}
