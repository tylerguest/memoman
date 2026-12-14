/* SPDX-License-Identifier: MIT */
/*
** doc_store: an in-memory record store with mixed allocation patterns.
**
** Each record lives entirely on one memoman heap:
**   - a header struct,
**   - a string field grown by realloc to the exact new length (naive builders),
**   - an integer array grown by realloc with capacity doubling,
**   - an optional 64-byte aligned SIMD buffer (mm_memalign), replaced at random.
**
** Records are created, mutated and deleted at random. Every field carries
** deterministic content that is verified on growth, delete and at the end.
** Reports realloc in-place rate, malloc 16-byte alignment, the fragmentation
** cost of malloc vs memalign, heap shape and latency.
** Exercises aligned buffers, realloc growth, fragmentation, and payload integrity.
*/
#define _GNU_SOURCE
#include "ex_common.h"

#define ARENA_BYTES (16u * 1024u * 1024u)
#define MAX_RECORDS 4000u
#define OPS 500000u
#define VALIDATE_EVERY 20000u

typedef struct {
  uint32_t id;
  char* str;
  size_t str_len;
  uint32_t* arr;
  size_t arr_len;
  size_t arr_cap;
  float* simd;
  size_t simd_n; /* floats */
} record_t;

static uint8_t arena[ARENA_BYTES] __attribute__((aligned(64)));
static record_t* table[MAX_RECORDS];

static mm_t mm;
static ex_lat_t lat_malloc, lat_realloc, lat_free, lat_memalign;
static unsigned long long integrity_errors, alloc_failures;
static unsigned long long realloc_calls, realloc_in_place;
static unsigned long long memalign_calls, misaligned;
static unsigned long long malloc_calls, malloc_align16;
static mm_pool_t pool;

/*
** Fragmentation cost per call, sampled every SAMPLE_EVERY calls (a heap walk
** before and after, outside the timed region): free blocks created, and pool
** bytes consumed (free bytes lost) per byte requested.
*/
#define SAMPLE_EVERY 64u
typedef struct {
  unsigned long long samples;
  long long free_blocks_delta;
  unsigned long long requested, consumed;
} frag_cost_t;
static frag_cost_t malloc_cost, memalign_cost;

static int sample_due(unsigned long long calls) { return calls % SAMPLE_EVERY == 0; }

static void frag_cost_add(frag_cost_t* c, const ex_heap_t* before, size_t n) {
  ex_heap_t after = ex_heap_shape(pool);
  c->samples++;
  c->free_blocks_delta += (long long)after.free_blocks - (long long)before->free_blocks;
  c->requested += n;
  c->consumed += before->free_bytes - after.free_bytes;
}

static void frag_cost_json(const char* name, const frag_cost_t* c) {
  printf("\"%s\":{\"samples\":%llu,\"free_blocks_per_call\":%.3f,\"consumed_per_byte\":%.4f}", name, c->samples,
    c->samples ? (double)c->free_blocks_delta / (double)c->samples : 0.0,
    c->requested ? (double)c->consumed / (double)c->requested : 0.0);
}

static void* t_malloc(size_t n) {
  int sample = sample_due(++malloc_calls);
  ex_heap_t before;
  if (sample) before = ex_heap_shape(pool);
  uint64_t a = ex_now();
  void* p = mm_malloc(mm, n);
  ex_lat_add(&lat_malloc, ex_now() - a);
  if (!p) {
    alloc_failures++;
    return NULL;
  }
  if (((uintptr_t)p & 15u) == 0) malloc_align16++;
  if (sample) frag_cost_add(&malloc_cost, &before, n);
  return p;
}

static void* t_realloc(void* old, size_t n) {
  uint64_t a = ex_now();
  void* p = mm_realloc(mm, old, n);
  ex_lat_add(&lat_realloc, ex_now() - a);
  realloc_calls++;
  if (!p) alloc_failures++;
  else if (p == old) realloc_in_place++;
  return p;
}

static void t_free(void* p) {
  if (!p) return;
  uint64_t a = ex_now();
  mm_free(mm, p);
  ex_lat_add(&lat_free, ex_now() - a);
}

