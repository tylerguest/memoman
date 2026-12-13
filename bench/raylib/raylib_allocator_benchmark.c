/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "raylib.h"
#include "memoman.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ARENA_BYTES (16u * 1024u * 1024u)
#define TRACK_CAPACITY (1u << 16)
#define CYCLES 40u
#define STREAM_SLOTS 4u
#define SCENE_FRAMES 600u
#define SCENE_ENTITY_SLOTS 1024u
#define SCENE_TRANSIENT_MAX 128u
#define TOMBSTONE ((void*)(uintptr_t)1)

typedef enum { BACKEND_SYSTEM, BACKEND_MEMOMAN } backend_t;

typedef struct {
  const char* path;
  const char* ext;
  unsigned width, height, channels;
  const char* sha256;
  unsigned char* bytes;
  size_t size;
} fixture_t;

typedef struct {
  void* ptr;
  size_t size;
  size_t block_size;
} live_entry_t;

typedef struct {
  uint64_t malloc_calls, calloc_calls, realloc_calls, free_calls;
  uint64_t realloc_in_place, realloc_moved;
  uint64_t failures, tracking_errors, requested_bytes;
  size_t current_live_bytes, peak_live_bytes, max_request;
  size_t current_pool_block_bytes, peak_pool_block_bytes;
  uint64_t decode_ns, unload_ns, fingerprint;
  unsigned long long image_errors;
} metrics_t;

typedef struct { size_t free_blocks, used_blocks; } heap_counts_t;

typedef struct {
  unsigned char* data;
  size_t size;
  unsigned char pattern;
  unsigned expires;
} scene_entity_t;

typedef struct {
  metrics_t alloc;
  uint64_t frame_ns;
  uint64_t fingerprint;
} scene_result_t;

static fixture_t fixtures[] = {
  {"examples/textures/resources/raylib_logo.png", ".png", 256, 256, 3,
   "ebc16efe9fed95213be6fd5e667144335ee60288e3f67bfa91c8bb855b53c92b", NULL, 0},
  {"examples/shaders/resources/tiles_diffuse.png", ".png", 512, 512, 4,
   "4e08dab88184d9caa272e501d5b0c5806641895c42e728111c19402d5d0c2c75", NULL, 0},
  {"examples/textures/textures_image_kernel.png", ".png", 800, 450, 4,
   "64ba1c5128dd5f068192347ccbc5ab63a4899fe8eb757880bec779bc2a9a45e1", NULL, 0},
  {"examples/shaders/resources/old_car_d.png", ".png", 1024, 1024, 4,
   "5e9d0a80135783711b08ef1f870d4d97df0ae6913daac488e300d50516fc1494", NULL, 0},
};

static unsigned char arena[ARENA_BYTES] __attribute__((aligned(64)));
static live_entry_t live_table[TRACK_CAPACITY];
static backend_t active_backend;
static mm_t active_mm;
static mm_pool_t active_pool;
static metrics_t active_metrics;
static int tracking_enabled;

static uint64_t now_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static size_t ptr_hash(const void* ptr) {
  uintptr_t x = (uintptr_t)ptr;
  x >>= 4;
  x ^= x >> 17;
  x *= (uintptr_t)0xed5ad4bbU;
  x ^= x >> 11;
  return (size_t)x & (TRACK_CAPACITY - 1u);
}

static void track_add(void* ptr, size_t size) {
  if (!ptr) return;
  size_t first_tombstone = TRACK_CAPACITY;
  size_t at = ptr_hash(ptr);
  for (size_t n = 0; n < TRACK_CAPACITY; n++, at = (at + 1u) & (TRACK_CAPACITY - 1u)) {
    live_entry_t* e = &live_table[at];
    if (e->ptr == ptr) {
      active_metrics.tracking_errors++;
      return;
    }
    if (e->ptr == TOMBSTONE && first_tombstone == TRACK_CAPACITY) first_tombstone = at;
    if (!e->ptr) {
      if (first_tombstone != TRACK_CAPACITY) e = &live_table[first_tombstone];
      e->ptr = ptr;
      e->size = size;
      e->block_size = active_backend == BACKEND_MEMOMAN ? mm_block_size(ptr) + mm_alloc_overhead() : 0;
      active_metrics.current_live_bytes += size;
      if (active_metrics.current_live_bytes > active_metrics.peak_live_bytes)
        active_metrics.peak_live_bytes = active_metrics.current_live_bytes;
      active_metrics.current_pool_block_bytes += e->block_size;
      if (active_metrics.current_pool_block_bytes > active_metrics.peak_pool_block_bytes)
        active_metrics.peak_pool_block_bytes = active_metrics.current_pool_block_bytes;
      return;
    }
  }
  active_metrics.tracking_errors++;
}

