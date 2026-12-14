/* SPDX-License-Identifier: MIT */
/* Deterministic bounded-memory scene streaming workload: Memoman vs Conte TLSF. */
#define _POSIX_C_SOURCE 200809L
#include "memoman.h"
#include "third_party/tlsf/tlsf.h"

#ifndef MEMOMAN_ALIGN
#define MEMOMAN_ALIGN (2 * sizeof(size_t))
#endif

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAIN_ARENA_BYTES (256u*1024u)
#define SCENE_POOL_BYTES (512u*1024u)
#define CONTROL_BYTES 8192u
#define TOTAL_ARENA_BYTES (MAIN_ARENA_BYTES+SCENE_POOL_BYTES+2u*CONTROL_BYTES)
#define ASSET_COUNT 48u
#define OBJECT_COUNT 96u
#define SCENE_COUNT 8u
#define FRAMES_PER_SCENE 120u
#define FRAME_SAMPLES (SCENE_COUNT*FRAMES_PER_SCENE)

typedef enum { BACKEND_MEMOMAN, BACKEND_TLSF } backend_kind_t;
typedef enum { DOMAIN_MAIN, DOMAIN_SCENE } domain_t;
typedef struct { void *ptr; size_t size, align, block_bytes; int live; } allocation_t;
typedef struct { size_t size; unsigned char *data; } asset_t;
typedef struct { size_t free_blocks, used_blocks, free_bytes, largest_free; } shape_t;
typedef struct {
  unsigned scene;
  const char *phase;
  size_t live_requested_bytes, live_block_bytes;
  shape_t shape;
} phase_snapshot_t;
typedef struct {
  uint64_t frame_p50_ns, frame_p95_ns, frame_p99_ns, frame_p999_ns, frame_max_ns;
  uint64_t alloc_p50_ns, alloc_p95_ns, alloc_p99_ns, alloc_p999_ns, alloc_max_ns;
  uint64_t scene_load_p50_ns, scene_load_max_ns, scene_unload_p50_ns, scene_unload_max_ns;
  uint64_t pool_cycle_p50_ns, pool_cycle_max_ns;
  size_t peak_live_requested_bytes, peak_used_block_bytes;
  uint64_t alloc_calls, realloc_calls, free_calls, failures, scene_count;
  uint64_t fingerprint;
  double worst_free_shape;
  phase_snapshot_t phase_snapshots[SCENE_COUNT * 4u];
  size_t phase_snapshot_count;
} metrics_t;
typedef struct { size_t current_requested, peak_requested, current_blocks, peak_blocks; } live_t;

