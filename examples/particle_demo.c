#define _POSIX_C_SOURCE 200809L

#include "memoman.h"
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define ARENA_BYTES (1024u * 1024u)
#define SCREEN_W 78u
#define SCREEN_H 22u
#define MAX_PARTICLES 384u
#define TARGET_HZ 30u
#define FRAME_NS (1000000000ull / TARGET_HZ)

typedef struct particle_t {
  float x;
  float y;
  float vx;
  float vy;
  unsigned age;
} particle_t;

typedef struct draw_cmd_t {
  unsigned x;
  unsigned y;
  char glyph;
} draw_cmd_t;

typedef struct demo_stats_t {
  uint64_t frames;
  uint64_t allocations;
  uint64_t frees;
  uint64_t allocation_failures;
  uint64_t missed_frames;
  size_t peak_frame_bytes;
  size_t peak_block_size;
} demo_stats_t;

static volatile sig_atomic_t stop_requested = 0;
static uint8_t arena[ARENA_BYTES] __attribute__((aligned(16)));
static particle_t particles[MAX_PARTICLES];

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
  while (nanosleep(&ts, &ts) != 0 && !stop_requested) {
  }
}

static void sleep_until(uint64_t deadline_ns, demo_stats_t* stats) {
  uint64_t current = now_ns();
  if (current < deadline_ns) {
    sleep_ns(deadline_ns - current);
  } else { stats->missed_frames++; }
}

static uint32_t rand_next(uint32_t* state) {
  *state = (*state * 1664525u) + 1013904223u;
  return *state;
}

static float rand_float(uint32_t* state, float min, float max) {
  uint32_t value = rand_next(state);
  float unit = (float)(value & 0xffffu) / 65535.0f;
  return min + ((max-min)*unit);
}

static void init_particles(void) {
  uint32_t rng = 0x12345678u;

  for (size_t i = 0; i < MAX_PARTICLES; i++) {
    particles[i].x = rand_float(&rng, 1.0f, (float)(SCREEN_W - 2u));
    particles[i].y = rand_float(&rng, 1.0f, (float)(SCREEN_H - 2u));
    particles[i].vx = rand_float(&rng, -0.35f, 0.35f);
    particles[i].vy = rand_float(&rng, -0.18f, 0.18f);
    particles[i].age = (unsigned)(rand_next(&rng)%1000u);
  }
}

static void update_particles(void) {
  for (size_t i = 0; i < MAX_PARTICLES; i++) {
    particle_t* p = &particles[i];
    
    p->x += p->vx;
    p->y += p->vy;
    p->age++;

    if (p->x < 1.0f) {
      p->x = 1.0f;
      p->vx = -p->vx;
    }

    if (p->x > (float)(SCREEN_W - 2u)) {
      p->x = (float)(SCREEN_W - 2u);
      p->vx = -p->vx;
    }

    if (p->y < 1.0f) {
      p->y = 1.0f;
      p->vy = -p->vy;
    }

    if (p->y > (float)(SCREEN_H - 2u)) {
      p->y = (float)(SCREEN_H - 2u);
      p->vy = -p->vy;
    }
  }
}

static char particle_glyph(const particle_t* p) {
  unsigned phase = p->age % 24u;
  if (phase < 6u) return '.';
  if (phase < 12u) return 'o';
  if (phase < 18u) return '*';
  return '@';
}

static void record_block(demo_stats_t* stats, void* ptr) {
  size_t block_size;
  if (!ptr) { return; }
  block_size = mm_block_size(ptr);
  if (block_size > stats->peak_block_size) { stats->peak_block_size = block_size; }
}

