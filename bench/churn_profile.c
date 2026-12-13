/* SPDX-License-Identifier: MIT */
/* Memoman-only adapter for stress-workload profiling and deterministic free replay. */
#include "alloc_api.h"
#include "churn_profile.h"

#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>

#include "../src/memoman.c"

static unsigned char* arena_start;
static size_t free_sizes[70u * 1024u / ALIGNMENT];
#define FREE_SAMPLES 140000u
#define PROFILE_FREES 140000u
static uint64_t free_ticks[9][FREE_SAMPLES];
static unsigned free_sample_count[9];
static uint64_t free_tick_sum[9];
static unsigned char free_categories[PROFILE_FREES];
static unsigned profile_free_count, replay_free_index;
static enum { PROFILE_OFF, PROFILE_COLLECT, PROFILE_REPLAY } profile_mode;
static uint64_t replay_allocation_hash;
/* One label per allocation in collection order, joined to timing after replay. */
static unsigned char alloc_labels[PROFILE_FREES];
static uint64_t alloc_ticks[PROFILE_FREES];
static unsigned replay_alloc_index;
static unsigned preceding_free;
static int compare_alignment_choices;
static struct {
  unsigned attempts, failures, padded, splits, higher_tier;
  unsigned coalesces[3], bins[FL_INDEX_COUNT][SL_INDEX_COUNT];
  unsigned natural_head_fits, natural_head_smaller, merge_bin_heads;
  unsigned long long padding_bytes, chosen_bytes;
  uint64_t allocation_hash;
  unsigned same_block, different_block, higher_tier_at_32;
  unsigned only_16, only_32, neither;
  unsigned larger_block_at_32;
} stats;

static void* init(void* mem, size_t len) {
  if (len > sizeof(free_sizes) / sizeof(*free_sizes) * ALIGNMENT) return NULL;
  arena_start = mem;
  return mm_create_with_pool(mem, len);
}

void churn_profile_begin(void) {
  memset(&stats, 0, sizeof(stats));
  stats.allocation_hash = UINT64_C(14695981039346656037);
  profile_free_count = replay_free_index = 0;
  preceding_free = 0;
  profile_mode = PROFILE_COLLECT;
}

void churn_profile_replay_begin(void) {
  if (profile_mode != PROFILE_OFF || !profile_free_count) {
    fputs("churn-profile: invalid replay setup\n", stderr);
    exit(1);
  }
  replay_free_index = replay_alloc_index = 0;
  replay_allocation_hash = UINT64_C(14695981039346656037);
  memset(free_sample_count, 0, sizeof(free_sample_count));
  memset(free_tick_sum, 0, sizeof(free_tick_sum));
  profile_mode = PROFILE_REPLAY;
}

void churn_profile_end(void* state) {
  const int was_replay = profile_mode == PROFILE_REPLAY;
  profile_mode = PROFILE_OFF;
  if (!mm_validate(state)) {
    fputs("churn-profile: heap validation failed\n", stderr);
    exit(1);
  }
  if (was_replay && (replay_free_index != profile_free_count || replay_alloc_index != stats.attempts ||
                     replay_allocation_hash != stats.allocation_hash)) {
    fputs("churn-profile: replay diverged from collection pass\n", stderr);
    exit(1);
  }
}

static size_t slot(void* ptr) {
  return ((unsigned char*)ptr - arena_start) / ALIGNMENT;
}

static void save_free_size(void* ptr, size_t size, int used, void* user) {
  (void)user;
  if (!used) free_sizes[slot(ptr)] = size;
}

/* Read the candidates without unlinking either one from this heap state. */
static tlsf_block_t* predict_candidate(mm_t heap, size_t search, int* tier) {
  int fl, sl;
  mapping_insert(search, &fl, &sl);
  const int up = fl && (search & (((size_t)1 << (fl + MM_ALIGN_SHIFT - 1)) - 1));
  tlsf_block_t* candidate = heap->blocks[fl][sl];
  unsigned map = heap->sl_bitmap[fl] & ((~0u << sl) << up);
  if (!map) {
    const unsigned higher = heap->fl_bitmap & (~1u << fl);
    if (higher) map = heap->sl_bitmap[fl = ffs_u32(higher)];
  }
  if (map) candidate = heap->blocks[fl][ffs_u32(map)];
  *tier = fl;
  return block_size(candidate) >= search ? candidate : NULL;
}

