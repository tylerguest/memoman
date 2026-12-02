#define _POSIX_C_SOURCE 200809L

#include "memoman.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define ARENA_BYTES (1024u * 1024u)
#define TARGET_HZ 60u
#define FRAME_NS (1000000000ull / TARGET_HZ)
#define AUDIO_SAMPLES 512u
#define MAX_PARTICLES 512u

typedef struct particle_t {
  float x;
  float y;
  float vx;
  float vy;
} particle_t;

typedef enum command_kind_t {
  COMMAND_PARTICLES,
  COMMAND_AUDIO,
  COMMAND_UPLOAD
} command_kind_t;

typedef struct command_t {
  command_kind_t kind;
  void* data;
  size_t count;
  size_t bytes;
} command_t;

typedef struct demo_stats_t {
  uint64_t frames;
  uint64_t allocations;
  uint64_t frees;
  uint64_t allocation_failures;
  uint64_t particles_updated;
  uint64_t audio_samples_mixed;
  uint64_t upload_bytes;
  size_t peak_frame_bytes;
  size_t peak_block_size;
} demo_stats_t;

static volatile sig_atomic_t stop_requested = 0;
static uint8_t arena[ARENA_BYTES] __attribute__((aligned(16)));

static void on_sigint(int sig) {
  (void)sig;
  stop_requested = 1;
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ((uint64_t)ts.tv_sec * 1000000000ull) + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns) {
  struct timespec ts;

  ts.tv_sec = (time_t)(ns / 1000000000ull);
  ts.tv_nsec = (long)(ns % 1000000000ull);

  while (nanosleep(&ts, &ts) != 0 && !stop_requested) {}
}

static void sleep_until(uint64_t deadline_ns) {
  uint64_t current = now_ns();

  if (current < deadline_ns) {
    sleep_ns(deadline_ns - current);
  }
}

static void record_block(demo_stats_t* stats, void* ptr) {
  size_t block_size;
  if (!ptr) { return; }
  
  block_size = mm_block_size(ptr);

  if (block_size > stats->peak_block_size) {
    stats->peak_block_size = block_size;
  }
}

static void update_particles(particle_t* particles, size_t count) {
  for (size_t i = 0; i < count; i++) {
    particles[i].x += particles[i].vx;
    particles[i].y += particles[i].vy;
  }
}

static void mix_audio(float* samples, size_t count, unsigned frame) {
  float value = (float)(frame % 128u) / 128.0f;
  for (size_t i = 0; i < count; i++) { samples[i] = value; }
}

static int run_frame(mm_t mm, unsigned frame, demo_stats_t* stats) {
  size_t command_count = 3u;
  size_t particle_count = 64u + (frame % MAX_PARTICLES);
  size_t particle_bytes = particle_count * sizeof(particle_t);
  size_t audio_bytes = AUDIO_SAMPLES * sizeof(float);
  size_t upload_bytes = 1024u + ((frame % 8u) * 512u);
  size_t frame_bytes = 0u;

  command_t* commands = mm_malloc(mm, command_count * sizeof(*commands));
  particle_t* particles = mm_malloc(mm, particle_bytes);
  float* audio = mm_memalign(mm, 64u, audio_bytes);
  uint8_t* upload = mm_memalign(mm, 256u, upload_bytes);

  stats->allocations += 4u;

  if (!commands || !particles || !audio || !upload) {
    stats->allocation_failures++;
    if (upload) {
      mm_free(mm, upload);
      stats->frees++;
    }
    if (audio) {
      mm_free(mm, audio);
      stats->frees++;
    }
    if (particles) {
      mm_free(mm, particles);
      stats->frees++;
    }
    if (commands) {
      mm_free(mm, commands);
      stats->frees++;
    }
    return 0;
  }

  memset(commands, 0, command_count * sizeof(*commands));
  memset(particles, 0, particle_bytes);
  memset(upload, 0, upload_bytes);

  commands[0].kind = COMMAND_PARTICLES;
  commands[0].data = particles;
  commands[0].count = particle_count;
  commands[0].bytes = particle_bytes;

  commands[1].kind = COMMAND_AUDIO;
  commands[1].data = audio;
  commands[1].count = AUDIO_SAMPLES;
  commands[1].bytes = audio_bytes;

  commands[2].kind = COMMAND_UPLOAD;
  commands[2].data = upload;
  commands[2].count = upload_bytes;
  commands[2].bytes = upload_bytes;

  frame_bytes = (command_count * sizeof(*commands)) + particle_bytes + audio_bytes + upload_bytes;

  if (frame_bytes > stats->peak_frame_bytes) { stats->peak_frame_bytes = frame_bytes; }

  record_block(stats, commands);
  record_block(stats, particles);
  record_block(stats, audio);
  record_block(stats, upload);

  for (size_t i = 0; i < command_count; i++) {
    command_t* command = &commands[i];
    switch (command->kind) {
      case COMMAND_PARTICLES:
        update_particles((particle_t*)command->data, command->count);
        stats->particles_updated += command->count;
        break;
      case COMMAND_AUDIO:
        mix_audio((float*)command->data, command->count, frame);
        stats->audio_samples_mixed += command->count;
        break;
      case COMMAND_UPLOAD:
        stats->upload_bytes += command->bytes;
        break;
    }
  }

  mm_free(mm, upload);
  mm_free(mm, audio);
  mm_free(mm, particles);
  mm_free(mm, commands);

  stats->frees += 4u;
  stats->frames++;

  return mm_validate(mm);
}

