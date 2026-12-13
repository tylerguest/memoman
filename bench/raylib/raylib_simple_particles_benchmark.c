/* SPDX-License-Identifier: Zlib
 * Adapted from raylib/examples/shapes/shapes_simple_particles.c
 * Original example: Copyright (c) 2025 Jordi Santonja (@JordSant)
 * Altered for deterministic allocator benchmarking. This is not the original.
 *
 * The origin of this software must not be misrepresented; you must not claim
 * that you wrote the original software. If you use this software in a product,
 * an acknowledgment in the product documentation would be appreciated but is
 * not required. Altered source versions must be plainly marked as such, and
 * must not be misrepresented as being the original software. This notice may
 * not be removed or altered from any source distribution.
 */
#define _POSIX_C_SOURCE 200809L
#include "raylib.h"
#include "memoman.h"
#include "allocator_hooks.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_PARTICLES 3000
#define DEFAULT_FRAMES 3000u
#define EMISSION_RATE 3 /* original control semantics: rate 3 emits 4/frame */
#define ARENA_BYTES (16u*1024u*1024u)

typedef enum { SYSTEM_ALLOCATOR, MEMOMAN_ALLOCATOR } backend_t;
typedef enum { WATER=0, SMOKE, FIRE } ParticleType;
typedef struct Particle {
  ParticleType type;
  Vector2 position, velocity;
  float radius;
  Color color;
  float lifeTime;
  bool alive;
} Particle;
typedef struct { int head, tail; Particle *buffer; } CircularBuffer;
typedef struct {
  uint64_t frame_p50_ns, frame_p95_ns, frame_p99_ns, frame_max_ns;
  uint64_t pool_alloc_ns, allocations, frees, failures, fingerprint;
  unsigned peak_queued, emitted, rejected;
} result_t;
typedef struct { unsigned free_blocks, used_blocks; } heap_counts_t;

static unsigned char arena[ARENA_BYTES] __attribute__((aligned(64)));
static backend_t active_backend;
static mm_t active_mm;
static uint64_t hook_allocations, hook_frees, hook_failures;
void raylib_test_free(void *ptr);

