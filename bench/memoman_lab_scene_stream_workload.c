/* SPDX-License-Identifier: MIT */
/* Four-backend replay of bounded scene/resource streaming. */
#define _POSIX_C_SOURCE 200809L
#include "alloc_api.h"
#include "third_party/tlsf/tlsf.h"
#include "third_party/o1heap/o1heap/o1heap.h"
#include "../src/memoman.h"
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TOTAL_BUDGET (4u*1024u*1024u)
#define COMMON_ALIGNMENT (2u*sizeof(void *))
#define ASSET_COUNT 48u
#define OBJECT_COUNT 96u
#define SCENE_COUNT 8u
#define FRAMES_PER_SCENE 120u
#define BACKENDS 4u
#define MAX_SAMPLES 200000u
extern const bench_alloc_t bench_memoman,bench_tlsf,bench_rlsf,bench_o1heap;
static const bench_alloc_t *const allocators[BACKENDS]={&bench_memoman,&bench_tlsf,&bench_rlsf,&bench_o1heap};
static _Alignas(64) unsigned char arenas[BACKENDS][TOTAL_BUDGET];
typedef struct {void *ptr;size_t size;uint8_t pattern;} obj_t;
typedef struct {uint64_t *v;size_t n;} samples_t;
typedef struct {void *state;size_t live,peak,operations,oom,align_misses,data_errors,integrity_errors,validator_checks,validator_errors;uint64_t frames;int initialized;} stats_t;

static uint64_t clock_ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec;}
static uint64_t next(uint64_t *s){*s^=*s<<13;*s^=*s>>7;*s^=*s<<17;return *s;}
static void hash_u64(uint64_t *h,uint64_t x){for(unsigned i=0;i<8;i++){*h^=(uint8_t)(x>>(i*8));*h*=1099511628211ull;}}
static void event_hash(uint64_t *h,char op,unsigned scene,unsigned id,size_t n){hash_u64(h,(uint8_t)op);hash_u64(h,scene);hash_u64(h,id);hash_u64(h,n);hash_u64(h,COMMON_ALIGNMENT);}
static int intact(const obj_t *o){const uint8_t *p=o->ptr;for(size_t i=0;i<o->size;i++)if(p[i]!=o->pattern)return 0;return 1;}
static void record(samples_t *s,uint64_t n){if(s->n<MAX_SAMPLES)s->v[s->n++]=n;}
static int compare_u64(const void *a,const void *b){uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;return (x>y)-(x<y);}
static uint64_t percentile(samples_t *s,unsigned p){if(!s->n)return 0;qsort(s->v,s->n,sizeof(*s->v),compare_u64);size_t i=(s->n*p+99)/100;if(!i)i=1;if(i>s->n)i=s->n;return s->v[i-1];}

static int validate(size_t b,void *state){
  if(b==0)return mm_validate((mm_t)state);
  if(b==1){tlsf_t t=(tlsf_t)state;return t&&!tlsf_check(t)&&!tlsf_check_pool(tlsf_get_pool(t));}
  if(b==3)return o1heapDoInvariantsHold((O1HeapInstance*)state);
  return 1; /* rlsf adapter has no structural validator. */
}
static void validate_and_record(size_t b,stats_t *s){
  if(b==2)return;
  s->validator_checks++;
  if(!validate(b,s->state)){s->validator_errors++;s->integrity_errors++;}
}
static void *alloc_one(size_t b,stats_t *s,size_t n,unsigned scene,unsigned id,uint64_t *hash,samples_t *lat){
  event_hash(hash,'A',scene,id,n);uint64_t t=clock_ns();void *p=allocators[b]->alloc(s->state,n,COMMON_ALIGNMENT);record(lat,clock_ns()-t);s->operations++;
  if(!p){s->oom++;return NULL;}if((uintptr_t)p%COMMON_ALIGNMENT)s->align_misses++;s->live+=n;if(s->live>s->peak)s->peak=s->live;return p;
}
static void free_one(size_t b,stats_t *s,obj_t *o,unsigned scene,unsigned id,uint64_t *hash,samples_t *lat){
  event_hash(hash,'F',scene,id,o->size);if(!o->ptr)return;if(!intact(o))s->data_errors++;uint64_t t=clock_ns();allocators[b]->free(s->state,o->ptr,o->size,COMMON_ALIGNMENT);record(lat,clock_ns()-t);s->operations++;s->live-=o->size;o->ptr=NULL;
}