static void* t_memalign(size_t n) {
  int sample = sample_due(++memalign_calls);
  ex_heap_t before;
  if (sample) before = ex_heap_shape(pool);
  uint64_t a = ex_now();
  void* p = mm_memalign(mm, 64, n);
  ex_lat_add(&lat_memalign, ex_now() - a);
  if (!p) {
    alloc_failures++;
    return NULL;
  }
  if ((uintptr_t)p & 63u) misaligned++;
  if (sample) frag_cost_add(&memalign_cost, &before, n);
  return p;
}

static char str_byte(uint32_t id, size_t i) { return (char)('a' + (char)((id + i) % 26)); }
static uint32_t arr_val(uint32_t id, size_t i) { return id * 31u + (uint32_t)i; }

static int verify(const record_t* r) {
  for (size_t i = 0; i < r->str_len; i++)
    if (r->str[i] != str_byte(r->id, i)) return 0;
  for (size_t i = 0; i < r->arr_len; i++)
    if (r->arr[i] != arr_val(r->id, i)) return 0;
  for (size_t i = 0; i < r->simd_n; i++)
    if (r->simd[i] != (float)r->id) return 0;
  return 1;
}

static void delete_record(unsigned slot) {
  record_t* r = table[slot];
  if (!verify(r)) integrity_errors++;
  t_free(r->str);
  t_free(r->arr);
  t_free(r->simd);
  t_free(r);
  table[slot] = NULL;
}

static void create_record(unsigned slot, uint32_t id, uint64_t* rs) {
  record_t* r = (record_t*)t_malloc(sizeof(record_t));
  if (!r) return;
  memset(r, 0, sizeof(*r));
  r->id = id;
  size_t n = 8 + (size_t)(ex_rand(rs) % 57);
  r->str = (char*)t_malloc(n);
  r->arr = (uint32_t*)t_malloc(4 * sizeof(uint32_t));
  if (!r->str || !r->arr) {
    t_free(r->str);
    t_free(r->arr);
    t_free(r);
    return;
  }
  for (size_t i = 0; i < n; i++) r->str[i] = str_byte(id, i);
  r->str_len = n;
  r->arr_cap = 4;
  table[slot] = r;
}

static void append_string(record_t* r, uint64_t* rs) {
  size_t add = 1 + (size_t)(ex_rand(rs) % 64);
  if (r->str_len + add > 2048) return;
  char* q = (char*)t_realloc(r->str, r->str_len + add);
  if (!q) return;
  r->str = q;
  for (size_t i = 0; i < r->str_len; i++)
    if (q[i] != str_byte(r->id, i)) {
      integrity_errors++;
      break;
    }
  for (size_t i = r->str_len; i < r->str_len + add; i++) q[i] = str_byte(r->id, i);
  r->str_len += add;
}

static void push_array(record_t* r) {
  if (r->arr_len == r->arr_cap) {
    if (r->arr_cap >= 1024) return;
    uint32_t* q = (uint32_t*)t_realloc(r->arr, r->arr_cap * 2 * sizeof(uint32_t));
    if (!q) return;
    r->arr = q;
    r->arr_cap *= 2;
  }
  r->arr[r->arr_len] = arr_val(r->id, r->arr_len);
  r->arr_len++;
}

static void replace_simd(record_t* r, uint64_t* rs) {
  size_t n = (1 + (size_t)(ex_rand(rs) % 64)) * 16; /* 16..1024 floats (64 B..4 KiB) */
  for (size_t i = 0; i < r->simd_n; i++)
    if (r->simd[i] != (float)r->id) {
      integrity_errors++;
      break;
    }
  t_free(r->simd);
  r->simd = NULL;
  r->simd_n = 0;
  float* q = (float*)t_memalign(n * sizeof(float));
  if (!q) return;
  for (size_t i = 0; i < n; i++) q[i] = (float)r->id;
  r->simd = q;
  r->simd_n = n;
}