static size_t track_remove(void* ptr) {
  if (!ptr) return 0;
  size_t at = ptr_hash(ptr);
  for (size_t n = 0; n < TRACK_CAPACITY; n++, at = (at + 1u) & (TRACK_CAPACITY - 1u)) {
    live_entry_t* e = &live_table[at];
    if (!e->ptr) break;
    if (e->ptr == ptr) {
      size_t size = e->size;
      size_t block_size = e->block_size;
      e->ptr = TOMBSTONE;
      e->size = 0;
      e->block_size = 0;
      if (size <= active_metrics.current_live_bytes) active_metrics.current_live_bytes -= size;
      else { active_metrics.current_live_bytes = 0; active_metrics.tracking_errors++; }
      if (block_size <= active_metrics.current_pool_block_bytes)
        active_metrics.current_pool_block_bytes -= block_size;
      else { active_metrics.current_pool_block_bytes = 0; active_metrics.tracking_errors++; }
      return size;
    }
  }
  active_metrics.tracking_errors++;
  return 0;
}

static void record_request(size_t size) {
  active_metrics.requested_bytes += size;
  if (size > active_metrics.max_request) active_metrics.max_request = size;
}

static void* backend_malloc(size_t size) {
  void* ptr = active_backend == BACKEND_MEMOMAN ? mm_malloc(active_mm, size) : malloc(size);
  if (!ptr) active_metrics.failures++;
  else {
    record_request(size);
    if (tracking_enabled) track_add(ptr, size);
  }
  return ptr;
}

static void backend_free(void* ptr) {
  if (!ptr) return;
  if (tracking_enabled) (void)track_remove(ptr);
  if (active_backend == BACKEND_MEMOMAN) mm_free(active_mm, ptr);
  else free(ptr);
}

void *raylib_test_malloc(size_t size) {
  active_metrics.malloc_calls++;
  if (!size) return NULL;
  return backend_malloc(size);
}

void *raylib_test_calloc(size_t count, size_t size) {
  active_metrics.calloc_calls++;
  if (!count || !size) return NULL;
  if (count > SIZE_MAX / size) { active_metrics.failures++; return NULL; }
  size_t bytes = count * size;
  void* ptr = active_backend == BACKEND_MEMOMAN ? mm_malloc(active_mm, bytes) : calloc(count, size);
  if (!ptr) active_metrics.failures++;
  else {
    if (active_backend == BACKEND_MEMOMAN) memset(ptr, 0, bytes);
    record_request(bytes);
    if (tracking_enabled) track_add(ptr, bytes);
  }
  return ptr;
}

void *raylib_test_realloc(void* old_ptr, size_t size) {
  active_metrics.realloc_calls++;
  if (!old_ptr) {
    if (!size) return NULL;
    return backend_malloc(size);
  }
  if (!size) { backend_free(old_ptr); return NULL; }
  if (tracking_enabled) {
    size_t old_size = 0;
    /* Leave live-size accounting intact if realloc fails. */
    size_t at = ptr_hash(old_ptr);
    for (size_t n = 0; n < TRACK_CAPACITY; n++, at = (at + 1u) & (TRACK_CAPACITY - 1u)) {
      if (!live_table[at].ptr) break;
      if (live_table[at].ptr == old_ptr) { old_size = live_table[at].size; break; }
    }
    if (!old_size) active_metrics.tracking_errors++;
  }
  void* ptr = active_backend == BACKEND_MEMOMAN ? mm_realloc(active_mm, old_ptr, size) : realloc(old_ptr, size);
  if (!ptr) { active_metrics.failures++; return NULL; }
  if (ptr == old_ptr) active_metrics.realloc_in_place++;
  else active_metrics.realloc_moved++;
  record_request(size);
  if (tracking_enabled) {
    (void)track_remove(old_ptr);
    track_add(ptr, size);
  }
  return ptr;
}

void raylib_test_free(void* ptr) {
  active_metrics.free_calls++;
  backend_free(ptr);
}

