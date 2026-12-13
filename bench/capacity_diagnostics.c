/* SPDX-License-Identifier: MIT */
/* Equal total budget fill and fragmentation probes. No timing is involved. */
#include "alloc_api.h"

#include <stdint.h>
#include <stdio.h>

extern const bench_alloc_t bench_memoman, bench_rlsf, bench_tlsf, bench_o1heap;

enum { BUDGET = 70 * 1024, SLOT_LIMIT = BUDGET, FRAG_SLOTS = 48, FRAG_SIZE = 1024 };
static _Alignas(64) unsigned char arena[BUDGET];
static void* slots[SLOT_LIMIT];

static size_t arena_bytes(const bench_alloc_t* a) {
  /* rlsf keeps its control outside the arena. Other adapters charge it internally. */
  return a == &bench_rlsf ? BUDGET - a->overhead() : BUDGET;
}

static int pointer_ok(const bench_alloc_t* a, void* p, size_t size, size_t align) {
  const uintptr_t start = (uintptr_t)arena;
  const uintptr_t address = (uintptr_t)p;
  const uintptr_t end = start + arena_bytes(a);
  return address >= start && address <= end && size <= end - address &&
    (address % align == 0);
}

static void emit_prefix(const bench_alloc_t* a, const char* scenario) {
  printf("{\"benchmark\":\"capacity_diagnostics\",\"schema_version\":1,"
         "\"allocator\":\"%s\",\"version\":\"%s\",\"scenario\":\"%s\","
         "\"budget_bytes\":%u,\"arena_bytes\":%zu,\"control_bytes\":%zu",
         a->name, a->version, scenario, BUDGET, arena_bytes(a), a->overhead());
}

static int run_fill(const bench_alloc_t* a, size_t request, size_t align) {
  void* state = a->init(arena, arena_bytes(a));
  if (!state) return 0;
  size_t count = 0;
  while (count < SLOT_LIMIT) {
    void* pointer = a->alloc(state, request, align);
    if (!pointer) break;
    if (!pointer_ok(a, pointer, request, align)) return 0;
    slots[count++] = pointer;
  }
  if (count == SLOT_LIMIT) return 0;
  for (size_t i = 0; i < count; ++i) a->free(state, slots[i], request, align);

  emit_prefix(a, "uniform_fill");
  printf(",\"request_bytes\":%zu,\"alignment\":%zu,\"successful_allocations\":%zu,"
         "\"live_payload_bytes\":%zu,\"budget_bytes_per_allocation\":",
         request, align, count, request * count);
  if (count) printf("%.3f", (double)BUDGET / count);
  else printf("null");
  puts("}");
  return 1;
}

typedef enum { ALTERNATING, CLUSTERED, RECOVERED } release_pattern_t;

static int run_fragmented(const bench_alloc_t* a, release_pattern_t pattern, size_t probe, size_t align) {
  void* state = a->init(arena, arena_bytes(a));
  if (!state) return 0;
  for (size_t i = 0; i < FRAG_SLOTS; ++i) {
    slots[i] = a->alloc(state, FRAG_SIZE, 16);
    if (!slots[i] || !pointer_ok(a, slots[i], FRAG_SIZE, 16)) return 0;
  }
  for (size_t i = 0; i < FRAG_SLOTS; ++i) {
    const int release = pattern == RECOVERED ||
      (pattern == ALTERNATING ? i % 2 == 0 : i >= FRAG_SLOTS / 2);
    if (release) {
      a->free(state, slots[i], FRAG_SIZE, 16);
      slots[i] = NULL;
    }
  }

  /* Rebuild before every probe so its result cannot depend on earlier probes. */
  void* pointer = a->alloc(state, probe, align);
  if (pointer) {
    if (!pointer_ok(a, pointer, probe, align)) return 0;
    a->free(state, pointer, probe, align);
  }
  for (size_t i = 0; i < FRAG_SLOTS; ++i)
    if (slots[i]) a->free(state, slots[i], FRAG_SIZE, 16);

  const char* name = pattern == ALTERNATING ? "alternating_release" :
    (pattern == CLUSTERED ? "clustered_release" : "fully_recovered");
  emit_prefix(a, name);
  printf(",\"setup_request_bytes\":%u,\"setup_allocations\":%u,"
         "\"retained_payload_bytes\":%u,\"probe_bytes\":%zu,\"alignment\":%zu,\"probe_succeeded\":%s}\n",
         FRAG_SIZE, FRAG_SLOTS, pattern == RECOVERED ? 0u : FRAG_SIZE * FRAG_SLOTS / 2u,
         probe, align, pointer ? "true" : "false");
  return 1;
}

int main(void) {
  const bench_alloc_t* allocators[] = {&bench_memoman, &bench_rlsf, &bench_tlsf, &bench_o1heap};
  const size_t fill_sizes[] = {
    1, 8, 15, 16, 17, 23, 24, 25, 31, 32, 33, 47, 48, 49, 63, 64, 65,
    127, 128, 129, 255, 256, 257, 511, 512, 513, 1023, 1024, 1025, 2047, 2048, 2049, 4095, 4096, 4097
  };
  const size_t probe_sizes[] = {
    1024, 2048, 4096, 8192, 12288, 16384, 18432, 20480, 22528, 24576,
    28672, 32768, 36864, 40960, 45056, 49152, 53248, 57344, 61440, 65536, 69632
  };
  const size_t alignments[] = {8, 16, 32};
  for (size_t i = 0; i < sizeof(allocators) / sizeof(*allocators); ++i) {
    const bench_alloc_t* a = allocators[i];
    for (size_t j = 0; j < sizeof(alignments) / sizeof(*alignments); ++j) {
      const size_t align = alignments[j];
      if (align > 16 && !a->honors_align) continue;
      for (size_t k = 0; k < sizeof(fill_sizes) / sizeof(*fill_sizes); ++k) {
        if (!run_fill(a, fill_sizes[k], align)) {
          fprintf(stderr, "%s: invalid fill at size %zu, alignment %zu\n", a->name, fill_sizes[k], align);
          return 1;
        }
      }
      /* O1Heap can consume an entire power-of-two block for each setup
         allocation, so this common 48-object scenario may exceed its capacity. */
      if (a == &bench_o1heap || align == 8) continue;
      for (int pattern = ALTERNATING; pattern <= RECOVERED; ++pattern) {
        for (size_t k = 0; k < sizeof(probe_sizes) / sizeof(*probe_sizes); ++k) {
          if (!run_fragmented(a, (release_pattern_t)pattern, probe_sizes[k], align)) {
            fprintf(stderr, "%s: invalid fragmentation setup (pattern %d, probe %zu, alignment %zu)\n",
                    a->name, pattern, probe_sizes[k], align);
            return 1;
          }
        }
      }
    }
  }
  return 0;
}
