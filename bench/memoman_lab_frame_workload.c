/* SPDX-License-Identifier: MIT */
/* Deterministic game-frame workload replayed independently on all lab backends. */
#define _POSIX_C_SOURCE 200809L
#include "alloc_api.h"
#include "third_party/tlsf/tlsf.h"
#include "third_party/o1heap/o1heap/o1heap.h"
#include "../src/memoman.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BUDGET (4u*1024u*1024u)
#define COMMON_ALIGNMENT (2u*sizeof(void *))
#define FRAMES 1200u
#define ENTITY_SLOTS 2048u
#define TRANSIENTS 64u
#define MAX_SAMPLES 200000u
#define BACKENDS 4

extern const bench_alloc_t bench_memoman, bench_tlsf, bench_rlsf, bench_o1heap;
static const bench_alloc_t *const allocators[BACKENDS]={&bench_memoman,&bench_tlsf,&bench_rlsf,&bench_o1heap};
static _Alignas(64) unsigned char arenas[BACKENDS][BUDGET];
typedef struct { void *p; size_t n; uint8_t tag; unsigned end_frame; } object_t;
typedef struct { uint64_t *v; size_t n; } samples_t;
typedef struct { void *state; size_t live,peak,ops,oom,align_miss,data_errors,integrity_errors; uint64_t frames_ok; int initialized; } result_t;

static uint64_t rng_next(uint64_t *s) { *s^=*s<<13; *s^=*s>>7; *s^=*s<<17; return *s; }
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec; }
static int check(const object_t *o) { const uint8_t *p=o->p; for(size_t i=0;i<o->n;i++) if(p[i]!=o->tag) return 0; return 1; }
static void sample(samples_t *s,uint64_t n) { if(s->n<MAX_SAMPLES)s->v[s->n++]=n; }
static int cmp64(const void *a,const void *b) { uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b; return (x>y)-(x<y); }
static uint64_t pct(samples_t *s,unsigned p) { if(!s->n)return 0; qsort(s->v,s->n,sizeof(*s->v),cmp64); size_t i=(s->n*p+99)/100; if(!i)i=1; if(i>s->n)i=s->n; return s->v[i-1]; }