static int read_fixture(fixture_t* f, const char* root) {
  char path[2048];
  if (snprintf(path, sizeof(path), "%s/%s", root, f->path) >= (int)sizeof(path)) return 0;
  FILE* fp = fopen(path, "rb");
  if (!fp) { fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno)); return 0; }
  if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
  long end = ftell(fp);
  if (end <= 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return 0; }
  f->size = (size_t)end;
  f->bytes = (unsigned char*)malloc(f->size);
  if (!f->bytes || fread(f->bytes, 1, f->size, fp) != f->size) { fclose(fp); return 0; }
  fclose(fp);
  return 1;
}

static uint64_t fingerprint(const Image* image, unsigned channels) {
  const unsigned char* p = (const unsigned char*)image->data;
  size_t bytes = (size_t)image->width * (size_t)image->height * channels;
  /* Sparse content fingerprint keeps validation overhead out of the timed calls. */
  uint64_t h = 1469598103934665603ull;
  size_t stride = bytes / 1024u;
  if (!stride) stride = 1;
  for (size_t i = 0; i < bytes; i += stride) { h ^= p[i]; h *= 1099511628211ull; }
  if (bytes) { h ^= p[bytes - 1u]; h *= 1099511628211ull; }
  return h;
}

static int decode_image(unsigned index, Image* out) {
  fixture_t* f = &fixtures[index];
  uint64_t start = now_ns();
  *out = LoadImageFromMemory(f->ext, f->bytes, (int)f->size);
  active_metrics.decode_ns += now_ns() - start;
  if (!out->data || out->width != (int)f->width || out->height != (int)f->height) {
    active_metrics.image_errors++;
    return 0;
  }
  active_metrics.fingerprint = (active_metrics.fingerprint ^ fingerprint(out, f->channels)) * 1099511628211ull + index + 1u;
  return 1;
}

static void unload_image(Image* image) {
  if (!image->data) return;
  uint64_t start = now_ns();
  UnloadImage(*image);
  active_metrics.unload_ns += now_ns() - start;
  *image = (Image){0};
}

static void count_heap_block(void* ptr, size_t size, int used, void* user) {
  heap_counts_t* counts = (heap_counts_t*)user;
  (void)ptr;
  (void)size;
  if (used) counts->used_blocks++;
  else counts->free_blocks++;
}

static int run_backend(backend_t backend, metrics_t* result, int track_live_memory) {
  memset(&active_metrics, 0, sizeof(active_metrics));
  memset(live_table, 0, sizeof(live_table));
  active_backend = backend;
  tracking_enabled = track_live_memory;
  active_mm = NULL;
  active_pool = NULL;
  if (backend == BACKEND_MEMOMAN) {
    memset(arena, 0, sizeof(arena));
    active_mm = mm_create_with_pool(arena, sizeof(arena));
    if (!active_mm) return 0;
    active_pool = mm_get_pool(active_mm);
  }

  Image stable[2] = {{0}};
  if (!decode_image(0, &stable[0]) || !decode_image(1, &stable[1])) goto cleanup;
  /* Setup allocations count toward memory, but streaming latency starts here. */
  active_metrics.decode_ns = 0;
  active_metrics.unload_ns = 0;

  for (unsigned cycle = 0; cycle < CYCLES; cycle++) {
    Image slots[STREAM_SLOTS] = {{0}};
    const unsigned first[] = {2, 3, 0, 1};
    for (unsigned i = 0; i < STREAM_SLOTS; i++)
      if (!decode_image(first[i], &slots[i])) goto cycle_cleanup;

    /* Free separated allocations, then decode smaller replacements into holes. */
    unload_image(&slots[1]);
    unload_image(&slots[3]);
    if (!decode_image(1, &slots[1]) || !decode_image(0, &slots[3])) goto cycle_cleanup;

    unload_image(&slots[2]);
    unload_image(&slots[0]);
    unload_image(&slots[3]);
    unload_image(&slots[1]);
    continue;

cycle_cleanup:
    for (unsigned i = 0; i < STREAM_SLOTS; i++) unload_image(&slots[i]);
    goto cleanup;
  }

cleanup:
  {
    uint64_t streamed_unload_ns = active_metrics.unload_ns;
    unload_image(&stable[0]);
    unload_image(&stable[1]);
    active_metrics.unload_ns = streamed_unload_ns;
  }
  if (backend == BACKEND_MEMOMAN) {
    if (!mm_validate(active_mm) || !mm_validate_pool(active_pool)) active_metrics.tracking_errors++;
    heap_counts_t counts = {0, 0};
    mm_walk_pool(active_pool, count_heap_block, &counts);
    if (counts.used_blocks != 0 || counts.free_blocks != 1) active_metrics.tracking_errors++;
  }
  if (tracking_enabled && (active_metrics.current_live_bytes != 0 || active_metrics.current_pool_block_bytes != 0))
    active_metrics.tracking_errors++;
  *result = active_metrics;
  return active_metrics.failures == 0 && active_metrics.image_errors == 0 && active_metrics.tracking_errors == 0;
}

