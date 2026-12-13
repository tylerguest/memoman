/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "raylib.h"
#include "memoman.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#define ARENA_BYTES (16u * 1024u * 1024u)
#define PARTICLES 768u
#define FRAME_ALLOCATIONS 32u
#define FRAMES_DEFAULT 900u
#define SCRATCH_BYTES 2048u

typedef enum { SYSTEM_ALLOCATOR, MEMOMAN_ALLOCATOR } backend_t;
typedef struct { float x, y, vx, vy; unsigned char shade; } particle_t;
typedef struct {
  uint64_t frame_p50_ns, frame_p95_ns, frame_p99_ns, frame_max_ns;
  uint64_t alloc_p50_ns, alloc_p95_ns, alloc_p99_ns, alloc_max_ns;
  uint64_t allocations, reallocations, frees, failures;
  uint64_t hash;
  uint64_t *frame_samples, *alloc_samples;
} result_t;
typedef struct { unsigned free_blocks, used_blocks; } heap_counts_t;

static unsigned char arena[ARENA_BYTES] __attribute__((aligned(64)));
static mm_t mm;
static backend_t backend;
static uint64_t allocations, reallocations, frees, failures;
void raylib_test_free(void *ptr);

void *raylib_test_malloc(size_t size) {
  allocations++;
  void *p = backend == MEMOMAN_ALLOCATOR ? mm_malloc(mm, size) : malloc(size);
  if (!p) failures++;
  return p;
}
void *raylib_test_calloc(size_t count, size_t size) {
  if (size && count > SIZE_MAX/size) { failures++; return NULL; }
  void *p = raylib_test_malloc(count*size);
  if (p) memset(p, 0, count*size);
  return p;
}
void *raylib_test_realloc(void *ptr, size_t size) {
  reallocations++;
  if (!ptr) return raylib_test_malloc(size);
  if (!size) { raylib_test_free(ptr); return NULL; }
  void *p = backend == MEMOMAN_ALLOCATOR ? mm_realloc(mm, ptr, size) : realloc(ptr, size);
  if (!p) failures++;
  return p;
}
void raylib_test_free(void *ptr) {
  if (!ptr) return;
  frees++;
  if (backend == MEMOMAN_ALLOCATOR) mm_free(mm, ptr); else free(ptr);
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec*1000000000ull + (uint64_t)ts.tv_nsec;
}
static void count_heap_block(void *ptr,size_t size,int used,void *user) {
  heap_counts_t *counts=(heap_counts_t*)user;
  (void)ptr; (void)size;
  if (used) counts->used_blocks++; else counts->free_blocks++;
}
static int cmp_u64(const void *a, const void *b) {
  uint64_t x=*(const uint64_t*)a, y=*(const uint64_t*)b;
  return (x>y)-(x<y);
}
static uint64_t percentile(uint64_t *samples, unsigned n, unsigned p) {
  qsort(samples, n, sizeof(*samples), cmp_u64);
  size_t i=((size_t)n*p+99u)/100u;
  if (!i) i=1;
  return samples[i-1u];
}
static void print_json_string(const char *s) {
  putchar('"');
  for (const unsigned char *p=(const unsigned char*)s; *p; p++) {
    if (*p=='"' || *p=='\\') { putchar('\\'); putchar(*p); }
    else if (*p<0x20) printf("\\u%04x", *p);
    else putchar(*p);
  }
  putchar('"');
}
static void allocator_start(backend_t b) {
  backend=b; allocations=reallocations=frees=failures=0; mm=NULL;
  if (backend == MEMOMAN_ALLOCATOR) {
    memset(arena, 0, sizeof(arena));
    mm=mm_create_with_pool(arena, sizeof(arena));
  }
}
static void draw_scene(particle_t *particles, unsigned frame, const char *label) {
  BeginDrawing();
  ClearBackground((Color){12, 17, 27, 255});
  for (unsigned i=0; i<PARTICLES; i++) {
    particle_t *p=&particles[i];
    float x=p->x + (float)((frame*(i%7u+1u))%13u)*0.15f;
    float y=p->y + (float)((frame*(i%5u+1u))%11u)*0.12f;
    Color c={(unsigned char)(70+p->shade),(unsigned char)(130+p->shade/2u),245,230};
    DrawCircleV((Vector2){x,y}, 2.0f+(float)(i%4u), c);
  }
  DrawText(label, 24, 22, 22, RAYWHITE);
  DrawText("Raylib rendered particle + allocator churn workload", 24, 52, 16, LIGHTGRAY);
  EndDrawing();
}
static int run_backend(backend_t b, unsigned frames, result_t *out) {
  allocator_start(b);
  if (b == MEMOMAN_ALLOCATOR && !mm) return 0;
  particle_t *particles=MemAlloc((unsigned int)(PARTICLES*sizeof(*particles)));
  if (!particles) return 0;
  uint64_t hash=1469598103934665603ull;
  for (unsigned i=0; i<PARTICLES; i++) {
    particles[i]=(particle_t){
      .x=30.0f+(float)((i*97u)% (unsigned)(GetScreenWidth()-60)),
      .y=100.0f+(float)((i*53u)% (unsigned)(GetScreenHeight()-130)),
      .vx=(float)(i%9u)*0.08f, .vy=(float)(i%7u)*0.06f,
      .shade=(unsigned char)(i%100u)};
  }
  uint64_t *frame_samples=calloc(frames,sizeof(uint64_t));
  uint64_t *alloc_samples=calloc(frames,sizeof(uint64_t));
  if (!frame_samples || !alloc_samples) return 0;
  char label[96];
  snprintf(label,sizeof(label),"Allocator: %s",b==SYSTEM_ALLOCATOR?"system malloc":"Memoman");
  for (unsigned frame=0; frame<frames && !WindowShouldClose(); frame++) {
    uint64_t start=now_ns();
    uint64_t alloc_start=start;
    /* Identical variable-size per-frame churn, followed by writes to exercise
       the returned memory. Rendering and presentation are timed separately. */
    unsigned char *scratch[FRAME_ALLOCATIONS]={0};
    size_t sizes[FRAME_ALLOCATIONS];
    for (unsigned i=0; i<FRAME_ALLOCATIONS; i++) {
      size_t n=128u+(size_t)((frame*37u+i*193u)%SCRATCH_BYTES);
      sizes[i]=n;
      scratch[i]=MemAlloc((unsigned int)n);
      if (!scratch[i]) {
        for (unsigned j=0; j<i; j++) MemFree(scratch[j]);
        return 0;
      }
      memset(scratch[i],(int)(frame+i),n);
      if (((frame+i)%4u)==0) {
        unsigned char *grown=MemRealloc(scratch[i],(unsigned int)(n+384u));
        if (!grown) {
          for (unsigned j=0; j<=i; j++) MemFree(scratch[j]);
          return 0;
        }
        scratch[i]=grown;
        scratch[i][n]=0x5a;
      }
    }
    for (unsigned i=0; i<FRAME_ALLOCATIONS; i++)
      hash=(hash ^ scratch[i][(frame*31u+i*17u)%sizes[i]])*1099511628211ull;
    /* Free in a fixed permutation to leave holes between short-lived sizes. */
    for (unsigned i=0; i<FRAME_ALLOCATIONS; i++) MemFree(scratch[(i*13u)%FRAME_ALLOCATIONS]);
    uint64_t alloc_end=now_ns();
    for (unsigned i=0; i<PARTICLES; i++) {
      particle_t *p=&particles[i];
      p->x += p->vx; p->y += p->vy;
      if (p->x<20 || p->x>GetScreenWidth()-20) p->vx=-p->vx;
      if (p->y<90 || p->y>GetScreenHeight()-20) p->vy=-p->vy;
    }
    draw_scene(particles,frame,label);
    uint64_t end=now_ns();
    frame_samples[frame]=end-start;
    alloc_samples[frame]=alloc_end-alloc_start;
  }
  MemFree(particles);
  unsigned actual=frames;
  if (WindowShouldClose()) {
    /* The benchmark normally exits on frame count; closing early invalidates
       the run rather than silently comparing different sample counts. */
    if (frames > 1) { free(frame_samples); free(alloc_samples); return 0; }
  }
  out->frame_p50_ns=percentile(frame_samples,actual,50);
  out->frame_p95_ns=percentile(frame_samples,actual,95);
  out->frame_p99_ns=percentile(frame_samples,actual,99);
  out->frame_max_ns=percentile(frame_samples,actual,100);
  out->alloc_p50_ns=percentile(alloc_samples,actual,50);
  out->alloc_p95_ns=percentile(alloc_samples,actual,95);
  out->alloc_p99_ns=percentile(alloc_samples,actual,99);
  out->alloc_max_ns=percentile(alloc_samples,actual,100);
  out->allocations=allocations; out->reallocations=reallocations; out->frees=frees;
  out->failures=failures; out->hash=hash;
  free(frame_samples); free(alloc_samples);
  if (b==MEMOMAN_ALLOCATOR) {
    heap_counts_t counts={0,0};
    mm_pool_t pool=mm_get_pool(mm);
    if (!mm_validate(mm) || !mm_validate_pool(pool)) return 0;
    mm_walk_pool(pool,count_heap_block,&counts);
    if (counts.used_blocks || counts.free_blocks!=1) return 0;
  }
  return failures==0;
}