void churn_profile_compare_alignment_choices(void) {
  compare_alignment_choices = 1;
}

static void* alloc(void* state, size_t size, size_t align) {
  mm_t heap = state;
  if (profile_mode == PROFILE_OFF) return mm_memalign(heap, align, size);

  if (profile_mode == PROFILE_REPLAY) {
    if (replay_alloc_index >= stats.attempts) exit(1);
    _mm_lfence();
    uint64_t start = __rdtsc();
    _mm_lfence();
    void* ptr = mm_memalign(heap, align, size);
    _mm_lfence();
    uint64_t end = __rdtsc();
    _mm_lfence();
    alloc_ticks[replay_alloc_index++] = end - start;
    const uint64_t offset = ptr ? (uint64_t)((unsigned char*)ptr - arena_start) : UINT64_MAX;
    replay_allocation_hash = (replay_allocation_hash ^ offset) * UINT64_C(1099511628211);
    return ptr;
  }

  /* The allocation can split its source block. Capture its original size first. */
  mm_walk_pool(mm_get_pool(heap), save_free_size, NULL);
  if (stats.attempts == PROFILE_FREES) {
    fputs("churn-profile: allocation sample capacity exceeded\n", stderr);
    exit(1);
  }
  unsigned index = stats.attempts++;
  alloc_labels[index] = 54; /* failed allocation */
  tlsf_block_t* natural_head = NULL;
  size_t natural_head_bytes = 0;
  if (align > ALIGNMENT) {
    int fl, sl;
    const size_t needed = align_size(size);
    mapping_insert(needed, &fl, &sl);
    tlsf_block_t* head = heap->blocks[fl][sl];
    if (head != &heap->block_null &&
        (uintptr_t)block_to_user(head) % align == 0 && block_size(head) >= needed) {
      natural_head = head;
      natural_head_bytes = block_size(head);
      stats.natural_head_fits++;
    }
  }
  tlsf_block_t* predicted = NULL;
  if (compare_alignment_choices) {
    const size_t needed = align_size(size);
    int tier16, tier32;
    tlsf_block_t* natural = predict_candidate(heap, needed, &tier16);
    tlsf_block_t* aligned = predict_candidate(heap, needed + 32u - ALIGNMENT, &tier32);
    predicted = align <= ALIGNMENT ? natural : aligned;
    if (natural && aligned) {
      stats.same_block += natural == aligned;
      stats.different_block += natural != aligned;
      stats.higher_tier_at_32 += tier32 > tier16;
      stats.larger_block_at_32 += block_size(aligned) > block_size(natural);
    } else {
      stats.only_16 += natural && !aligned;
      stats.only_32 += aligned && !natural;
      stats.neither += !aligned && !natural;
    }
  }
  void* ptr = mm_memalign(heap, align, size);
  if (compare_alignment_choices && (ptr ? user_to_block(ptr) : NULL) != predicted) {
    fputs("churn-profile: candidate prediction diverged from allocator\n", stderr);
    exit(1);
  }
  /* Hash arena-relative results to check placement across scratch builds. */
  const uint64_t offset = ptr ? (uint64_t)((unsigned char*)ptr - arena_start) : UINT64_MAX;
  stats.allocation_hash = (stats.allocation_hash ^ offset) * UINT64_C(1099511628211);
  if (!ptr) {
    preceding_free = 0;
    stats.failures++;
    return NULL;
  }

  tlsf_block_t* block = user_to_block(ptr);
  void* base = block_to_user(block);
  const size_t original = free_sizes[slot(base)];
  stats.natural_head_smaller += natural_head && natural_head_bytes < original;
  const size_t padding = (unsigned char*)ptr - (unsigned char*)base;
  int fl, sl, request_fl, request_sl;
  const size_t search = align_size(size) + (align > ALIGNMENT ? align - ALIGNMENT : 0);
  mapping_insert(search, &request_fl, &request_sl);
  mapping_insert(original, &fl, &sl);
  const int up = request_fl && (search & (((size_t)1 << (request_fl + MM_ALIGN_SHIFT - 1)) - 1));
  const unsigned search_path = fl > request_fl ? 2u :
    (up && sl == request_sl ? 1u : 0u);
  const unsigned alignment_path = align <= ALIGNMENT ? 0u : padding ? 2u : 1u;
  alloc_labels[index] = (unsigned char)((((search_path * 3 + alignment_path) * 2 +
    (block_size(block) < original)) * 3) + preceding_free);
  preceding_free = 0;
  stats.bins[fl][sl]++;
  stats.higher_tier += fl > request_fl;
  stats.padded += padding != 0;
  stats.padding_bytes += padding;
  stats.chosen_bytes += original;
  stats.splits += block_size(block) < original;
  return ptr;
}

