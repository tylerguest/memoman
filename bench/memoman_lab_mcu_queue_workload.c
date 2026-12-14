/* SPDX-License-Identifier: MIT */
/* Deterministic 64 KiB embedded packet-queue workload across lab backends. */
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

#define BUDGET (64u * 1024u)
#define QUEUE_CAP 512u
#define CONN_SLOTS 12u
#define OPS 200000u
#define VALIDATE_EVERY 5000u
#define BACKENDS 4u
#define SHARED_ALIGNMENT (2u * sizeof(void *))
#define SEED UINT64_C(0xd1b54a32d192ed03)

extern const bench_alloc_t bench_memoman, bench_tlsf, bench_rlsf, bench_o1heap;
static const bench_alloc_t *const allocators[BACKENDS] = {
  &bench_memoman, &bench_tlsf, &bench_rlsf, &bench_o1heap
};

typedef struct { void *p; size_t n; uint8_t tag; } buffer_t;
typedef struct {
  uint32_t target_roll, connection_roll, connection_slot, connection_size, connection_tag;
  uint32_t produce_roll, packet_size, packet_tag;
} event_t;
typedef struct {
  size_t attempts, successes, failures, connection_failures;
  size_t integrity_errors, validation_errors, alignment_misses, peak_requested;
  size_t live_requested, peak_depth, capacity_failures, fragmentation_failures;
  size_t fit_failures, validator_checks;
  int initialized;
} result_t;

static _Alignas(64) unsigned char arenas[BACKENDS][BUDGET];
static event_t *trace;

static uint64_t random_next(uint64_t *state) {
  uint64_t x=*state;
  x^=x<<13; x^=x>>7; x^=x<<17;
  *state=x;
  return x;
}

static size_t packet_size(uint64_t *state) {
  unsigned k=(unsigned)(random_next(state)%100u);
  if(k<70u)return 16u+(size_t)(random_next(state)%49u);
  if(k<95u)return 65u+(size_t)(random_next(state)%192u);
  return 512u+(size_t)(random_next(state)%1025u);
}

static uint64_t make_trace(uint64_t seed) {
  uint64_t state=seed,hash=UINT64_C(14695981039346656037);
  for(size_t i=0;i<OPS;i++) {
    event_t *e=&trace[i];
    e->target_roll=(uint32_t)random_next(&state);
    e->connection_roll=(uint32_t)(random_next(&state)%1000u);
    e->connection_slot=(uint32_t)(random_next(&state)%CONN_SLOTS);
    e->connection_size=128u+(uint32_t)(random_next(&state)%1921u);
    e->connection_tag=(uint32_t)(random_next(&state)|1u);
    e->produce_roll=(uint32_t)random_next(&state);
    e->packet_size=(uint32_t)packet_size(&state);
    e->packet_tag=(uint32_t)(random_next(&state)|1u);
    const unsigned char *bytes=(const unsigned char *)e;
    for(size_t j=0;j<sizeof(*e);j++){hash^=bytes[j];hash*=UINT64_C(1099511628211);}
  }
  return hash;
}

static int intact(const buffer_t *b) {
  if(!b->p)return 1;
  const uint8_t *p=(const uint8_t *)b->p;
  for(size_t i=0;i<b->n;i++)if(p[i]!=b->tag)return 0;
  return 1;
}

typedef struct { size_t free_bytes,largest_free; } shape_t;
static void count_free(void *ptr,size_t bytes,int used,void *user) {
  (void)ptr;
  if(!used) {
    shape_t *s=(shape_t *)user;
    s->free_bytes+=bytes;
    if(bytes>s->largest_free)s->largest_free=bytes;
  }
}

static int validate_backend(size_t b,void *state) {
  if(b==0)return mm_validate((mm_t)state);
  if(b==1) {
    tlsf_t t=(tlsf_t)state;
    return t&&!tlsf_check(t)&&!tlsf_check_pool(tlsf_get_pool(t));
  }
  if(b==3)return o1heapDoInvariantsHold((O1HeapInstance *)state);
  return 1; /* rlsf's bridge has no validator. */
}