static uint32_t scene_random(uint64_t* state) {
  *state ^= *state >> 12;
  *state ^= *state << 25;
  *state ^= *state >> 27;
  return (uint32_t)((*state * 0x2545F4914F6CDD1Dull) >> 32);
}

static uint64_t scene_fingerprint(const unsigned char* data, size_t size) {
  uint64_t h = 1469598103934665603ull;
  size_t stride = size / 16u;
  if (!stride) stride = 1;
  for (size_t i = 0; i < size; i += stride) { h ^= data[i]; h *= 1099511628211ull; }
  if (size) { h ^= data[size - 1u]; h *= 1099511628211ull; }
  return h;
}

static void scene_check_bytes(const unsigned char* data, size_t size, unsigned char pattern) {
  if (!size || data[0] != pattern || data[size / 2u] != pattern || data[size - 1u] != pattern)
    active_metrics.image_errors++;
  active_metrics.fingerprint = (active_metrics.fingerprint ^ scene_fingerprint(data, size)) * 1099511628211ull;
}

/* Exercise Raylib's public allocator API as game code would, without GPU/window setup. */
static int run_scene_backend(backend_t backend, scene_result_t* result, int track_live_memory) {
  memset(&active_metrics, 0, sizeof(active_metrics));
  memset(live_table, 0, sizeof(live_table));
  active_backend = backend;
  tracking_enabled = track_live_memory;
  active_mm = NULL;
  active_pool = NULL;
  if (backend == BACKEND_MEMOMAN) {
    memset(arena, 0, sizeof(arena));
    active_mm = mm_create_with_pool(arena, sizeof(arena));
    if (!active_mm) return 0;
    active_pool = mm_get_pool(active_mm);
  }

  scene_entity_t entities[SCENE_ENTITY_SLOTS] = {{0}};
  void* transient[SCENE_TRANSIENT_MAX] = {0};
  size_t transient_sizes[SCENE_TRANSIENT_MAX] = {0};
  unsigned char transient_patterns[SCENE_TRANSIENT_MAX] = {0};
  unsigned cursor = 0;
  uint64_t rng = 0x2545F4914F6CDD1Dull;
  active_metrics.fingerprint = 0xcbf29ce484222325ull;
  uint64_t start = now_ns();

  for (unsigned frame = 1; frame <= SCENE_FRAMES; frame++) {
    for (unsigned i = 0; i < SCENE_ENTITY_SLOTS; i++) {
      scene_entity_t* e = &entities[i];
      if (e->data && e->expires <= frame) {
        scene_check_bytes(e->data, e->size, e->pattern);
        MemFree(e->data);
        memset(e, 0, sizeof(*e));
      }
    }

    unsigned spawns = 4u + scene_random(&rng) % 9u;
    for (unsigned n = 0; n < spawns; n++) {
      unsigned slot = SCENE_ENTITY_SLOTS;
      for (unsigned scan = 0; scan < SCENE_ENTITY_SLOTS; scan++) {
        unsigned candidate = (cursor + scan) % SCENE_ENTITY_SLOTS;
        if (!entities[candidate].data) { slot = candidate; cursor = (candidate + 1u) % SCENE_ENTITY_SLOTS; break; }
      }
      if (slot == SCENE_ENTITY_SLOTS) break;
      scene_entity_t* e = &entities[slot];
      e->size = 64u + scene_random(&rng) % 961u;
      e->pattern = (unsigned char)(scene_random(&rng) | 1u);
      e->expires = frame + 20u + scene_random(&rng) % 140u;
      e->data = (unsigned char*)MemAlloc((unsigned int)e->size);
      if (!e->data) { active_metrics.failures++; memset(e, 0, sizeof(*e)); continue; }
      memset(e->data, e->pattern, e->size);
    }

    unsigned nt = 40u + scene_random(&rng) % 61u;
    if (nt > SCENE_TRANSIENT_MAX) nt = SCENE_TRANSIENT_MAX;
    for (unsigned i = 0; i < nt; i++) {
      size_t size = (scene_random(&rng) % 25u == 0)
        ? 2048u + scene_random(&rng) % 6144u
        : 16u + scene_random(&rng) % 497u;
      transient_patterns[i] = (unsigned char)(scene_random(&rng) | 1u);
      transient_sizes[i] = size;
      transient[i] = MemAlloc((unsigned int)size);
      if (!transient[i]) { active_metrics.failures++; continue; }
      memset(transient[i], transient_patterns[i], size);
    }

    /* Free alternating scratch blocks and refill those holes before frame cleanup. */
    for (unsigned i = 0; i < nt; i += 2) {
      if (!transient[i]) continue;
      scene_check_bytes((const unsigned char*)transient[i], transient_sizes[i], transient_patterns[i]);
      MemFree(transient[i]);
      transient[i] = NULL;
      size_t size = 16u + scene_random(&rng) % 497u;
      transient_sizes[i] = size;
      transient_patterns[i] = (unsigned char)(scene_random(&rng) | 1u);
      transient[i] = MemAlloc((unsigned int)size);
      if (!transient[i]) { active_metrics.failures++; continue; }
      memset(transient[i], transient_patterns[i], size);
    }

    unsigned char* command = (unsigned char*)MemAlloc(256u);
    size_t command_size = 256u;
    if (!command) active_metrics.failures++;
    else {
      unsigned char command_pattern = (unsigned char)((frame & 0x7fu) | 1u);
      memset(command, command_pattern, command_size);
      unsigned grows = 1u + scene_random(&rng) % 5u;
      for (unsigned grow = 0; grow < grows; grow++) {
        size_t next_size = command_size * 2u;
        unsigned char* next = (unsigned char*)MemRealloc(command, (unsigned int)next_size);
        if (!next) { active_metrics.failures++; break; }
        scene_check_bytes(next, command_size, command_pattern);
        memset(next, command_pattern, next_size);
        command = next;
        command_size = next_size;
      }
      scene_check_bytes(command, command_size, command_pattern);
      MemFree(command);
    }

    for (unsigned i = nt; i > 0; i--) {
      unsigned j = i - 1u;
      if (!transient[j]) continue;
      scene_check_bytes((const unsigned char*)transient[j], transient_sizes[j], transient_patterns[j]);
      MemFree(transient[j]);
      transient[j] = NULL;
    }
  }

  for (unsigned i = 0; i < SCENE_ENTITY_SLOTS; i++) {
    scene_entity_t* e = &entities[i];
    if (!e->data) continue;
    scene_check_bytes(e->data, e->size, e->pattern);
    MemFree(e->data);
  }
  uint64_t frame_ns = now_ns() - start;

  if (backend == BACKEND_MEMOMAN) {
    if (!mm_validate(active_mm) || !mm_validate_pool(active_pool)) active_metrics.tracking_errors++;
    heap_counts_t counts = {0, 0};
    mm_walk_pool(active_pool, count_heap_block, &counts);
    if (counts.used_blocks != 0 || counts.free_blocks != 1) active_metrics.tracking_errors++;
  }
  if (tracking_enabled && (active_metrics.current_live_bytes != 0 || active_metrics.current_pool_block_bytes != 0))
    active_metrics.tracking_errors++;
  result->alloc = active_metrics;
  result->frame_ns = frame_ns;
  result->fingerprint = active_metrics.fingerprint;
  return active_metrics.failures == 0 && active_metrics.image_errors == 0 && active_metrics.tracking_errors == 0;
}