static int build_frame(mm_t mm, demo_stats_t* stats, char** screen_out, draw_cmd_t** commands_out, uint8_t** upload_out) {
  size_t screen_bytes = SCREEN_W * SCREEN_H;
  size_t command_bytes = MAX_PARTICLES * sizeof(draw_cmd_t);
  size_t upload_bytes = screen_bytes;
  size_t frame_bytes = screen_bytes + command_bytes + upload_bytes;

  char* screen = mm_malloc(mm, screen_bytes);
  draw_cmd_t* commands = mm_malloc(mm, command_bytes);
  uint8_t* upload = mm_memalign(mm, 64u, upload_bytes);

  stats->allocations += 3u;

  if (!screen || !commands || !upload) {
    stats->allocation_failures++;

    if (upload) {
      mm_free(mm, upload);
      stats->frees++;
    }

    if (commands) {
      mm_free(mm, commands);
      stats->frees++;
    }

    if (screen) {
      mm_free(mm, screen);
      stats->frees++;
    }
    
    return 0;
  }

  memset(screen, ' ', screen_bytes);
  memset(upload, 0, upload_bytes);

  for (size_t i = 0; i < MAX_PARTICLES; i++) {
    unsigned x = (unsigned)particles[i].x;
    unsigned y = (unsigned)particles[i].y;

    commands[i].x = x;
    commands[i].y = y;
    commands[i].glyph = particle_glyph(&particles[i]);
  }

  for (size_t i = 0; i < MAX_PARTICLES; i++) {
    draw_cmd_t* cmd = &commands[i];
    if (cmd->x < SCREEN_W && cmd->y < SCREEN_H) {
      screen[(cmd->y * SCREEN_W) + cmd->x] = cmd->glyph;
    }
  }

  memcpy(upload, screen, screen_bytes);

  if (frame_bytes > stats->peak_frame_bytes) { stats->peak_frame_bytes = frame_bytes; }

  record_block(stats, screen);
  record_block(stats, commands);
  record_block(stats, upload);

  *screen_out = screen;
  *commands_out = commands;
  *upload_out = upload;
  return 1;
}

static void draw_screen(const char* screen, const demo_stats_t* stats) {
  printf("\033[H");
  printf("memoman particle arena demo                                      Ctrl-C to exit\n");
  printf(
    "arena=%uB fps=%u frames=%llu allocs=%llu frees=%llu failures=%llu missed=%llu\n",
    ARENA_BYTES,
    TARGET_HZ,
    (unsigned long long)stats->frames,
    (unsigned long long)stats->allocations,
    (unsigned long long)stats->frees,
    (unsigned long long)stats->allocation_failures,
    (unsigned long long)stats->missed_frames
  );
  printf(
    "particles=%u peak_frame=%zuB peak_block=%zuB\n",
    MAX_PARTICLES,
    stats->peak_frame_bytes,
    stats->peak_block_size
  );
  putchar('+');
  for (size_t x = 0; x < SCREEN_W; x++) {
    putchar('-');
  }
  puts("+");
  for (size_t y = 0; y < SCREEN_H; y++) {
    putchar('|');
    for (size_t x = 0; x < SCREEN_W; x++) {
      putchar(screen[(y * SCREEN_W) + x]);
    }
    puts("|");
  }
  putchar('+');
  for (size_t x = 0; x < SCREEN_W; x++) {
    putchar('-');
  }
  puts("+");
  fflush(stdout);
}

static int run_frame(mm_t mm, demo_stats_t* stats) {
  char* screen = NULL;
  draw_cmd_t* commands = NULL;
  uint8_t* upload = NULL;
  update_particles();
  if (!build_frame(mm, stats, &screen, &commands, &upload)) {
    return 0;
  }
  draw_screen(screen, stats);
  mm_free(mm, upload);
  mm_free(mm, commands);
  mm_free(mm, screen);
  stats->frees += 3u;
  stats->frames++;
  return mm_validate(mm);
}

int main(void) {
  mm_t mm;
  demo_stats_t stats = {0};
  uint64_t next_frame_ns;
  signal(SIGINT, on_sigint);
  mm = mm_create_with_pool(arena, sizeof(arena));
  if (!mm) {
    fprintf(stderr, "failed to create memoman allocator\n");
    return 1;
  }
  init_particles();
  printf("\033[2J");
  printf("\033[?25l");
  fflush(stdout);
  next_frame_ns = now_ns();
  while (!stop_requested) {
    if (!run_frame(mm, &stats)) {
      fprintf(stderr, "\nframe failed\n");
      printf("\033[?25h");
      mm_destroy(mm);
      return 1;
    }
    next_frame_ns += FRAME_NS;
    sleep_until(next_frame_ns, &stats);
  }
  printf("\033[?25h");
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