static void run(size_t b,uint64_t seed,unsigned order,stats_t *s,samples_t *alloc_lat,samples_t *free_lat,samples_t *frame_lat,uint64_t *trace_hash){
  (void)order;memset(arenas[b],0,sizeof(arenas[b]));size_t control=allocators[b]->overhead();size_t arena_len=b==2?(control<TOTAL_BUDGET?TOTAL_BUDGET-control:0):TOTAL_BUDGET;s->state=allocators[b]->init(arenas[b],arena_len);if(!s->state){s->oom++;return;}
  s->initialized=1;
  uint64_t rng=seed?seed:1;uint64_t h=14695981039346656037ull;obj_t assets[ASSET_COUNT]={0};
  for(unsigned i=0;i<ASSET_COUNT;i++){assets[i].size=512+(size_t)(next(&rng)%2048);assets[i].pattern=(uint8_t)(next(&rng)|1);assets[i].ptr=alloc_one(b,s,assets[i].size,0,i,&h,alloc_lat);if(assets[i].ptr)memset(assets[i].ptr,assets[i].pattern,assets[i].size);}
  for(unsigned scene=0;scene<SCENE_COUNT;scene++){
    obj_t objects[OBJECT_COUNT]={0};
    for(unsigned i=0;i<OBJECT_COUNT;i++){objects[i].size=128+(size_t)(next(&rng)%3840);objects[i].pattern=(uint8_t)(next(&rng)|1);objects[i].ptr=alloc_one(b,s,objects[i].size,scene+1,i,&h,alloc_lat);if(objects[i].ptr)memset(objects[i].ptr,objects[i].pattern,objects[i].size);}
    for(unsigned frame=0;frame<FRAMES_PER_SCENE;frame++){
      uint64_t frame_start=clock_ns();size_t command=256+((frame*197u+scene*31u)%1024u);size_t scratch=512+((frame*137u+scene*521u)%3584u);
      obj_t cmd={.size=command,.pattern=(uint8_t)(frame+scene+1)},tmp={.size=scratch,.pattern=(uint8_t)((frame^scene)|1)};
      cmd.ptr=alloc_one(b,s,cmd.size,scene+1,OBJECT_COUNT,&h,alloc_lat);tmp.ptr=alloc_one(b,s,tmp.size,scene+1,OBJECT_COUNT+1,&h,alloc_lat);
      if(cmd.ptr)memset(cmd.ptr,cmd.pattern,cmd.size);
      if(tmp.ptr)memset(tmp.ptr,tmp.pattern,tmp.size);
      for(unsigned i=0;i<OBJECT_COUNT;i++)if(objects[i].ptr){size_t at=(frame*17u+i*29u)%objects[i].size;(void)((uint8_t*)objects[i].ptr)[at];}
      /* Scratch and command lifetimes end at the frame boundary. */
      free_one(b,s,&tmp,scene+1,OBJECT_COUNT+1,&h,free_lat);free_one(b,s,&cmd,scene+1,OBJECT_COUNT,&h,free_lat);
      record(frame_lat,clock_ns()-frame_start);s->frames++;
      if(frame%30u==29u)validate_and_record(b,s);
    }
    /* Scene unload releases its complete object set; assets remain resident. */
    for(unsigned i=0;i<OBJECT_COUNT;i++)free_one(b,s,&objects[i],scene+1,i,&h,free_lat);
    validate_and_record(b,s);
  }
  for(unsigned i=0;i<ASSET_COUNT;i++)free_one(b,s,&assets[i],0,i,&h,free_lat);
  validate_and_record(b,s);
  *trace_hash=h;
}