static unsigned char main_arena[MAIN_ARENA_BYTES] __attribute__((aligned(64)));
static unsigned char scene_arena[SCENE_POOL_BYTES] __attribute__((aligned(64)));
static unsigned char main_control[CONTROL_BYTES] __attribute__((aligned(64)));
static unsigned char scene_control[CONTROL_BYTES] __attribute__((aligned(64)));
static uint64_t frame_samples[FRAME_SAMPLES], alloc_samples[FRAME_SAMPLES];
static uint64_t load_samples[SCENE_COUNT], unload_samples[SCENE_COUNT], pool_samples[SCENE_COUNT];
static backend_kind_t active_kind;
static mm_t active_mm_main, active_mm_scene;
static mm_pool_t active_mm_scene_pool;
static tlsf_t active_tlsf_main, active_tlsf_scene;
static pool_t active_tlsf_main_pool, active_tlsf_scene_pool;
static live_t live_usage[2];
static metrics_t active_metrics;

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec;
}
static int cmp_u64(const void *a,const void *b) {
  uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;
  return (x>y)-(x<y);
}
static uint64_t percentile(const uint64_t *values,size_t n,unsigned p) {
  uint64_t copy[FRAME_SAMPLES];
  memcpy(copy,values,n*sizeof(*copy));
  qsort(copy,n,sizeof(*copy),cmp_u64);
  size_t scale=p>100u?1000u:100u;
  size_t at=((n*p)+scale-1u)/scale;
  if (!at) at=1;
  return copy[at-1u];
}
static uint32_t random_next(uint32_t *state) {
  uint32_t x=*state;
  x^=x<<13; x^=x>>17; x^=x<<5; *state=x;
  return *state=x;
}
static size_t hash_bytes(uint64_t *hash,const unsigned char *bytes,size_t n) {
  for (size_t i=0;i<n;i++) { *hash^=bytes[i]; *hash*=1099511628211ull; }
  return n;
}
static size_t block_bytes(void *ptr) {
  if (active_kind==BACKEND_MEMOMAN) return mm_block_size(ptr)+mm_alloc_overhead();
  return tlsf_block_size(ptr)+tlsf_alloc_overhead();
}
static void account_add(domain_t domain,size_t size,size_t blocks) {
  live_t *live=&live_usage[domain];
  live->current_requested+=size; live->current_blocks+=blocks;
  size_t requested=live_usage[0].current_requested+live_usage[1].current_requested;
  size_t used=live_usage[0].current_blocks+live_usage[1].current_blocks;
  if (requested>active_metrics.peak_live_requested_bytes) active_metrics.peak_live_requested_bytes=requested;
  if (used>active_metrics.peak_used_block_bytes) active_metrics.peak_used_block_bytes=used;
}
static void account_remove(domain_t domain,size_t size,size_t blocks) {
  live_usage[domain].current_requested-=size; live_usage[domain].current_blocks-=blocks;
}
static void *backend_alloc(domain_t domain,size_t size,size_t align) {
  void *p;
  active_metrics.alloc_calls++;
  if (active_kind==BACKEND_MEMOMAN) {
    mm_t mm=domain==DOMAIN_MAIN?active_mm_main:active_mm_scene;
    p=align>mm_align_size()?mm_memalign(mm,align,size):mm_malloc(mm,size);
  } else {
    tlsf_t tlsf=domain==DOMAIN_MAIN?active_tlsf_main:active_tlsf_scene;
    p=align>tlsf_align_size()?tlsf_memalign(tlsf,align,size):tlsf_malloc(tlsf,size);
  }
  if (!p) { active_metrics.failures++; return NULL; }
  account_add(domain,size,block_bytes(p));
  return p;
}
static void *backend_realloc(domain_t domain,void *ptr,size_t old_size,size_t old_blocks,size_t size) {
  if (!ptr) return backend_alloc(domain,size,16u);
  active_metrics.realloc_calls++;
  void *p=active_kind==BACKEND_MEMOMAN?mm_realloc(domain==DOMAIN_MAIN?active_mm_main:active_mm_scene,ptr,size):tlsf_realloc(domain==DOMAIN_MAIN?active_tlsf_main:active_tlsf_scene,ptr,size);
  if (!p) { active_metrics.failures++; return NULL; }
  account_remove(domain,old_size,old_blocks);
  account_add(domain,size,block_bytes(p));
  return p;
}
static void backend_free(domain_t domain,void *ptr,size_t size,size_t blocks) {
  if (!ptr) return;
  active_metrics.free_calls++;
  if (active_kind==BACKEND_MEMOMAN) mm_free(domain==DOMAIN_MAIN?active_mm_main:active_mm_scene,ptr);
  else tlsf_free(domain==DOMAIN_MAIN?active_tlsf_main:active_tlsf_scene,ptr);
  account_remove(domain,size,blocks);
}
static int backend_init(backend_kind_t kind) {
  memset(main_arena,0,sizeof(main_arena)); memset(scene_arena,0,sizeof(scene_arena));
  memset(main_control,0,sizeof(main_control)); memset(scene_control,0,sizeof(scene_control));
  memset(live_usage,0,sizeof(live_usage));
  memset(&active_metrics,0,sizeof(active_metrics));
  active_kind=kind; active_mm_main=NULL; active_mm_scene=NULL; active_mm_scene_pool=NULL;
  active_tlsf_main=NULL; active_tlsf_scene=NULL; active_tlsf_main_pool=NULL; active_tlsf_scene_pool=NULL;
  if (kind==BACKEND_MEMOMAN) {
    active_mm_main=mm_create(main_control); active_mm_scene=mm_create(scene_control);
    return active_mm_main && active_mm_scene && mm_add_pool(active_mm_main,main_arena,sizeof(main_arena));
  }
  active_tlsf_main=tlsf_create(main_control); active_tlsf_scene=tlsf_create(scene_control);
  if (!active_tlsf_main || !active_tlsf_scene) return 0;
  active_tlsf_main_pool=tlsf_add_pool(active_tlsf_main,main_arena,sizeof(main_arena));
  return active_tlsf_main_pool!=NULL;
}
static void walk_block(void *p,size_t size,int used,void *user) {
  shape_t *s=(shape_t*)user; (void)p;
  if (used) s->used_blocks++;
  else { s->free_blocks++; s->free_bytes+=size; if (size>s->largest_free) s->largest_free=size; }
}
static void scene_shape(shape_t *s) {
  memset(s,0,sizeof(*s));
  if (active_kind==BACKEND_MEMOMAN) mm_walk_pool(active_mm_scene_pool,walk_block,s);
  else tlsf_walk_pool(active_tlsf_scene_pool,walk_block,s);
}
static void record_phase_snapshot(unsigned scene,const char *phase) {
  if (active_metrics.phase_snapshot_count >= sizeof(active_metrics.phase_snapshots)/sizeof(active_metrics.phase_snapshots[0])) return;
  phase_snapshot_t *snap=&active_metrics.phase_snapshots[active_metrics.phase_snapshot_count++];
  snap->scene=scene; snap->phase=phase;
  snap->live_requested_bytes=live_usage[0].current_requested+live_usage[1].current_requested;
  snap->live_block_bytes=live_usage[0].current_blocks+live_usage[1].current_blocks;
  scene_shape(&snap->shape);
}
static int scene_pool_add(void) {
  if (active_kind==BACKEND_MEMOMAN) {
    active_mm_scene_pool=mm_add_pool(active_mm_scene,scene_arena,sizeof(scene_arena));
    return active_mm_scene_pool!=NULL;
  }
  active_tlsf_scene_pool=tlsf_add_pool(active_tlsf_scene,scene_arena,sizeof(scene_arena));
  return active_tlsf_scene_pool!=NULL;
}
static int scene_pool_check(void) {
  shape_t s; scene_shape(&s);
  if (s.used_blocks || s.free_blocks!=1) return 0;
  return active_kind==BACKEND_MEMOMAN?mm_validate_pool(active_mm_scene_pool):tlsf_check_pool(active_tlsf_scene_pool)==0;
}
static int scene_pool_remove(void) {
  if (!scene_pool_check()) return 0;
  if (active_kind==BACKEND_MEMOMAN) {
    if (!mm_remove_pool(active_mm_scene,active_mm_scene_pool)) return 0;
  } else tlsf_remove_pool(active_tlsf_scene,active_tlsf_scene_pool);
  active_mm_scene_pool=NULL; active_tlsf_scene_pool=NULL;
  return active_kind==BACKEND_MEMOMAN?mm_validate(active_mm_scene):tlsf_check(active_tlsf_scene)==0;
}
static void fill_data(void *ptr,size_t n,uint32_t seed) {
  unsigned char *p=(unsigned char*)ptr;
  for (size_t i=0;i<n;i++) p[i]=(unsigned char)(random_next(&seed)&0xffu);
}
static int allocate_asset(asset_t *asset,uint32_t *rng,unsigned idx) {
  asset->size=512u+(random_next(rng)%2048u);
  size_t align=(idx%5u==0)?64u:16u;
  asset->data=backend_alloc(DOMAIN_MAIN,asset->size,align);
  if (!asset->data) return 0;
  fill_data(asset->data,asset->size,*rng+idx);
  return 1;
}
static int run_frame(unsigned frame,unsigned scene,allocation_t *objects) {
  uint64_t start=now_ns(),alloc_start=start;
  size_t command_size=256u+((frame*197u+scene*31u)%1024u);
  size_t scratch_size=512u+((frame*137u+scene*521u)%3584u);
  void *commands=backend_alloc(DOMAIN_SCENE,command_size,16u);
  void *scratch=backend_alloc(DOMAIN_SCENE,scratch_size,64u);
  if (!commands||!scratch) {
    if (commands) backend_free(DOMAIN_SCENE,commands,command_size,block_bytes(commands));
    if (scratch) backend_free(DOMAIN_SCENE,scratch,scratch_size,block_bytes(scratch));
    return 0;
  }
  memset(commands,(int)(frame+scene),command_size);
  memset(scratch,(int)(frame^scene),scratch_size);
  uint64_t alloc_end=now_ns();
  for (size_t i=0;i<OBJECT_COUNT;i++) if (objects[i].live) {
    unsigned char *p=(unsigned char*)objects[i].ptr;
    size_t at=(frame*17u+i*29u)%objects[i].size;
    p[at]=(unsigned char)(p[at]+frame+i+scene);
  }
  uint64_t digest=0;
  hash_bytes(&digest,(const unsigned char*)scratch,scratch_size);
  active_metrics.fingerprint^=digest+(active_metrics.fingerprint<<6)+(active_metrics.fingerprint>>2);
  backend_free(DOMAIN_SCENE,scratch,scratch_size,block_bytes(scratch));
  backend_free(DOMAIN_SCENE,commands,command_size,block_bytes(commands));
  size_t at=(size_t)scene*FRAMES_PER_SCENE+frame;
  alloc_samples[at]=alloc_end-alloc_start;
  frame_samples[at]=now_ns()-start;
  return 1;
}
static int run_scene(unsigned scene,asset_t *assets,allocation_t *objects,uint32_t *rng) {
  uint64_t pool_start=now_ns();
  if (!scene_pool_add()) return 0;
  pool_samples[scene]=now_ns()-pool_start;
  uint64_t load_start=now_ns();
  memset(objects,0,sizeof(allocation_t)*OBJECT_COUNT);
  for (size_t i=0;i<OBJECT_COUNT;i++) {
    size_t size=96u+(random_next(rng)%3000u);
    size_t align=(i%7u==0)?64u:16u;
    void *p=backend_alloc(DOMAIN_SCENE,size,align);
    if (!p) return 0;
    fill_data(p,size,random_next(rng));
    objects[i]=(allocation_t){p,size,align,block_bytes(p),1};
  }
  /* Simulate per-scene asset growth while preserving the original prefix. */
  for (size_t i=0;i<OBJECT_COUNT;i+=11u) {
    allocation_t *e=&objects[i];
    size_t old_size=e->size, next=old_size+128u+(random_next(rng)%512u);
    unsigned char prefix[16]; memcpy(prefix,e->ptr,sizeof(prefix));
    void *p=backend_realloc(DOMAIN_SCENE,e->ptr,e->size,e->block_bytes,next);
    if (!p || memcmp(prefix,p,sizeof(prefix))!=0) return 0;
    fill_data((unsigned char*)p+old_size,next-old_size,random_next(rng));
    e->ptr=p; e->size=next; e->block_bytes=block_bytes(p);
  }
  load_samples[scene]=now_ns()-load_start;
  record_phase_snapshot(scene,"scene_loaded");
  shape_t shape; scene_shape(&shape);
  double ratio=shape.free_bytes?(double)shape.largest_free/(double)shape.free_bytes:1.0;
  if (ratio<active_metrics.worst_free_shape || active_metrics.scene_count==0) active_metrics.worst_free_shape=ratio;
  unsigned live_count=OBJECT_COUNT;
  for (unsigned frame=0;frame<FRAMES_PER_SCENE;frame++) {
    if (frame==40u) {
      for (size_t i=0;i<OBJECT_COUNT;i+=3u) if (objects[i].live) {
        backend_free(DOMAIN_SCENE,objects[i].ptr,objects[i].size,objects[i].block_bytes); objects[i].live=0; live_count--;
      }
      for (size_t i=OBJECT_COUNT;i-->0;) if (!objects[i].live && i%6u==0) {
        size_t size=192u+(random_next(rng)%2048u),align=(i%2u)?16u:64u;
        void *p=backend_alloc(DOMAIN_SCENE,size,align); if (!p) return 0;
        fill_data(p,size,random_next(rng)); objects[i]=(allocation_t){p,size,align,block_bytes(p),1}; live_count++;
      }
      scene_shape(&shape);
      ratio=shape.free_bytes?(double)shape.largest_free/(double)shape.free_bytes:1.0;
      if (ratio<active_metrics.worst_free_shape) active_metrics.worst_free_shape=ratio;
      record_phase_snapshot(scene,"mid_churn");
    }
    if (frame==80u) for (size_t i=1;i<OBJECT_COUNT;i+=5u) if (objects[i].live) {
      allocation_t *e=&objects[i]; size_t old_size=e->size,next=old_size+64u+(random_next(rng)%256u);
      unsigned char prefix[16]; memcpy(prefix,e->ptr,sizeof(prefix));
      void *p=backend_realloc(DOMAIN_SCENE,e->ptr,e->size,e->block_bytes,next);
      if (!p || memcmp(prefix,p,sizeof(prefix))!=0) return 0;
      fill_data((unsigned char*)p+old_size,next-old_size,random_next(rng));
      e->ptr=p; e->size=next; e->block_bytes=block_bytes(p);
    }
    if (frame==80u) record_phase_snapshot(scene,"late_churn");
    if (!run_frame(frame,scene,objects)) return 0;
  }
  (void)live_count;
  /* Touch persistent assets and scene contents into a common correctness digest. */
  for (size_t i=0;i<ASSET_COUNT;i++) hash_bytes(&active_metrics.fingerprint,assets[i].data,assets[i].size);
  for (size_t i=0;i<OBJECT_COUNT;i++) if (objects[i].live)
    hash_bytes(&active_metrics.fingerprint,objects[i].ptr,objects[i].size);
  record_phase_snapshot(scene,"pre_unload");
  uint64_t unload_start=now_ns();
  for (size_t i=0;i<OBJECT_COUNT;i++) if (objects[i].live) {
    backend_free(DOMAIN_SCENE,objects[i].ptr,objects[i].size,objects[i].block_bytes); objects[i].live=0;
  }
  unload_samples[scene]=now_ns()-unload_start;
  uint64_t pool_remove_start=now_ns();
  if (!scene_pool_remove()) return 0;
  pool_samples[scene]+=now_ns()-pool_remove_start;
  active_metrics.scene_count++;
  return 1;
}
static int validate_main_empty(void) {
  shape_t s={0};
  if (active_kind==BACKEND_MEMOMAN) {
    if (!mm_validate(active_mm_main) || !mm_validate(active_mm_scene) || mm_get_pool(active_mm_scene)!=NULL) return 0;
    mm_walk_pool(mm_get_pool(active_mm_main),walk_block,&s);
  } else {
    if (tlsf_check(active_tlsf_main)!=0 || tlsf_check(active_tlsf_scene)!=0 || active_tlsf_scene_pool!=NULL) return 0;
    tlsf_walk_pool(active_tlsf_main_pool,walk_block,&s);
  }
  return s.used_blocks==0 && s.free_blocks==1 &&
    live_usage[0].current_requested==0 && live_usage[0].current_blocks==0 &&
    live_usage[1].current_requested==0 && live_usage[1].current_blocks==0;
}
static int run_backend(backend_kind_t kind,metrics_t *out) {
  if (!backend_init(kind)) return 0;
  asset_t assets[ASSET_COUNT]={{0}};
  allocation_t objects[OBJECT_COUNT]={{0}};
  uint32_t rng=0x6d656d6fu;
  for (unsigned i=0;i<ASSET_COUNT;i++) if (!allocate_asset(&assets[i],&rng,i)) return 0;
  for (unsigned scene=0;scene<SCENE_COUNT;scene++)
    if (!run_scene(scene,assets,objects,&rng)) return 0;
  for (size_t i=0;i<ASSET_COUNT;i++) backend_free(DOMAIN_MAIN,assets[i].data,assets[i].size,block_bytes(assets[i].data));
  int valid=validate_main_empty();
  size_t n=FRAME_SAMPLES;
  active_metrics.frame_p50_ns=percentile(frame_samples,n,50);
  active_metrics.frame_p95_ns=percentile(frame_samples,n,95);
  active_metrics.frame_p99_ns=percentile(frame_samples,n,99);
  active_metrics.frame_p999_ns=percentile(frame_samples,n,999);
  active_metrics.frame_max_ns=percentile(frame_samples,n,100);
  active_metrics.alloc_p50_ns=percentile(alloc_samples,n,50);
  active_metrics.alloc_p95_ns=percentile(alloc_samples,n,95);
  active_metrics.alloc_p99_ns=percentile(alloc_samples,n,99);
  active_metrics.alloc_p999_ns=percentile(alloc_samples,n,999);
  active_metrics.alloc_max_ns=percentile(alloc_samples,n,100);
  active_metrics.scene_load_p50_ns=percentile(load_samples,SCENE_COUNT,50);
  active_metrics.scene_load_max_ns=percentile(load_samples,SCENE_COUNT,100);
  active_metrics.scene_unload_p50_ns=percentile(unload_samples,SCENE_COUNT,50);
  active_metrics.scene_unload_max_ns=percentile(unload_samples,SCENE_COUNT,100);
  active_metrics.pool_cycle_p50_ns=percentile(pool_samples,SCENE_COUNT,50);
  active_metrics.pool_cycle_max_ns=percentile(pool_samples,SCENE_COUNT,100);
  *out=active_metrics;
  return valid && active_metrics.failures==0 && active_metrics.scene_count==SCENE_COUNT;
}
static void print_metrics(const metrics_t *m) {
  printf("{\"frame_p50_ns\":%" PRIu64 ",\"frame_p95_ns\":%" PRIu64 ",\"frame_p99_ns\":%" PRIu64 ",\"frame_p999_ns\":%" PRIu64 ",\"frame_max_ns\":%" PRIu64
    ",\"alloc_p50_ns\":%" PRIu64 ",\"alloc_p95_ns\":%" PRIu64 ",\"alloc_p99_ns\":%" PRIu64 ",\"alloc_p999_ns\":%" PRIu64 ",\"alloc_max_ns\":%" PRIu64
    ",\"scene_load_p50_ns\":%" PRIu64 ",\"scene_load_max_ns\":%" PRIu64 ",\"scene_unload_p50_ns\":%" PRIu64 ",\"scene_unload_max_ns\":%" PRIu64 ",\"pool_cycle_p50_ns\":%" PRIu64 ",\"pool_cycle_max_ns\":%" PRIu64
    ",\"peak_live_requested_bytes\":%zu,\"peak_used_block_bytes\":%zu,\"alloc_calls\":%" PRIu64 ",\"realloc_calls\":%" PRIu64 ",\"free_calls\":%" PRIu64 ",\"failures\":%" PRIu64 ",\"scenes\":%" PRIu64 ",\"worst_free_shape\":%.6f,\"fingerprint\":\"%" PRIx64 "\"",
    m->frame_p50_ns,m->frame_p95_ns,m->frame_p99_ns,m->frame_p999_ns,m->frame_max_ns,
    m->alloc_p50_ns,m->alloc_p95_ns,m->alloc_p99_ns,m->alloc_p999_ns,m->alloc_max_ns,
    m->scene_load_p50_ns,m->scene_load_max_ns,m->scene_unload_p50_ns,m->scene_unload_max_ns,m->pool_cycle_p50_ns,m->pool_cycle_max_ns,
    m->peak_live_requested_bytes,m->peak_used_block_bytes,m->alloc_calls,m->realloc_calls,m->free_calls,m->failures,m->scene_count,m->worst_free_shape,m->fingerprint);
  printf(",\"phase_snapshots\":[");
  for (size_t i=0;i<m->phase_snapshot_count;i++) {
    const phase_snapshot_t *s=&m->phase_snapshots[i];
    if (i) putchar(',');
    printf("{\"scene\":%u,\"phase\":\"%s\",\"live_requested_bytes\":%zu,\"live_block_bytes\":%zu,\"free_blocks\":%zu,\"used_blocks\":%zu,\"free_bytes\":%zu,\"largest_free_bytes\":%zu}",
      s->scene,s->phase,s->live_requested_bytes,s->live_block_bytes,s->shape.free_blocks,s->shape.used_blocks,s->shape.free_bytes,s->shape.largest_free);
  }
  printf("]}");
}
int main(int argc,char **argv) {
  metrics_t memoman,tlsf;
  if (mm_size()>CONTROL_BYTES || tlsf_size()>CONTROL_BYTES) {
    fprintf(stderr,"control structure exceeds its fixed reservation\n");
    return 2;
  }
  int mm_ok,tlsf_ok;
  if (argc>1 && atoi(argv[1])%2) {
    tlsf_ok=run_backend(BACKEND_TLSF,&tlsf);
    mm_ok=run_backend(BACKEND_MEMOMAN,&memoman);
  } else {
    mm_ok=run_backend(BACKEND_MEMOMAN,&memoman);
    tlsf_ok=run_backend(BACKEND_TLSF,&tlsf);
  }
  int same=memoman.fingerprint==tlsf.fingerprint && memoman.failures==tlsf.failures;
  printf("{\"example\":\"scene_stream\",\"memoman_align\":%u,\"memoman_max_block_log2\":%u,\"memoman_sl_log2\":%u,\"arena_bytes\":%u,\"control_reserved_bytes\":%u,\"memoman_control_bytes\":%zu,\"tlsf_control_bytes\":%zu,\"main_arena_bytes\":%u,\"scene_pool_bytes\":%u,\"assets\":%u,\"objects\":%u,\"scenes\":%u,\"frames_per_scene\":%u,\"tlsf_commit\":\"deff9ab\",\"all_ok\":%s,\"memoman\":",
    (unsigned)MEMOMAN_ALIGN,(unsigned)MEMOMAN_MAX_BLOCK_LOG2,(unsigned)MEMOMAN_SL_LOG2,TOTAL_ARENA_BYTES,2u*CONTROL_BYTES,mm_size()*2u,tlsf_size()*2u,MAIN_ARENA_BYTES,SCENE_POOL_BYTES,ASSET_COUNT,OBJECT_COUNT,SCENE_COUNT,FRAMES_PER_SCENE,mm_ok&&tlsf_ok&&same?"true":"false");
  print_metrics(&memoman); printf(",\"tlsf\":"); print_metrics(&tlsf); puts("}");
  return mm_ok&&tlsf_ok&&same?0:1;
}
