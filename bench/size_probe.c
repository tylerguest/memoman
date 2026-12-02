/* SPDX-License-Identifier: MIT */
/*
** Code-size probe: calls one allocator's init/alloc/free and nothing else.
** run.sh links it per allocator with --gc-sections; the allocator's size is
** this program's .text minus the same program linked with BENCH_NULL.
*/
#include "alloc_api.h"

#ifdef BENCH_NULL
static void* n_init(void* a, size_t n) {
  (void)n;
  return a;
}
static void* n_alloc(void* st, size_t s, size_t al) {
  (void)s;
  (void)al;
  return st;
}
static void n_free(void* st, void* p, size_t s, size_t al) {
  (void)st;
  (void)p;
  (void)s;
  (void)al;
}
static size_t n_overhead(void) { return 0; }
static const bench_alloc_t probe = {"null", "-", 1, n_overhead, n_init, n_alloc, n_free};
#define PROBE probe
#else
extern const bench_alloc_t BENCH_ADAPTER;
#define PROBE BENCH_ADAPTER
#endif

/* Conte's TLSF calls printf in its error paths; with a static libc (wasm32) that would add ~14 KB of stdio.
** No probe prints, so printf is a stub everywhere and the charts show allocator code. */
int printf(const char* fmt, ...) {
  (void)fmt;
  return 0;
}

static unsigned char arena[4096] __attribute__((aligned(64)));

int main(int argc, char** argv) {
  (void)argv;
  /* Volatile pointer to the table: the calls can't be resolved at compile time. */
  const bench_alloc_t* volatile a = &PROBE;
  void* st = a->init(arena, sizeof(arena));
  void* p = a->alloc(st, (size_t)argc * 24, 8);
  void* q = a->alloc(st, (size_t)argc * 100, 32);
  a->free(st, p, 24, 8);
  a->free(st, q, 100, 32);
  return p == q;
}