static void classify_memoman_failure(void *state,size_t n,result_t *r) {
  size_t align=mm_align_size(),overhead=mm_alloc_overhead(),minimum=mm_block_size_min();
  size_t needed=((n+overhead+align-1u)&~(align-1u))-overhead;
  if(needed<minimum)needed=minimum;
  shape_t shape={0};
  mm_walk_pool(mm_get_pool((mm_t)state),count_free,&shape);
  if(shape.largest_free>=needed)r->fit_failures++;
  else if(shape.free_bytes<needed)r->capacity_failures++;
  else r->fragmentation_failures++;
}

static void account_add(result_t *r,size_t n) {
  r->live_requested+=n;
  if(r->live_requested>r->peak_requested)r->peak_requested=r->live_requested;
}

static int run_backend(size_t b,result_t *r) {
  memset(arenas[b],0,sizeof(arenas[b]));
  size_t arena_bytes=BUDGET,control=allocators[b]->overhead();
  if(b==2) {
    if(control>=BUDGET)return 0;
    arena_bytes=BUDGET-control;
  }
  void *state=allocators[b]->init(arenas[b],arena_bytes);
  if(!state)return 0;
  r->initialized=1;
  buffer_t queue[QUEUE_CAP]={0},connections[CONN_SLOTS]={0};
  unsigned head=0,tail=0,depth=0,target=32;

  for(size_t op=0;op<OPS;op++) {
    const event_t *e=&trace[op];
    if(op%5000u==0)target=(unsigned)(e->target_roll%QUEUE_CAP);

    if(e->connection_roll==0u) {
      buffer_t *c=&connections[e->connection_slot];
      if(c->p) {
        if(!intact(c))r->integrity_errors++;
        allocators[b]->free(state,c->p,c->n,SHARED_ALIGNMENT);
        r->live_requested-=c->n;
        c->p=NULL;
      }
      r->attempts++;
      c->n=e->connection_size;c->tag=(uint8_t)e->connection_tag;
      c->p=allocators[b]->alloc(state,c->n,SHARED_ALIGNMENT);
      if(c->p) { if((uintptr_t)c->p%SHARED_ALIGNMENT)r->alignment_misses++;memset(c->p,c->tag,c->n);r->successes++;account_add(r,c->n); }
      else {
        r->connection_failures++;r->failures++;
        if(b==0)classify_memoman_failure(state,c->n,r);
      }
    }

    int produce=depth<target?(e->produce_roll%4u!=0u):(e->produce_roll%4u==0u);
    if(produce&&depth<QUEUE_CAP) {
      size_t n=e->packet_size;
      r->attempts++;
      void *p=allocators[b]->alloc(state,n,SHARED_ALIGNMENT);
      if(!p) {
        r->failures++;
        if(b==0)classify_memoman_failure(state,n,r);
      } else {
        buffer_t *entry=&queue[head];
        entry->p=p;entry->n=n;entry->tag=(uint8_t)e->packet_tag;
        if((uintptr_t)p%SHARED_ALIGNMENT)r->alignment_misses++;
        memset(p,entry->tag,n);
        head=(head+1u)%QUEUE_CAP;depth++;
        if(depth>r->peak_depth)r->peak_depth=depth;
        r->successes++;account_add(r,n);
      }
    } else if(depth>0) {
      buffer_t *entry=&queue[tail];
      if(!intact(entry))r->integrity_errors++;
      allocators[b]->free(state,entry->p,entry->n,SHARED_ALIGNMENT);
      r->live_requested-=entry->n;
      *entry=(buffer_t){0};tail=(tail+1u)%QUEUE_CAP;depth--;
    }

    if((op+1u)%VALIDATE_EVERY==0u) {
      if(b!=2)r->validator_checks++;
      if(!validate_backend(b,state))r->validation_errors++;
    }
  }

  /* Drain in FIFO order and release pinned connection buffers. */
  while(depth>0) {
    buffer_t *entry=&queue[tail];
    if(!intact(entry))r->integrity_errors++;
    allocators[b]->free(state,entry->p,entry->n,SHARED_ALIGNMENT);
    r->live_requested-=entry->n;
    *entry=(buffer_t){0};tail=(tail+1u)%QUEUE_CAP;depth--;
  }
  for(size_t i=0;i<CONN_SLOTS;i++)if(connections[i].p) {
    if(!intact(&connections[i]))r->integrity_errors++;
    allocators[b]->free(state,connections[i].p,connections[i].n,SHARED_ALIGNMENT);
    r->live_requested-=connections[i].n;
  }
  if(b!=2)r->validator_checks++;
  if(!validate_backend(b,state))r->validation_errors++;
  if(r->live_requested!=0)r->integrity_errors++;
  return r->integrity_errors==0&&r->validation_errors==0;
}