static void print_metrics(const metrics_t* m) {
  printf("{\"decode_ns\":%" PRIu64 ",\"unload_ns\":%" PRIu64 ",\"stream_ns\":%" PRIu64
         ",\"malloc_calls\":%" PRIu64 ",\"calloc_calls\":%" PRIu64 ",\"realloc_calls\":%" PRIu64
         ",\"free_calls\":%" PRIu64 ",\"requested_bytes\":%" PRIu64 ",\"peak_live_requested_bytes\":%zu"
         ",\"max_request\":%zu,\"failures\":%" PRIu64 ",\"tracking_errors\":%" PRIu64
         ",\"image_errors\":%llu,\"fingerprint\":\"%016" PRIx64 "\"}",
    m->decode_ns, m->unload_ns, m->decode_ns + m->unload_ns,
    m->malloc_calls, m->calloc_calls, m->realloc_calls, m->free_calls,
    m->requested_bytes, m->peak_live_bytes, m->max_request, m->failures,
    m->tracking_errors, m->image_errors, m->fingerprint);
}

static void print_scene_metrics(const scene_result_t* r) {
  const metrics_t* m = &r->alloc;
  printf("{\"frame_ns\":%" PRIu64 ",\"malloc_calls\":%" PRIu64 ",\"calloc_calls\":%" PRIu64
         ",\"realloc_calls\":%" PRIu64 ",\"realloc_in_place\":%" PRIu64 ",\"realloc_moved\":%" PRIu64
         ",\"free_calls\":%" PRIu64 ",\"requested_bytes\":%" PRIu64 ",\"peak_live_requested_bytes\":%zu"
         ",\"max_request\":%zu,\"failures\":%" PRIu64 ",\"integrity_errors\":%llu,\"tracking_errors\":%" PRIu64
         ",\"fingerprint\":\"%016" PRIx64 "\"}",
    r->frame_ns, m->malloc_calls, m->calloc_calls, m->realloc_calls,
    m->realloc_in_place, m->realloc_moved, m->free_calls, m->requested_bytes,
    m->peak_live_bytes, m->max_request, m->failures, m->image_errors,
    m->tracking_errors, r->fingerprint);
}

