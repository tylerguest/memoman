#include "memoman.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ARENA_BYTES (1024u * 1024u)
#define FRAME_COUNT 120u 
#define MAX_PARTICLES 256u
#define AUDIO_SAMPLES 512u

typedef struct particle_t {
  float x;
  float y;
  float vx;
  float vy;
} particle_t;

typedef struct frame_stats_t {
  unsigned frames_completed;
  unsigned allocation_failures;
  size_t peak_block_size;
} frame_stats_t;

static uint8_t arena[ARENA_BYTES] __attribute__((aligned(16)));

static void update_particles(particle_t* particles, size_t count) {
  for (size_t i = 0; i < count; i++) {
    particles[i].x += particles[i].vx;
    particles[i].y += particles[i].vy;
  }
}

static void record_peak(frame_stats_t* stats, void* ptr) {
  size_t size = mm_block_size(ptr);
  if (size > stats->peak_block_size) {
    stats->peak_block_size = size;
  }
}

static int run_frame(tlsf_t mm, unsigned frame, frame_stats_t* stats) {
  size_t particle_count = 32u + (frame % MAX_PARTICLES);
  size_t particle_bytes = particle_count * sizeof(particle_t);
  size_t audio_bytes = AUDIO_SAMPLES * sizeof(float);
  size_t command_bytes = 1024u;

  particle_t* particles = mm_malloc(mm, particle_bytes);
  float* audio = mm_memalign(mm, 64u, audio_bytes);
  uint8_t* command_buffer = mm_malloc(mm, command_bytes);

  if (!particles || !audio || !command_buffer) {
    stats->allocation_failures++;
    mm_free(mm, command_buffer);
    mm_free(mm, audio);
    mm_free(mm, particles);
    return 0;
  }
  
  memset(particles, 0, particle_bytes);
  memset(audio, 0, audio_bytes);
  memset(command_buffer, 0, command_bytes);

  command_bytes += (frame % 4u) * 512u;
  command_buffer = mm_realloc(mm, command_buffer, command_bytes);

  if (!command_buffer) {
    stats->allocation_failures++;

    mm_free(mm, audio);
    mm_free(mm, particles);
    return 0;
  }

  memset(command_buffer, 0, command_bytes);

  record_peak(stats, particles);
  record_peak(stats, audio);
  record_peak(stats, command_buffer);

  update_particles(particles, particle_count);

  mm_free(mm, command_buffer);
  mm_free(mm, audio);
  mm_free(mm, particles);

  if (!mm_validate(mm)) { return 0; }

  stats->frames_completed++;
  return 1;
}

int main(void) {
  tlsf_t mm = mm_create_with_pool(arena, sizeof(arena));

  if (!mm) {
    fprintf(stderr, "failed to create memoman allocator\n");
    return 1;
  }

  frame_stats_t stats = {0};

  for (unsigned frame = 0; frame < FRAME_COUNT; frame++) {
    if (!run_frame(mm, frame, &stats)) {
      fprintf(stderr, "frame %u failed\n", frame);
      mm_destroy(mm);
      return 1;
    }
  }

  if (!mm_reset(mm)) {
    fprintf(stderr, "reset failed: live allocations remain\n");
    mm_destroy(mm);
    return 1;
  }

  printf("memoman frame loop example\n");
  printf("frames completed: %u\n", stats.frames_completed);
  printf("allocation failures: %u\n", stats.allocation_failures);
  printf("largest internal block: %zu bytes\n", stats.peak_block_size);

  mm_destroy(mm);
  return 0;
}