int main(int argc,char **argv) {
  unsigned frames=FRAMES_DEFAULT;
  const char *raylib_commit=argc>2?argv[2]:"unknown";
  const char *cpu_model=argc>3?argv[3]:"unknown";
  if (argc>1) { char *end=NULL; unsigned long v=strtoul(argv[1],&end,10); if (!end||*end||v<120||v>100000) return 2; frames=(unsigned)v; }
  SetTraceLogLevel(LOG_NONE);
  SetConfigFlags(FLAG_WINDOW_RESIZABLE);
  InitWindow(1280,720,"Memoman x Raylib | allocator benchmark");
  if (!IsWindowReady()) return 2;
  SetTargetFPS(0);
  result_t system={0}, memoman={0};
  /* Both variants share one open window and alternate first position between
     launches through a stable process-id bit to reduce order bias. */
  int ok;
  if ((getpid()&1)==0) ok=run_backend(SYSTEM_ALLOCATOR,frames,&system)&&run_backend(MEMOMAN_ALLOCATOR,frames,&memoman);
  else ok=run_backend(MEMOMAN_ALLOCATOR,frames,&memoman)&&run_backend(SYSTEM_ALLOCATOR,frames,&system);
  /* Raylib's window/context allocations were made by the system backend at
     InitWindow time, so restore it before Raylib releases them. */
  allocator_start(SYSTEM_ALLOCATOR);
  CloseWindow();
  if (!ok) { fprintf(stderr,"windowed workload failed or was closed before completion\n"); return 1; }
  printf("{\"example\":\"raylib_windowed\",\"frames\":%u,\"resolution\":\"1280x720\",\"vsync\":false,\"raylib_version\":\"%s\",\"raylib_commit\":",frames,RAYLIB_VERSION);
  print_json_string(raylib_commit); printf(",\"cpu\":"); print_json_string(cpu_model); printf(",");
#define PRINT_RESULT(name,r) printf("\"%s\":{\"frame_p50_ns\":%" PRIu64 ",\"frame_p95_ns\":%" PRIu64 ",\"frame_p99_ns\":%" PRIu64 ",\"frame_max_ns\":%" PRIu64 ",\"alloc_p50_ns\":%" PRIu64 ",\"alloc_p95_ns\":%" PRIu64 ",\"alloc_p99_ns\":%" PRIu64 ",\"alloc_max_ns\":%" PRIu64 ",\"allocations\":%" PRIu64 ",\"reallocations\":%" PRIu64 ",\"frees\":%" PRIu64 ",\"failures\":%" PRIu64 ",\"hash\":\"%" PRIx64 "\"}",name,r.frame_p50_ns,r.frame_p95_ns,r.frame_p99_ns,r.frame_max_ns,r.alloc_p50_ns,r.alloc_p95_ns,r.alloc_p99_ns,r.alloc_max_ns,r.allocations,r.reallocations,r.frees,r.failures,r.hash)
  PRINT_RESULT("baseline",system); printf(","); PRINT_RESULT("memoman",memoman);
  printf(",\"all_ok\":%s}\n",(system.hash==memoman.hash)?"true":"false");
#undef PRINT_RESULT
  return system.hash==memoman.hash?0:1;
}