static void dealloc(void* state, void* ptr, size_t size, size_t align) {
  (void)size;
  (void)align;
  if (profile_mode == PROFILE_COLLECT) {
    unsigned category = 0;
    tlsf_block_t* block = user_to_block(ptr);
    mm_t heap = state;
    tlsf_block_t* left = block_is_prev_free(block) ? block_prev(block) : NULL;
    tlsf_block_t* right = block_next(block);
    if (!block_is_free(right)) right = NULL;
    const int left_head = left && left->prev_free == &heap->block_null;
    /* The left block is removed first and can promote the right block. */
    const int right_head = right &&
      (right->prev_free == &heap->block_null || (left_head && right->prev_free == left));
    stats.merge_bin_heads += left_head + right_head;
    const unsigned neighbors = (left != NULL) + (right != NULL);
    preceding_free = neighbors;
    stats.coalesces[neighbors]++;
    category = neighbors * 3 + (left_head + right_head);
    if (profile_free_count == PROFILE_FREES) {
      fputs("churn-profile: increase PROFILE_FREES\n", stderr);
      exit(1);
    }
    free_categories[profile_free_count++] = (unsigned char)category;
    mm_free(state, ptr);
    return;
  }
  if (profile_mode != PROFILE_REPLAY) { mm_free(state, ptr); return; }
  if (replay_free_index >= profile_free_count) {
    fputs("churn-profile: replay has extra free calls\n", stderr);
    exit(1);
  }
  const unsigned category = free_categories[replay_free_index++];
  _mm_lfence();
  const uint64_t start = __rdtsc();
  _mm_lfence();
  mm_free(state, ptr);
  _mm_lfence();
  const uint64_t end = __rdtsc();
  _mm_lfence();
  if (free_sample_count[category] < FREE_SAMPLES) {
    free_ticks[category][free_sample_count[category]++] = end - start;
    free_tick_sum[category] += end - start;
  }
}

static int compare_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return (x > y) - (x < y);
}