int main(int argc,char **argv){uint64_t seed=0x2545f4914f6cdd1dull;unsigned order=0;
  for(int i=1;i<argc;i++){
    if(!strcmp(argv[i],"--help")){puts("Usage: memoman_lab_scene_stream_workload [--seed N] [--backend-order 0..3]");return 0;}
    if(!strcmp(argv[i],"--seed")&&i+1<argc){char *end=NULL;errno=0;if(argv[i+1][0]=='-')return 2;unsigned long long v=strtoull(argv[++i],&end,0);if(errno==ERANGE||!end||end==argv[i]||*end||v==0){fputs("seed must be nonzero unsigned 64-bit integer\n",stderr);return 2;}seed=(uint64_t)v;}
    else if(!strcmp(argv[i],"--backend-order")&&i+1<argc){char *end=NULL;unsigned long v=strtoul(argv[++i],&end,10);if(!end||!*argv[i]||*end||v>=BACKENDS){fputs("backend order must be an integer from 0 through 3\n",stderr);return 2;}order=(unsigned)v;}
    else {fprintf(stderr,"unknown or incomplete argument: %s\n",argv[i]);return 2;}
  }
  if(order>=BACKENDS)return 2;
  stats_t s[BACKENDS]={0};samples_t a[BACKENDS]={0},f[BACKENDS]={0},fr[BACKENDS]={0};uint64_t hashes[BACKENDS]={0};
  for(size_t b=0;b<BACKENDS;b++){a[b].v=malloc(MAX_SAMPLES*sizeof(uint64_t));f[b].v=malloc(MAX_SAMPLES*sizeof(uint64_t));fr[b].v=malloc(SCENE_COUNT*FRAMES_PER_SCENE*sizeof(uint64_t));if(!a[b].v||!f[b].v||!fr[b].v)return 2;}
  int all_integrity=1;for(size_t i=0;i<BACKENDS;i++){size_t b=(i+order)%BACKENDS;run(b,seed,order,&s[b],&a[b],&f[b],&fr[b],&hashes[b]);if(!s[b].initialized||s[b].data_errors||s[b].integrity_errors||s[b].validator_errors)all_integrity=0;}
  int same_hash=1;for(size_t b=1;b<BACKENDS;b++)if(hashes[b]!=hashes[0])same_hash=0;
  printf("{\"schema_version\":1,\"scenario\":\"scene_stream\",\"seed\":\"0x%016llx\",\"scenes\":%u,\"frames_per_scene\":%u,\"total_budget_bytes\":%u,\"shared_alignment_bytes\":%zu,\"backend_order_offset\":%u,\"trace_hash\":\"0x%016llx\",\"same_trace\":%s,\"realloc_mode\":\"not used\",\"scene_pool_lifecycle\":\"simulated allocation/free group; common adapter has no add/remove-pool API\",\"all_checked_integrity_ok\":%s,\"backends\":[",(unsigned long long)seed,SCENE_COUNT,FRAMES_PER_SCENE,TOTAL_BUDGET,(size_t)COMMON_ALIGNMENT,order,(unsigned long long)hashes[0],same_hash?"true":"false",all_integrity?"true":"false");
  for(size_t b=0;b<BACKENDS;b++){if(b)putchar(',');size_t c=allocators[b]->overhead();const char *validator=b==2?"unavailable":!s[b].initialized?"not_run":s[b].validator_errors?"failed":s[b].validator_checks?"pass":"not_run";printf("{\"name\":\"%s\",\"version\":\"%s\",\"initialized\":%s,\"adapter_reported_control_bytes\":%zu,\"control_bytes_measured\":%s,\"external_control_bytes\":%zu,\"arena_bytes_provided\":%zu,\"service_complete\":%s,\"integrity_ok\":%s,\"validator\":\"%s\",\"validator_checks\":%zu,\"validator_errors\":%zu,\"frames\":%llu,\"operations\":%zu,\"oom\":%zu,\"alignment_misses\":%zu,\"data_errors\":%zu,\"integrity_errors\":%zu,\"peak_requested_bytes\":%zu,\"alloc_ns\":{\"p50\":%llu,\"p99\":%llu,\"max\":%llu},\"free_ns\":{\"p50\":%llu,\"p99\":%llu,\"max\":%llu},\"frame_ns\":{\"p50\":%llu,\"p99\":%llu,\"max\":%llu}}",allocators[b]->name,allocators[b]->version,s[b].initialized?"true":"false",c,b==3?"false":"true",b==2?c:0,b==2?TOTAL_BUDGET-c:TOTAL_BUDGET,s[b].initialized&&!s[b].oom&&!s[b].align_misses?"true":"false",s[b].initialized&&!s[b].data_errors&&!s[b].integrity_errors&&!s[b].validator_errors?"true":"false",validator,s[b].validator_checks,s[b].validator_errors,(unsigned long long)s[b].frames,s[b].operations,s[b].oom,s[b].align_misses,s[b].data_errors,s[b].integrity_errors,s[b].peak,(unsigned long long)percentile(&a[b],50),(unsigned long long)percentile(&a[b],99),(unsigned long long)percentile(&a[b],100),(unsigned long long)percentile(&f[b],50),(unsigned long long)percentile(&f[b],99),(unsigned long long)percentile(&f[b],100),(unsigned long long)percentile(&fr[b],50),(unsigned long long)percentile(&fr[b],99),(unsigned long long)percentile(&fr[b],100));}
  puts("]}");return (!same_hash||!all_integrity)?1:0;
}