int main(int argc, char** argv) {
  if (argc != 3) { fprintf(stderr, "usage: %s RAYLIB_SOURCE_DIR RAYLIB_COMMIT\n", argv[0]); return 2; }
  SetTraceLogLevel(LOG_NONE);
  for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++)
    if (!read_fixture(&fixtures[i], argv[1])) return 2;

  metrics_t system_profile, memoman_profile;
  int system_ok = run_backend(BACKEND_SYSTEM, &system_profile, 1);
  int memoman_ok = run_backend(BACKEND_MEMOMAN, &memoman_profile, 1);
  metrics_t system_runs[3], memoman_runs[3];
  for (unsigned round = 0; round < 3; round++) {
    int first_system = (round % 2u) == 0;
    if (first_system) {
      system_ok &= run_backend(BACKEND_SYSTEM, &system_runs[round], 0);
      memoman_ok &= run_backend(BACKEND_MEMOMAN, &memoman_runs[round], 0);
    } else {
      memoman_ok &= run_backend(BACKEND_MEMOMAN, &memoman_runs[round], 0);
      system_ok &= run_backend(BACKEND_SYSTEM, &system_runs[round], 0);
    }
  }
  /* Select the median timing pass, preserving the matching counters and fingerprint. */
  for (unsigned i = 0; i < 3; i++) for (unsigned j = i + 1; j < 3; j++) {
    if (system_runs[j].decode_ns + system_runs[j].unload_ns < system_runs[i].decode_ns + system_runs[i].unload_ns) {
      metrics_t t = system_runs[i]; system_runs[i] = system_runs[j]; system_runs[j] = t;
    }
    if (memoman_runs[j].decode_ns + memoman_runs[j].unload_ns < memoman_runs[i].decode_ns + memoman_runs[i].unload_ns) {
      metrics_t t = memoman_runs[i]; memoman_runs[i] = memoman_runs[j]; memoman_runs[j] = t;
    }
  }
  metrics_t system_result = system_runs[1], memoman_result = memoman_runs[1];
  system_result.peak_live_bytes = system_profile.peak_live_bytes;
  memoman_result.peak_live_bytes = memoman_profile.peak_live_bytes;
  memoman_result.peak_pool_block_bytes = memoman_profile.peak_pool_block_bytes;
  system_ok &= system_profile.failures == 0 && system_profile.tracking_errors == 0 && system_profile.image_errors == 0;
  memoman_ok &= memoman_profile.failures == 0 && memoman_profile.tracking_errors == 0 && memoman_profile.image_errors == 0;

  printf("{\"example\":\"raylib_images\",\"raylib_commit\":\"%s\",\"cycles\":%u,\"rounds\":3,\"arena_bytes\":%u,\"assets\":[",
    argv[2], CYCLES, ARENA_BYTES);
  for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
    fixture_t* f = &fixtures[i];
    printf("%s{\"path\":\"%s\",\"width\":%u,\"height\":%u,\"channels\":%u,\"compressed_bytes\":%zu,\"sha256\":\"%s\"}",
      i ? "," : "", f->path, f->width, f->height, f->channels, f->size, f->sha256);
  }
  printf("],\"baseline\":"); print_metrics(&system_result);
  printf(",\"memoman\":"); print_metrics(&memoman_result);
  printf(",\"peak_memoman_used_block_bytes\":%zu", memoman_result.peak_pool_block_bytes);
  printf(",\"all_ok\":%s}\n", system_ok && memoman_ok && system_result.fingerprint == memoman_result.fingerprint ? "true" : "false");

  scene_result_t scene_system_profile, scene_memoman_profile;
  int scene_system_ok = run_scene_backend(BACKEND_SYSTEM, &scene_system_profile, 1);
  int scene_memoman_ok = run_scene_backend(BACKEND_MEMOMAN, &scene_memoman_profile, 1);
  scene_result_t scene_system_runs[3], scene_memoman_runs[3];
  for (unsigned round = 0; round < 3; round++) {
    if ((round % 2u) == 0) {
      scene_system_ok &= run_scene_backend(BACKEND_SYSTEM, &scene_system_runs[round], 0);
      scene_memoman_ok &= run_scene_backend(BACKEND_MEMOMAN, &scene_memoman_runs[round], 0);
    } else {
      scene_memoman_ok &= run_scene_backend(BACKEND_MEMOMAN, &scene_memoman_runs[round], 0);
      scene_system_ok &= run_scene_backend(BACKEND_SYSTEM, &scene_system_runs[round], 0);
    }
  }
  for (unsigned i = 0; i < 3; i++) for (unsigned j = i + 1; j < 3; j++) {
    if (scene_system_runs[j].frame_ns < scene_system_runs[i].frame_ns) {
      scene_result_t t = scene_system_runs[i]; scene_system_runs[i] = scene_system_runs[j]; scene_system_runs[j] = t;
    }
    if (scene_memoman_runs[j].frame_ns < scene_memoman_runs[i].frame_ns) {
      scene_result_t t = scene_memoman_runs[i]; scene_memoman_runs[i] = scene_memoman_runs[j]; scene_memoman_runs[j] = t;
    }
  }
  scene_result_t scene_system = scene_system_runs[1], scene_memoman = scene_memoman_runs[1];
  scene_system.alloc.peak_live_bytes = scene_system_profile.alloc.peak_live_bytes;
  scene_memoman.alloc.peak_live_bytes = scene_memoman_profile.alloc.peak_live_bytes;
  scene_memoman.alloc.peak_pool_block_bytes = scene_memoman_profile.alloc.peak_pool_block_bytes;
  scene_system_ok &= scene_system_profile.alloc.failures == 0 && scene_system_profile.alloc.image_errors == 0 && scene_system_profile.alloc.tracking_errors == 0;
  scene_memoman_ok &= scene_memoman_profile.alloc.failures == 0 && scene_memoman_profile.alloc.image_errors == 0 && scene_memoman_profile.alloc.tracking_errors == 0;

  printf("{\"example\":\"raylib_scene_loop\",\"raylib_commit\":\"%s\",\"frames\":%u,\"rounds\":3,\"arena_bytes\":%u,\"baseline\":",
    argv[2], SCENE_FRAMES, ARENA_BYTES);
  print_scene_metrics(&scene_system);
  printf(",\"memoman\":"); print_scene_metrics(&scene_memoman);
  printf(",\"peak_memoman_used_block_bytes\":%zu,\"all_ok\":%s}\n",
    scene_memoman.alloc.peak_pool_block_bytes,
    scene_system_ok && scene_memoman_ok && scene_system.fingerprint == scene_memoman.fingerprint ? "true" : "false");

  for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) free(fixtures[i].bytes);
  return system_ok && memoman_ok && system_result.fingerprint == memoman_result.fingerprint &&
         scene_system_ok && scene_memoman_ok && scene_system.fingerprint == scene_memoman.fingerprint ? 0 : 1;
}