void churn_profile_print(size_t align, size_t min, size_t max) {
  const char* run_id = getenv("MEMOMAN_PROFILE_RUN_ID");
  if (!run_id) run_id = "unspecified";
  for (unsigned i = 0; i < 9; i++)
    qsort(free_ticks[i], free_sample_count[i], sizeof(*free_ticks[i]), compare_u64);
  printf("{\"schema_version\":1,\"benchmark\":\"tlsf_path_profile\",\"run_id\":\"%s\","
         "\"suite\":\"churn_profile\",\"backend\":\"memoman\",\"instrumented\":true,"
         "\"timer_method\":\"rdtsc_lfence\",\"align\":%zu,\"min\":%zu,\"max\":%zu,\"attempts\":%u,\"failures\":%u,"
         "\"padded\":%u,\"padding_bytes\":%llu,\"chosen_bytes\":%llu,\"splits\":%u,"
         "\"higher_tier\":%u,\"natural_head_fits\":%u,\"natural_head_smaller\":%u,"
         "\"coalesces\":[%u,%u,%u],\"merge_bin_heads\":%u,\"allocation_hash\":\"%016llx\",\"bins\":[",
    run_id, align, min, max, stats.attempts, stats.failures, stats.padded, stats.padding_bytes,
    stats.chosen_bytes, stats.splits, stats.higher_tier, stats.natural_head_fits, stats.natural_head_smaller,
    stats.coalesces[0], stats.coalesces[1], stats.coalesces[2], stats.merge_bin_heads,
    (unsigned long long)stats.allocation_hash);
  const char* separator = "";
  for (int fl = 0; fl < FL_INDEX_COUNT; fl++) {
    for (int sl = 0; sl < SL_INDEX_COUNT; sl++) {
      if (!stats.bins[fl][sl]) continue;
      printf("%s[%d,%d,%u]", separator, fl, sl, stats.bins[fl][sl]);
      separator = ",";
    }
  }
  /* Index = merged-neighbor count * 3 + number of removed bin heads. */
  printf("],\"free_tsc_by_merges_and_heads\":[");
  for (unsigned i = 0; i < 9; i++) {
    const unsigned n = free_sample_count[i];
    printf("%s[%u,%.2f,%llu,%llu,%llu]", i ? "," : "", n,
      n ? (double)free_tick_sum[i] / n : 0.0,
      (unsigned long long)(n ? free_ticks[i][n / 2] : 0),
      (unsigned long long)(n ? free_ticks[i][n * 99 / 100] : 0),
      (unsigned long long)(n ? free_ticks[i][n * 999 / 1000] : 0));
  }
  uint64_t sorted[PROFILE_FREES];
  memcpy(sorted, alloc_ticks, stats.attempts * sizeof(*sorted));
  qsort(sorted, stats.attempts, sizeof(*sorted), compare_u64);
  const uint64_t p99 = sorted[(stats.attempts - 1u) * 99u / 100u];
  static uint64_t path_ticks[PROFILE_FREES];
  unsigned counts[55] = {0}, at_p99[55] = {0}, above_p99[55] = {0};
  for (unsigned i = 0; i < stats.attempts; ++i) {
    unsigned label = alloc_labels[i];
    ++counts[label];
    at_p99[label] += alloc_ticks[i] == p99;
    above_p99[label] += alloc_ticks[i] > p99;
  }
  printf("],\"alloc_replay_p99_ticks\":%llu,\"alloc_paths\":[", (unsigned long long)p99);
  unsigned offsets[55], cursor[55], offset = 0;
  for (unsigned label = 0; label < 55; ++label) {
    offsets[label] = cursor[label] = offset;
    offset += counts[label];
  }
  for (unsigned i = 0; i < stats.attempts; ++i)
    path_ticks[cursor[alloc_labels[i]]++] = alloc_ticks[i];
  separator = "";
  for (unsigned label = 0; label < 55; ++label) {
    if (!counts[label]) continue;
    const unsigned n = counts[label];
    uint64_t* samples = path_ticks + offsets[label];
    qsort(samples, n, sizeof(*samples), compare_u64);
    printf("%s{\"search\":\"%s\",\"alignment\":\"%s\",\"split\":%s,"
           "\"preceding_free_neighbors\":%u,\"count\":%u,\"at_p99\":%u,\"above_p99\":%u,\"p50_ticks\":%llu,\"p95_ticks\":%llu}",
           separator, label == 54 ? "failed" : (const char*[]){"same_tier","own_bin_fallback","higher_tier"}[label / 18],
           label == 54 ? "unknown" : (const char*[]){"natural","overaligned_no_padding","padded"}[label / 6 % 3],
           label != 54 && label / 3 % 2 ? "true" : "false",
           label % 3, n, at_p99[label], above_p99[label],
           (unsigned long long)samples[(n - 1u) / 2u],
           (unsigned long long)samples[(n - 1u) * 95u / 100u]);
    separator = ",";
  }
  putchar(']');
  if (compare_alignment_choices)
    printf(",\"alignment_choices\":{\"same_block\":%u,\"different_block\":%u,"
           "\"higher_tier_at_32\":%u,\"larger_block_at_32\":%u,"
           "\"only_16\":%u,\"only_32\":%u,\"neither\":%u}",
           stats.same_block, stats.different_block, stats.higher_tier_at_32,
           stats.larger_block_at_32, stats.only_16, stats.only_32, stats.neither);
  puts("}");
}

const bench_alloc_t bench_memoman = {"memoman", "churn-profile", 1, mm_size, init, alloc, dealloc};