static void print_stats(const demo_stats_t* stats, uint64_t seconds) {
  printf(
    "t=%llus frames=%llu allocs=%llu frees=%llu failures=%llu particles=%llu audio=%llu upload=%llu peak_frame=%zu peak_block=%zu\n",
    (unsigned long long)seconds,
    (unsigned long long)stats->frames,
    (unsigned long long)stats->allocations,
    (unsigned long long)stats->frees,
    (unsigned long long)stats->allocation_failures,
    (unsigned long long)stats->particles_updated,
    (unsigned long long)stats->audio_samples_mixed,
    (unsigned long long)stats->upload_bytes,
    stats->peak_frame_bytes,
    stats->peak_block_size
  );
}

int main(void) {
  mm_t mm;
  demo_stats_t stats = {0};
  uint64_t start_ns;
  uint64_t next_frame_ns;
  uint64_t next_report_ns;
  unsigned frame = 0u;

  signal(SIGINT, on_sigint);

  mm = mm_create_with_pool(arena, sizeof(arena));
  if (!mm) {
    fprintf(stderr, "failed to create memoman allocator\n");
    return 1;
  }

  printf("memoman realtime demo\n");
  printf("arena bytes: %u\n", ARENA_BYTES);
  printf("target rate: %u hz\n", TARGET_HZ);
  printf("press Ctrl-C to exit\n\n");

  start_ns = now_ns();
  next_frame_ns = start_ns;
  next_report_ns = start_ns + 1000000000ull;

  while (!stop_requested) {
    uint64_t current_ns;
    if (!run_frame(mm, frame, &stats)) {
      fprintf(stderr, "frame %u failed\n", frame);
      mm_destroy(mm);
      return 1;
    }

    frame++;
    next_frame_ns += FRAME_NS;
    current_ns = now_ns();

    if (current_ns >= next_report_ns) {
      uint64_t seconds = (current_ns - start_ns) / 1000000000ull;
      print_stats(&stats, seconds);
      next_report_ns += 1000000000ull;
    }
    sleep_until(next_frame_ns);
  }

  printf("\nshutting down...\n");

  /* The pool can only be removed once it is entirely free. */
  if (!mm_remove_pool(mm, mm_get_pool(mm))) {
    fprintf(stderr, "leak check failed: live allocations remain\n");
    mm_destroy(mm);
    return 1;
  }

  printf("leak check: ok\n");
  printf("frames completed: %llu\n", (unsigned long long)stats.frames);
  printf("allocation failures: %llu\n", (unsigned long long)stats.allocation_failures);

  mm_destroy(mm);
  return 0;
}