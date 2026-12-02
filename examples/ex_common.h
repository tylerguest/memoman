/* SPDX-License-Identifier: MIT */
/*
** Shared helpers for the baseline example programs.
**
** Each example prints exactly one JSON object on the last line of stdout, so
** scripts/run_examples.sh can collect results per commit and diff them.
** Only the public memoman API is used.
*/
#ifndef MEMOMAN_EX_COMMON_H
#define MEMOMAN_EX_COMMON_H

#include "memoman.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define EX_TIMER_UNIT "tsc_ticks"
static inline uint64_t ex_now(void) { return __rdtsc(); }
#else
#define EX_TIMER_UNIT "ns"
static inline uint64_t ex_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
#endif

static inline double ex_wall_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Timer ticks per nanosecond (calibrated over ~50 ms); 1.0 when the timer is ns already. */
static inline double ex_ticks_per_ns(void) {
#if defined(__x86_64__) || defined(__i386__)
  double w0 = ex_wall_s();
  uint64_t t0 = ex_now();
  while (ex_wall_s() - w0 < 0.05) {
  }
  double w1 = ex_wall_s();
  uint64_t t1 = ex_now();
  return (double)(t1 - t0) / ((w1 - w0) * 1e9);
#else
  return 1.0;
#endif
}

/* xorshift64: deterministic per seed. */
static inline uint64_t ex_rand(uint64_t* s) {
  uint64_t x = *s;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return *s = x;
}

/* Latency samples: fixed-capacity buffer; percentiles computed at the end. */
typedef struct {
  uint64_t* v;
  size_t n;
  size_t cap;
  uint64_t max;
} ex_lat_t;

static inline void ex_lat_init(ex_lat_t* l, size_t cap) {
  l->v = (uint64_t*)malloc(cap * sizeof(uint64_t));
  l->n = 0;
  l->cap = l->v ? cap : 0;
  l->max = 0;
}

static inline void ex_lat_add(ex_lat_t* l, uint64_t d) {
  if (d > l->max) l->max = d;
  if (l->n < l->cap) l->v[l->n++] = d;
}

static int ex_cmp_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return (x > y) - (x < y);
}

/* Prints `"name":{"p50":..,"p99":..,"p999":..,"max":..,"n":..}`. Sorts in place. */
static inline void ex_lat_json(const char* name, ex_lat_t* l) {
  if (l->n == 0) {
    printf("\"%s\":null", name);
    return;
  }
  qsort(l->v, l->n, sizeof(uint64_t), ex_cmp_u64);
  printf("\"%s\":{\"p50\":%llu,\"p99\":%llu,\"p999\":%llu,\"max\":%llu,\"n\":%zu}", name,
    (unsigned long long)l->v[l->n / 2],
    (unsigned long long)l->v[(l->n * 99) / 100],
    (unsigned long long)l->v[(l->n * 999) / 1000],
    (unsigned long long)l->max, l->n);
}

static inline void ex_lat_free(ex_lat_t* l) { free(l->v); l->v = NULL; l->n = l->cap = 0; }

/* Timer overhead: two back-to-back reads, median of many. */
static inline uint64_t ex_timer_overhead(void) {
  ex_lat_t l;
  ex_lat_init(&l, 10001);
  for (int i = 0; i < 10001; i++) {
    uint64_t a = ex_now();
    uint64_t b = ex_now();
    ex_lat_add(&l, b - a);
  }
  qsort(l.v, l.n, sizeof(uint64_t), ex_cmp_u64);
  uint64_t med = l.n ? l.v[l.n / 2] : 0;
  ex_lat_free(&l);
  return med;
}

/* Heap shape of one pool via mm_walk_pool. */
typedef struct {
  size_t free_bytes;
  size_t used_bytes;
  size_t free_blocks;
  size_t used_blocks;
  size_t largest_free;
} ex_heap_t;

static void ex_heap_walker(void* ptr, size_t size, int used, void* user) {
  ex_heap_t* h = (ex_heap_t*)user;
  (void)ptr;
  if (used) {
    h->used_bytes += size;
    h->used_blocks++;
  } else {
    h->free_bytes += size;
    h->free_blocks++;
    if (size > h->largest_free) h->largest_free = size;
  }
}

static inline ex_heap_t ex_heap_shape(mm_pool_t pool) {
  ex_heap_t h;
  memset(&h, 0, sizeof(h));
  mm_walk_pool(pool, ex_heap_walker, &h);
  return h;
}

/* Prints `"name":{...}` describing the pool's heap shape. */
static inline void ex_heap_json(const char* name, mm_pool_t pool) {
  ex_heap_t h = ex_heap_shape(pool);
  printf("\"%s\":{\"free_bytes\":%zu,\"used_bytes\":%zu,\"free_blocks\":%zu,\"used_blocks\":%zu,"
         "\"largest_free\":%zu,\"largest_over_free\":%.4f}",
    name, h.free_bytes, h.used_bytes, h.free_blocks, h.used_blocks, h.largest_free,
    h.free_bytes ? (double)h.largest_free / (double)h.free_bytes : 0.0);
}

/*
** Runs `fn(arg)` in a child process with a timeout, so a scenario that
** crashes or hangs on today's allocator is reported instead of killing the
** example. The child's return value is its exit status (0 = ok).
** Writes a short status string ("ok", "fail:N", "crash:SIGSEGV", "timeout").
*/
static inline void ex_run_isolated(int (*fn)(void*), void* arg, unsigned timeout_s, char* status, size_t status_len) {
  fflush(stdout);
  fflush(stderr);
  pid_t pid = fork();
  if (pid < 0) {
    snprintf(status, status_len, "fork_failed");
    return;
  }
  if (pid == 0) {
    alarm(timeout_s);
    int rc = fn(arg);
    fflush(stdout);
    _exit(rc & 0x7f);
  }
  int ws = 0;
  if (waitpid(pid, &ws, 0) < 0) {
    snprintf(status, status_len, "wait_failed");
  } else if (WIFEXITED(ws)) {
    if (WEXITSTATUS(ws) == 0) snprintf(status, status_len, "ok");
    else snprintf(status, status_len, "fail:%d", WEXITSTATUS(ws));
  } else if (WIFSIGNALED(ws)) {
    int sig = WTERMSIG(ws);
    if (sig == SIGALRM) snprintf(status, status_len, "timeout");
    else if (sig == SIGSEGV) snprintf(status, status_len, "crash:SIGSEGV");
    else if (sig == SIGBUS) snprintf(status, status_len, "crash:SIGBUS");
    else if (sig == SIGABRT) snprintf(status, status_len, "crash:SIGABRT");
    else snprintf(status, status_len, "crash:signal%d", sig);
  } else {
    snprintf(status, status_len, "unknown");
  }
}

#endif