void *raylib_test_malloc(size_t size) {
  hook_allocations++;
  void *p=active_backend==MEMOMAN_ALLOCATOR?mm_malloc(active_mm,size):malloc(size);
  if (!p) hook_failures++;
  return p;
}
void *raylib_test_calloc(size_t count,size_t size) {
  if (size && count>SIZE_MAX/size) { hook_failures++; return NULL; }
  void *p=raylib_test_malloc(count*size);
  if (p) memset(p,0,count*size);
  return p;
}
void *raylib_test_realloc(void *ptr,size_t size) {
  if (!ptr) return raylib_test_malloc(size);
  if (!size) { raylib_test_free(ptr); return NULL; }
  void *p=active_backend==MEMOMAN_ALLOCATOR?mm_realloc(active_mm,ptr,size):realloc(ptr,size);
  if (!p) hook_failures++;
  return p;
}
void raylib_test_free(void *ptr) {
  if (!ptr) return;
  hook_frees++;
  if (active_backend==MEMOMAN_ALLOCATOR) mm_free(active_mm,ptr); else free(ptr);
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec;
}
static int cmp_u64(const void *a,const void *b) {
  uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;
  return (x>y)-(x<y);
}
static uint64_t percentile(uint64_t *v,unsigned n,unsigned p) {
  qsort(v,n,sizeof(*v),cmp_u64);
  size_t at=((size_t)n*p+99u)/100u;
  if (!at) at=1;
  return v[at-1u];
}
static void count_block(void *p,size_t size,int used,void *arg) {
  heap_counts_t *c=(heap_counts_t*)arg;
  (void)p; (void)size;
  if (used) c->used_blocks++; else c->free_blocks++;
}
static void backend_start(backend_t b) {
  active_backend=b; active_mm=NULL;
  hook_allocations=hook_frees=hook_failures=0;
  if (b==MEMOMAN_ALLOCATOR) {
    memset(arena,0,sizeof(arena));
    active_mm=mm_create_with_pool(arena,sizeof(arena));
  }
}
static uint32_t next_random(uint32_t *state) {
  uint32_t x=*state;
  x^=x<<13; x^=x>>17; x^=x<<5; *state=x;
  return x;
}
static Particle *add_particle(CircularBuffer *b,unsigned *rejected) {
  if (((b->head+1)%MAX_PARTICLES)==b->tail) { (*rejected)++; return NULL; }
  Particle *p=&b->buffer[b->head];
  b->head=(b->head+1)%MAX_PARTICLES;
  return p;
}
static void emit_particle(CircularBuffer *b,Vector2 origin,ParticleType type,uint32_t *rng,unsigned *rejected) {
  Particle *p=add_particle(b,rejected);
  if (!p) return;
  p->position=origin; p->alive=true; p->lifeTime=0; p->type=type;
  float speed=(float)(next_random(rng)%10u)/5.0f;
  if (type==WATER) { p->radius=5; p->color=BLUE; }
  else if (type==SMOKE) { p->radius=7; p->color=GRAY; }
  else { p->radius=10; p->color=YELLOW; speed/=10.0f; }
  float direction=(float)(next_random(rng)%360u);
  p->velocity=(Vector2){speed*cosf(direction*DEG2RAD),speed*sinf(direction*DEG2RAD)};
}
static void update_particles(CircularBuffer *b,int width,int height) {
  for (int i=b->tail;i!=b->head;i=(i+1)%MAX_PARTICLES) {
    Particle *p=&b->buffer[i];
    p->lifeTime+=1.0f/60.0f;
    if (p->type==WATER) {
      p->position.x+=p->velocity.x; p->velocity.y+=0.2f; p->position.y+=p->velocity.y;
    } else if (p->type==SMOKE) {
      p->position.x+=p->velocity.x; p->velocity.y-=0.05f; p->position.y+=p->velocity.y;
      p->radius+=0.5f; p->color.a-=4;
      if (p->color.a<4) p->alive=false;
    } else {
      p->position.x+=p->velocity.x+cosf(p->lifeTime*215.0f); p->velocity.y-=0.05f;
      p->position.y+=p->velocity.y; p->radius-=0.15f; p->color.g-=3;
      if (p->radius<=0.02f) p->alive=false;
    }
    if (p->position.x < -p->radius || p->position.x > width+p->radius ||
        p->position.y < -p->radius || p->position.y > height+p->radius) p->alive=false;
  }
}
static void update_tail(CircularBuffer *b) {
  while (b->tail!=b->head && !b->buffer[b->tail].alive) b->tail=(b->tail+1)%MAX_PARTICLES;
}
static uint64_t particle_hash(const Particle *p) {
  const unsigned char *bytes=(const unsigned char*)p;
  uint64_t h=1469598103934665603ull;
  for (size_t i=0;i<MAX_PARTICLES*sizeof(*p);i++) { h^=bytes[i]; h*=1099511628211ull; }
  return h;
}
static void draw_particles(CircularBuffer *b) {
  for (int i=b->tail;i!=b->head;i=(i+1)%MAX_PARTICLES) if (b->buffer[i].alive)
    DrawCircleV(b->buffer[i].position,b->buffer[i].radius,b->buffer[i].color);
}
static int run_backend(backend_t backend,unsigned frames,result_t *out) {
  backend_start(backend);
  if (backend==MEMOMAN_ALLOCATOR && !active_mm) return 0;
  uint64_t *samples=(uint64_t*)calloc(frames,sizeof(*samples));
  if (!samples) return 0;
  uint64_t before=now_ns();
  Particle *particles=(Particle*)RL_CALLOC(MAX_PARTICLES,sizeof(Particle));
  out->pool_alloc_ns=now_ns()-before;
  if (!particles) { free(samples); return 0; }
  CircularBuffer buffer={0,0,particles};
  uint32_t rng=0x4d454d4fu;
  unsigned emitted=0,rejected=0,peak_queued=0;
  for (unsigned frame=0;frame<frames;frame++) {
    if (WindowShouldClose()) { RL_FREE(particles); free(samples); return 0; }
    uint64_t start=now_ns();
    /* Match the sample's emission-rate control: rate 3 means four particles/frame. */
    ParticleType type=(ParticleType)((frame/450u)%3u);
    for (int i=0;i<=EMISSION_RATE;i++) {
      unsigned old_rejected=rejected;
      emit_particle(&buffer,(Vector2){GetScreenWidth()/2.0f,GetScreenHeight()/2.0f},type,&rng,&rejected);
      if (rejected==old_rejected) emitted++;
    }
    update_particles(&buffer,GetScreenWidth(),GetScreenHeight());
    update_tail(&buffer);
    unsigned queued=(unsigned)((buffer.head-buffer.tail+MAX_PARTICLES)%MAX_PARTICLES);
    if (queued>peak_queued) peak_queued=queued;
    BeginDrawing();
    ClearBackground(RAYWHITE);
    draw_particles(&buffer);
    DrawRectangle(5,5,440,86,Fade(SKYBLUE,0.7f));
    DrawText("raylib shapes_simple_particles",15,14,18,DARKBLUE);
    DrawText(backend==SYSTEM_ALLOCATOR?"Allocator: system calloc/free":"Allocator: Memoman pool",15,39,16,BLACK);
    DrawText(TextFormat("Fixed pool: %d | active: %u | frame: %u/%u",MAX_PARTICLES,queued,frame+1,frames),15,64,14,DARKGRAY);
    EndDrawing();
    samples[frame]=now_ns()-start;
  }
  out->fingerprint=particle_hash(particles);
  out->emitted=emitted; out->rejected=rejected; out->peak_queued=peak_queued;
  RL_FREE(particles);
  out->allocations=hook_allocations; out->frees=hook_frees; out->failures=hook_failures;
  out->frame_p50_ns=percentile(samples,frames,50);
  out->frame_p95_ns=percentile(samples,frames,95);
  out->frame_p99_ns=percentile(samples,frames,99);
  out->frame_max_ns=percentile(samples,frames,100);
  free(samples);
  if (backend==MEMOMAN_ALLOCATOR) {
    heap_counts_t counts={0,0}; mm_pool_t pool=mm_get_pool(active_mm);
    if (!mm_validate(active_mm)||!mm_validate_pool(pool)) return 0;
    mm_walk_pool(pool,count_block,&counts);
    if (counts.used_blocks||counts.free_blocks!=1) return 0;
  }
  return out->failures==0 && out->allocations==1 && out->frees==1;
}
static void print_result(const char *name,const result_t *r) {
  printf("\"%s\":{\"frame_p50_ns\":%" PRIu64 ",\"frame_p95_ns\":%" PRIu64
    ",\"frame_p99_ns\":%" PRIu64 ",\"frame_max_ns\":%" PRIu64
    ",\"pool_alloc_ns\":%" PRIu64 ",\"pool_bytes\":%zu,\"allocations\":%" PRIu64
    ",\"frees\":%" PRIu64 ",\"failures\":%" PRIu64
    ",\"peak_queued\":%u,\"emitted\":%u,\"rejected\":%u,\"fingerprint\":\"%" PRIx64 "\"}",
    name,r->frame_p50_ns,r->frame_p95_ns,r->frame_p99_ns,r->frame_max_ns,r->pool_alloc_ns,MAX_PARTICLES*sizeof(Particle),
    r->allocations,r->frees,r->failures,r->peak_queued,r->emitted,r->rejected,r->fingerprint);
}
int main(int argc,char **argv) {
  unsigned frames=DEFAULT_FRAMES;
  const char *raylib_commit=argc>2?argv[2]:"unknown";
  const char *cpu=argc>3?argv[3]:"unknown";
  if (argc>1) { char *end=NULL; unsigned long n=strtoul(argv[1],&end,10); if (!end||*end||n<120||n>100000) return 2; frames=(unsigned)n; }
  SetTraceLogLevel(LOG_NONE); SetConfigFlags(FLAG_WINDOW_RESIZABLE);
  InitWindow(1280,720,"Raylib simple particles | Memoman comparison");
  if (!IsWindowReady()) return 2;
  SetTargetFPS(0);
  result_t system={0},memoman={0}; int system_ok,memoman_ok;
  if (getpid()%2==0) {
    system_ok=run_backend(SYSTEM_ALLOCATOR,frames,&system);
    memoman_ok=run_backend(MEMOMAN_ALLOCATOR,frames,&memoman);
  } else {
    memoman_ok=run_backend(MEMOMAN_ALLOCATOR,frames,&memoman);
    system_ok=run_backend(SYSTEM_ALLOCATOR,frames,&system);
  }
  backend_start(SYSTEM_ALLOCATOR); CloseWindow();
  printf("{\"example\":\"raylib_simple_particles\",\"source\":\"shapes_simple_particles\",\"frames\":%u,\"capacity\":%d,\"emission_rate\":%d,\"raylib_commit\":\"%s\",\"cpu\":\"%s\",\"all_ok\":%s,",frames,MAX_PARTICLES,EMISSION_RATE,raylib_commit,cpu,
    system_ok&&memoman_ok&&system.fingerprint==memoman.fingerprint?"true":"false");
  print_result("baseline",&system);
  printf(","); print_result("memoman",&memoman); printf("}\n");
  return system_ok&&memoman_ok&&system.fingerprint==memoman.fingerprint?0:1;
}