static int run_backend(size_t b,uint64_t seed,result_t *r,samples_t *alloc_s,samples_t *free_s,samples_t *frame_s) {
  memset(&arenas[b],0,sizeof(arenas[b]));
  size_t control=allocators[b]->overhead();
  size_t arena_len=BUDGET;
  /* rlsf's bridge control object is outside the caller arena; charge it to the same total budget. */
  if(b==2) arena_len=control<BUDGET?BUDGET-control:0;
  r->state=allocators[b]->init(arenas[b],arena_len);
  if(!r->state)return 0;
  r->initialized=1;
  object_t entities[ENTITY_SLOTS]={0};
  uint64_t state=seed?seed:1;
  uint64_t frame_start=now_ns();
  for(unsigned frame=1;frame<=FRAMES;frame++) {
    frame_start=now_ns();
    for(size_t i=0;i<ENTITY_SLOTS;i++) if(entities[i].p&&entities[i].end_frame<=frame) {
      if(!check(&entities[i])){r->data_errors++;}
      uint64_t t=now_ns(); allocators[b]->free(r->state,entities[i].p,entities[i].n,COMMON_ALIGNMENT); sample(free_s,now_ns()-t);
      r->live-=entities[i].n; entities[i]=(object_t){0};
    }
    unsigned spawns=4+(unsigned)(rng_next(&state)%5);
    for(unsigned k=0;k<spawns;k++) {
      size_t slot=(size_t)(rng_next(&state)%ENTITY_SLOTS);
      if(entities[slot].p)continue;
      object_t o={0}; o.n=64+(size_t)(rng_next(&state)%961); o.tag=(uint8_t)(rng_next(&state)|1); o.end_frame=frame+1+(unsigned)(rng_next(&state)%300);
      uint64_t t=now_ns(); o.p=allocators[b]->alloc(r->state,o.n,COMMON_ALIGNMENT); sample(alloc_s,now_ns()-t); r->ops++;
      if(!o.p){r->oom++;continue;} if((uintptr_t)o.p%COMMON_ALIGNMENT)r->align_miss++;
      memset(o.p,o.tag,o.n); entities[slot]=o; r->live+=o.n; if(r->live>r->peak)r->peak=r->live;
    }
    object_t trans[TRANSIENTS]={0}; unsigned nt=12+(unsigned)(rng_next(&state)%28);
    for(unsigned k=0;k<nt;k++) {
      trans[k].n=16+(size_t)(rng_next(&state)%496); trans[k].tag=(uint8_t)(rng_next(&state)|1);
      uint64_t t=now_ns(); trans[k].p=allocators[b]->alloc(r->state,trans[k].n,COMMON_ALIGNMENT); sample(alloc_s,now_ns()-t); r->ops++;
      if(!trans[k].p){r->oom++;continue;} if((uintptr_t)trans[k].p%COMMON_ALIGNMENT)r->align_miss++;
      memset(trans[k].p,trans[k].tag,trans[k].n); r->live+=trans[k].n; if(r->live>r->peak)r->peak=r->live;
    }
    /* A per-frame command buffer that grows through the shared alloc/free API. */
    object_t cmd={.n=256,.tag=0xc3}; cmd.p=allocators[b]->alloc(r->state,cmd.n,COMMON_ALIGNMENT); r->ops++;
    if(cmd.p) { if((uintptr_t)cmd.p%COMMON_ALIGNMENT)r->align_miss++;memset(cmd.p,cmd.tag,cmd.n); r->live+=cmd.n;if(r->live>r->peak)r->peak=r->live;unsigned grows=1+(unsigned)(rng_next(&state)%4);
      for(unsigned g=0;g<grows;g++){size_t nn=cmd.n*2; uint64_t t=now_ns(); void *q=allocators[b]->alloc(r->state,nn,COMMON_ALIGNMENT); sample(alloc_s,now_ns()-t); r->ops++;
        if(!q){r->oom++;break;} if((uintptr_t)q%COMMON_ALIGNMENT)r->align_miss++; if(!check(&cmd))r->data_errors++; memcpy(q,cmd.p,cmd.n); memset((uint8_t*)q+cmd.n,cmd.tag,nn-cmd.n);
        t=now_ns();allocators[b]->free(r->state,cmd.p,cmd.n,COMMON_ALIGNMENT);sample(free_s,now_ns()-t); cmd.p=q;r->live+=nn-cmd.n;cmd.n=nn;if(r->live>r->peak)r->peak=r->live;
      }
    } else r->oom++;
    for(unsigned k=0;k<nt;k++)if(trans[k].p){if(!check(&trans[k]))r->data_errors++;uint64_t t=now_ns();allocators[b]->free(r->state,trans[k].p,trans[k].n,COMMON_ALIGNMENT);sample(free_s,now_ns()-t);r->live-=trans[k].n;}
    if(cmd.p){uint64_t t=now_ns();allocators[b]->free(r->state,cmd.p,cmd.n,COMMON_ALIGNMENT);sample(free_s,now_ns()-t);r->live-=cmd.n;}
    sample(frame_s,now_ns()-frame_start); r->frames_ok++;
    if(b==0&&!mm_validate((mm_t)r->state))r->integrity_errors++;
    if(b==1){tlsf_t t=(tlsf_t)r->state;if(!t||tlsf_check(t)||tlsf_check_pool(tlsf_get_pool(t)))r->integrity_errors++;}
    if(b==3&&!o1heapDoInvariantsHold((O1HeapInstance*)r->state))r->integrity_errors++;
  }
  for(size_t i=0;i<ENTITY_SLOTS;i++)if(entities[i].p){if(!check(&entities[i]))r->data_errors++;allocators[b]->free(r->state,entities[i].p,entities[i].n,COMMON_ALIGNMENT);r->live-=entities[i].n;}
  if(b==0&&!mm_validate((mm_t)r->state))r->integrity_errors++;
  if(b==1){tlsf_t t=(tlsf_t)r->state;if(!t||tlsf_check(t)||tlsf_check_pool(tlsf_get_pool(t)))r->integrity_errors++;}
  if(b==3&&!o1heapDoInvariantsHold((O1HeapInstance*)r->state))r->integrity_errors++;
  return r->data_errors==0&&r->integrity_errors==0;
}