int main(void) {
  uint64_t rs = 0xA0761D6478BD642Full;
  memset(arena, 0, sizeof(arena)); /* prefault: keep page faults out of the latency numbers */
  mm = mm_create_with_pool(arena, sizeof(arena));
  if (!mm) {
    printf("{\"example\":\"doc_store\",\"error\":\"create_failed\"}\n");
    return 1;
  }
  pool = mm_get_pool(mm);
  ex_lat_init(&lat_malloc, OPS * 2);
  ex_lat_init(&lat_realloc, OPS);
  ex_lat_init(&lat_free, OPS * 2);
  ex_lat_init(&lat_memalign, OPS);
  uint64_t timer_overhead = ex_timer_overhead();

  unsigned long long validate_errors = 0;
  size_t peak_used = 0, live = 0, peak_live = 0;
  uint32_t next_id = 1;
  double t0 = ex_wall_s();

  for (unsigned op = 1; op <= OPS; op++) {
    unsigned slot = (unsigned)(ex_rand(&rs) % MAX_RECORDS);
    unsigned k = (unsigned)(ex_rand(&rs) % 100);
    record_t* r = table[slot];
    if (!r) {
      if (k < 60) {
        create_record(slot, next_id++, &rs);
        if (table[slot]) live++;
      }
    } else if (k < 30) {
      append_string(r, &rs);
    } else if (k < 55) {
      push_array(r);
    } else if (k < 65) {
      replace_simd(r, &rs);
    } else if (k < 72) {
      delete_record(slot);
      live--;
    }
    if (live > peak_live) peak_live = live;
    if (op % 5000 == 0) {
      ex_heap_t h = ex_heap_shape(pool);
      if (h.used_bytes > peak_used) peak_used = h.used_bytes;
    }
    if (op % VALIDATE_EVERY == 0 && !mm_validate(mm)) validate_errors++;
  }
  double elapsed = ex_wall_s() - t0;

  printf("{\"example\":\"doc_store\",\"arena_bytes\":%u,\"ops\":%u,\"elapsed_s\":%.3f,\"timer\":\"%s\",\"ticks_per_ns\":%.3f,\"timer_overhead\":%llu,",
    ARENA_BYTES, OPS, elapsed, EX_TIMER_UNIT, ex_ticks_per_ns(), (unsigned long long)timer_overhead);
  printf("\"live_records\":%zu,\"peak_live_records\":%zu,\"peak_used_bytes\":%zu,", live, peak_live, peak_used);
  printf("\"alloc_failures\":%llu,\"realloc_calls\":%llu,\"realloc_in_place_pct\":%.1f,",
    alloc_failures, realloc_calls, realloc_calls ? 100.0 * (double)realloc_in_place / (double)realloc_calls : 0.0);
  printf("\"malloc_calls\":%llu,\"malloc_align16_pct\":%.1f,\"memalign_calls\":%llu,\"memalign_misaligned\":%llu,",
    malloc_calls, malloc_calls ? 100.0 * (double)malloc_align16 / (double)malloc_calls : 0.0, memalign_calls, misaligned);
  frag_cost_json("malloc_cost", &malloc_cost);
  printf(",");
  frag_cost_json("memalign_cost", &memalign_cost);
  printf(",");
  ex_lat_json("malloc", &lat_malloc);
  printf(",");
  ex_lat_json("realloc", &lat_realloc);
  printf(",");
  ex_lat_json("free", &lat_free);
  printf(",");
  ex_lat_json("memalign64", &lat_memalign);
  printf(",");
  ex_heap_json("shape_end", pool);

  for (unsigned s = 0; s < MAX_RECORDS; s++)
    if (table[s]) delete_record(s);
  if (!mm_validate(mm)) validate_errors++;
  ex_heap_t empty = ex_heap_shape(pool);
  printf(",\"empty_heap_free_blocks\":%zu,\"integrity_errors\":%llu,\"validate_errors\":%llu}\n",
    empty.free_blocks, integrity_errors, validate_errors);

  ex_lat_free(&lat_malloc);
  ex_lat_free(&lat_realloc);
  ex_lat_free(&lat_free);
  ex_lat_free(&lat_memalign);
  mm_destroy(mm);
  return (integrity_errors || validate_errors) ? 1 : 0;
}