int main(int argc,char **argv) {
  uint64_t seed=SEED;
  for(int i=1;i<argc;i++) {
    if(strcmp(argv[i],"--help")==0) {
      puts("usage: memoman_lab_mcu_queue_workload [--seed UINT64]");
      return 0;
    }
    if(strcmp(argv[i],"--seed")==0&&i+1<argc) {
      char *end=NULL;
      errno=0;
      if(argv[i+1][0]=='-') {
        fputs("seed must be a nonzero unsigned 64-bit integer\n",stderr);
        return 2;
      }
      unsigned long long parsed=strtoull(argv[++i],&end,0);
      if(errno==ERANGE||!end||end==argv[i]||*end!='\0'||parsed==0) {
        fputs("seed must be a nonzero unsigned 64-bit integer\n",stderr);
        return 2;
      }
      seed=(uint64_t)parsed;
      continue;
    }
    fprintf(stderr,"unknown or incomplete argument: %s\n",argv[i]);
    return 2;
  }
  trace=malloc(OPS*sizeof(*trace));
  if(!trace)return 2;
  uint64_t hash=make_trace(seed);
  result_t results[BACKENDS]={0};
  int integrity=1;
  for(size_t b=0;b<BACKENDS;b++)if(!run_backend(b,&results[b]))integrity=0;

  printf("{\"schema_version\":1,\"scenario\":\"mcu_packet_queue\",\"seed\":\"0x%016llx\",\"trace_hash\":\"%016llx\",\"operations\":%u,\"total_budget_bytes\":%u,\"shared_alignment_bytes\":%zu,\"trace_replayed_for_each_backend\":true,\"integrity_ok\":%s,\"backends\":[",
         (unsigned long long)seed,(unsigned long long)hash,OPS,BUDGET,(size_t)SHARED_ALIGNMENT,integrity?"true":"false");
  for(size_t b=0;b<BACKENDS;b++) {
    if(b)putchar(',');
    size_t control=allocators[b]->overhead();
    size_t arena_bytes=b==2?(control<BUDGET?BUDGET-control:0):BUDGET;
    const char *validator_status=b==2?"unavailable":
      (!results[b].initialized?"not_run":
       (results[b].validator_checks>0&&results[b].validation_errors==0?"pass":"failed"));
    printf("{\"name\":\"%s\",\"version\":\"%s\",\"initialized\":%s,\"adapter_control_bytes\":%zu,\"control_bytes_measured\":%s,\"external_control_bytes\":%zu,\"arena_bytes_provided\":%zu,\"integrity_ok\":%s,\"service_complete\":%s,\"validator\":\"%s\",\"validator_checks\":%zu,\"attempts\":%zu,\"successes\":%zu,\"oom\":%zu,\"alignment_misses\":%zu,\"connection_oom\":%zu,\"peak_queue_depth\":%zu,\"peak_requested_bytes\":%zu,\"capacity_classification\":\"%s\",\"oom_capacity\":%zu,\"oom_fragmentation\":%zu,\"oom_fit_miss\":%zu,\"integrity_errors\":%zu,\"validation_errors\":%zu}",
      allocators[b]->name,allocators[b]->version,results[b].initialized?"true":"false",control,b==3?"false":"true",b==2?control:0,arena_bytes,
      !results[b].initialized||results[b].integrity_errors||results[b].validation_errors?"false":"true",
      results[b].initialized&&results[b].failures==0&&results[b].alignment_misses==0?"true":"false",
      validator_status,results[b].validator_checks,results[b].attempts,results[b].successes,results[b].failures,results[b].alignment_misses,
      results[b].connection_failures,results[b].peak_depth,results[b].peak_requested,b==0?"memoman_walk":"unavailable",
      results[b].capacity_failures,results[b].fragmentation_failures,results[b].fit_failures,
      results[b].integrity_errors,results[b].validation_errors);
  }
  puts("]}");
  free(trace);
  return integrity?0:1;
}