int main(int argc,char **argv) {
  uint64_t seed=0x2545f4914f6cdd1dull;
  unsigned backend_order=0;
  for(int i=1;i<argc;i++) {
    if(!strcmp(argv[i],"--seed")&&i+1<argc)seed=strtoull(argv[++i],NULL,0);
    else if(!strcmp(argv[i],"--backend-order")&&i+1<argc)backend_order=(unsigned)strtoul(argv[++i],NULL,0);
    else if(!strcmp(argv[i],"--help")){printf("Usage: memoman_lab_frame_workload [--seed N] [--backend-order 0..3]\n");return 0;}
    else {fprintf(stderr,"unknown or incomplete option: %s\n",argv[i]);return 2;}
  }
  if(backend_order>=BACKENDS){fprintf(stderr,"--backend-order must be 0..3\n");return 2;}
  result_t rs[BACKENDS]={0}; samples_t as[BACKENDS]={0},fs[BACKENDS]={0},frames[BACKENDS]={0};
  for(size_t b=0;b<BACKENDS;b++){as[b].v=malloc(MAX_SAMPLES*sizeof(uint64_t));fs[b].v=malloc(MAX_SAMPLES*sizeof(uint64_t));frames[b].v=malloc(FRAMES*sizeof(uint64_t));if(!as[b].v||!fs[b].v||!frames[b].v)return 2;}
  int correct=1;
  for(size_t i=0;i<BACKENDS;i++){size_t b=(i+backend_order)%BACKENDS;if(!run_backend(b,seed,&rs[b],&as[b],&fs[b],&frames[b]))correct=0;}
  printf("{\"schema_version\":1,\"scenario\":\"game_frame_loop\",\"seed\":\"0x%016llx\",\"frames\":%u,\"total_budget_bytes\":%u,\"shared_alignment_bytes\":%zu,\"backend_order_offset\":%u,\"backend_order\":[",(unsigned long long)seed,FRAMES,BUDGET,(size_t)COMMON_ALIGNMENT,backend_order);
  for(size_t i=0;i<BACKENDS;i++)printf("%s\"%s\"",i?",":"",allocators[(i+backend_order)%BACKENDS]->name);
  printf("],\"realloc_mode\":\"allocate-copy-free emulation\",\"frame_timing_excludes_validator\":true,\"all_checked_integrity_ok\":%s,\"backends\":[",correct?"true":"false");
  for(size_t b=0;b<BACKENDS;b++){
    if(b)putchar(',');
    size_t control=allocators[b]->overhead();
    size_t arena_bytes=b==2?(control<BUDGET?BUDGET-control:0):BUDGET;
    const char *validator=b==2?"unavailable":!rs[b].initialized?"not_run":rs[b].integrity_errors?"failed":"pass";
    size_t validator_checks=(b==2||!rs[b].initialized)?0:FRAMES+1u;
    printf("{\"name\":\"%s\",\"version\":\"%s\",\"initialized\":%s,\"adapter_reported_control_bytes\":%zu,\"control_bytes_measured\":%s,\"external_control_bytes\":%zu,\"arena_bytes_provided\":%zu,\"service_complete\":%s,\"integrity_ok\":%s,\"validator\":\"%s\",\"validator_checks\":%zu,\"frames_ok\":%llu,\"operations\":%zu,\"oom\":%zu,\"alignment_misses\":%zu,\"data_errors\":%zu,\"integrity_errors\":%zu,\"peak_requested_bytes\":%zu,",
      allocators[b]->name,allocators[b]->version,rs[b].initialized?"true":"false",control,b==3?"false":"true",b==2?control:0,arena_bytes,
      (rs[b].oom||rs[b].align_miss||!rs[b].initialized)?"false":"true",
      (!rs[b].initialized||rs[b].data_errors||rs[b].integrity_errors)?"false":"true",
      validator,validator_checks,(unsigned long long)rs[b].frames_ok,rs[b].ops,rs[b].oom,rs[b].align_miss,rs[b].data_errors,rs[b].integrity_errors,rs[b].peak);
    printf("\"alloc_ns\":{\"p50\":%llu,\"p99\":%llu,\"max\":%llu},\"free_ns\":{\"p50\":%llu,\"p99\":%llu,\"max\":%llu},\"frame_ns\":{\"p50\":%llu,\"p99\":%llu,\"max\":%llu}}",(unsigned long long)pct(&as[b],50),(unsigned long long)pct(&as[b],99),(unsigned long long)pct(&as[b],100),(unsigned long long)pct(&fs[b],50),(unsigned long long)pct(&fs[b],99),(unsigned long long)pct(&fs[b],100),(unsigned long long)pct(&frames[b],50),(unsigned long long)pct(&frames[b],99),(unsigned long long)pct(&frames[b],100));
  }
  puts("]}"); return correct?0:1;
}
