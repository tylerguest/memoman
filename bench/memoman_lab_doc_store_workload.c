/* SPDX-License-Identifier: MIT */
/* Deterministic document-store workload replayed across lab allocator adapters. */
#define _POSIX_C_SOURCE 200809L
#include "alloc_api.h"
#include "third_party/tlsf/tlsf.h"
#include "third_party/o1heap/o1heap/o1heap.h"
#include "../src/memoman.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BUDGET (128u * 1024u)
#define RECORD_SLOTS 256u
#define OPS 100000u
#define VALIDATE_EVERY 5000u
#define BACKENDS 4u
#define ALIGNMENT (2u * sizeof(void *))
#define SEED UINT64_C(0xa0761d6478bd642f)
#define MAX_STRING 2048u
#define MAX_ARRAY 1024u

extern const bench_alloc_t bench_memoman, bench_tlsf, bench_rlsf, bench_o1heap;
static const bench_alloc_t *const allocators[BACKENDS] = {
  &bench_memoman, &bench_tlsf, &bench_rlsf, &bench_o1heap
};

enum { OP_CREATE, OP_STRING_GROW, OP_ARRAY_PUSH, OP_REPLACE_BUFFER, OP_DELETE, OP_IDLE };
typedef struct {
  uint32_t kind, slot, id, string_add, buffer_floats;
} event_t;
typedef struct {
  uint32_t id;
  char *str;
  size_t str_len;
  uint32_t *arr;
  size_t arr_len, arr_cap;
  float *buffer;
  size_t buffer_floats;
} record_t;
typedef struct { size_t attempts, successes, oom, integrity_errors, validation_errors;
  size_t validator_checks, live_requested, peak_requested, peak_records;
  size_t realloc_emulations, realloc_failures, buffer_replacements;
  size_t buffer_replacement_failures, alignment_misses, live_records;
  int initialized;
} result_t;

static _Alignas(64) unsigned char arenas[BACKENDS][BUDGET];
static event_t *trace;

static uint64_t random_next(uint64_t *s) {
  uint64_t x=*s; x^=x<<13; x^=x>>7; x^=x<<17; *s=x; return x;
}
static uint64_t hash_bytes(uint64_t h,const void *p,size_t n) {
  const unsigned char *b=(const unsigned char *)p;
  for(size_t i=0;i<n;i++){h^=b[i];h*=UINT64_C(1099511628211);} return h;
}
static size_t arena_bytes_for(size_t b) {
  size_t control=allocators[b]->overhead();
  return b==2?(control<BUDGET?BUDGET-control:0u):BUDGET;
}
static uint64_t make_trace(uint64_t seed) {
  uint64_t s=seed,h=UINT64_C(14695981039346656037);
  for(size_t i=0;i<OPS;i++) {
    event_t *e=&trace[i]; memset(e,0,sizeof(*e));
    e->slot=(uint32_t)(random_next(&s)%RECORD_SLOTS);
    uint32_t roll=(uint32_t)(random_next(&s)%100u);
    if(roll<24u){e->kind=OP_CREATE;e->id=(uint32_t)(i+1u);}
    else if(roll<48u)e->kind=OP_STRING_GROW;
    else if(roll<70u)e->kind=OP_ARRAY_PUSH;
    else if(roll<78u)e->kind=OP_REPLACE_BUFFER;
    else if(roll<88u)e->kind=OP_DELETE;
    else e->kind=OP_IDLE;
    e->string_add=1u+(uint32_t)(random_next(&s)%64u);
    e->buffer_floats=16u+16u*(uint32_t)(random_next(&s)%64u);
    h=hash_bytes(h,e,sizeof(*e));
  }
  return h;
}
static char string_byte(uint32_t id,size_t i){return (char)('a'+(char)((id+i)%26u));}
static uint32_t array_value(uint32_t id,size_t i){return id*31u+(uint32_t)i;}
static int verify(const record_t *r) {
  if(!r)return 1;
  for(size_t i=0;i<r->str_len;i++)if(r->str[i]!=string_byte(r->id,i))return 0;
  for(size_t i=0;i<r->arr_len;i++)if(r->arr[i]!=array_value(r->id,i))return 0;
  for(size_t i=0;i<r->buffer_floats;i++)if(r->buffer[i]!=(float)r->id)return 0;
  return 1;
}
static void account_alloc(result_t *r,size_t n) {
  r->live_requested+=n;if(r->live_requested>r->peak_requested)r->peak_requested=r->live_requested;
}
static void *try_alloc(size_t b,void *state,size_t n,result_t *r) {
  r->attempts++;void *p=allocators[b]->alloc(state,n,ALIGNMENT);
  if(p){r->successes++;account_alloc(r,n);if((uintptr_t)p%ALIGNMENT)r->alignment_misses++;}else r->oom++;
  return p;
}
static void release(size_t b,void *state,void *p,size_t n,result_t *r) {
  if(p){allocators[b]->free(state,p,n,ALIGNMENT);r->live_requested-=n;}
}
static int validate_backend(size_t b,void *state) {
  if(b==0)return mm_validate((mm_t)state);
  if(b==1){tlsf_t t=(tlsf_t)state;return t&&!tlsf_check(t)&&!tlsf_check_pool(tlsf_get_pool(t));}
  if(b==3)return o1heapDoInvariantsHold((O1HeapInstance *)state);
  return 1;
}
/* Allocate-copy-free is intentionally counted as an emulated realloc. */
static void *resize_copy(size_t b,void *state,void *old,size_t old_n,size_t new_n,result_t *r) {
  r->realloc_emulations++;
  void *p=try_alloc(b,state,new_n,r);
  if(!p){r->realloc_failures++;return NULL;}
  memcpy(p,old,old_n<new_n?old_n:new_n);release(b,state,old,old_n,r);return p;
}
static void delete_record(size_t b,void *state,record_t **slot,result_t *r) {
  record_t *x=*slot;if(!x)return;
  if(!verify(x))r->integrity_errors++;
  release(b,state,x->str,x->str_len,r);
  release(b,state,x->arr,x->arr_cap*sizeof(uint32_t),r);
  release(b,state,x->buffer,x->buffer_floats*sizeof(float),r);
  release(b,state,x,sizeof(*x),r);*slot=NULL;r->live_records--;
}
static int run_backend(size_t b,result_t *r) {
  memset(arenas[b],0,sizeof(arenas[b]));
  size_t arena_bytes=arena_bytes_for(b);
  if(arena_bytes==0)return 0;
  void *state=allocators[b]->init(arenas[b],arena_bytes);if(!state)return 0;
  r->initialized=1;record_t *records[RECORD_SLOTS]={0};
  for(size_t op=0;op<OPS;op++) {
    const event_t *e=&trace[op];record_t *x=records[e->slot];
    if(e->kind==OP_CREATE&&!x) {
      record_t *q=(record_t *)try_alloc(b,state,sizeof(*q),r);if(!q)goto validate;
      memset(q,0,sizeof(*q));q->id=e->id;
      size_t n=8u+(size_t)(e->id%57u);
      q->str=(char *)try_alloc(b,state,n,r);
      q->arr=(uint32_t *)try_alloc(b,state,4u*sizeof(uint32_t),r);
      if(!q->str||!q->arr){release(b,state,q->str,n,r);release(b,state,q->arr,4u*sizeof(uint32_t),r);release(b,state,q,sizeof(*q),r);goto validate;}
      q->str_len=n;q->arr_cap=4;
      for(size_t j=0;j<n;j++)q->str[j]=string_byte(q->id,j);
      records[e->slot]=q;r->live_records++;
      if(r->live_records>r->peak_records)r->peak_records=r->live_records;
    } else if(x&&e->kind==OP_STRING_GROW) {
      size_t add=e->string_add;
      if(x->str_len+add<=MAX_STRING) {
        if(!verify(x))r->integrity_errors++;
        size_t old=x->str_len,new_n=old+add;
        char *p=(char *)resize_copy(b,state,x->str,old,new_n,r);
        if(p){x->str=p;for(size_t j=old;j<new_n;j++)p[j]=string_byte(x->id,j);x->str_len=new_n;}
      }
    } else if(x&&e->kind==OP_ARRAY_PUSH) {
      if(x->arr_len==x->arr_cap&&x->arr_cap<MAX_ARRAY) {
        if(!verify(x))r->integrity_errors++;
        size_t new_cap=x->arr_cap*2u;
        uint32_t *p=(uint32_t *)resize_copy(b,state,x->arr,x->arr_cap*sizeof(uint32_t),new_cap*sizeof(uint32_t),r);
        if(p){x->arr=p;x->arr_cap=new_cap;}
      }
      if(x->arr_len<x->arr_cap){x->arr[x->arr_len]=array_value(x->id,x->arr_len);x->arr_len++;}
    } else if(x&&e->kind==OP_REPLACE_BUFFER) {
      if(!verify(x))r->integrity_errors++;
      release(b,state,x->buffer,x->buffer_floats*sizeof(float),r);x->buffer=NULL;x->buffer_floats=0;
      size_t n=e->buffer_floats;float *p=(float *)try_alloc(b,state,n*sizeof(float),r);
      if(p){for(size_t j=0;j<n;j++)p[j]=(float)x->id;x->buffer=p;x->buffer_floats=n;r->buffer_replacements++;}
      else r->buffer_replacement_failures++;
    } else if(x&&e->kind==OP_DELETE) delete_record(b,state,&records[e->slot],r);
validate:
    if((op+1u)%VALIDATE_EVERY==0u) {
      if(b!=2)r->validator_checks++;
      if(!validate_backend(b,state))r->validation_errors++;
    }
  }
  for(size_t i=0;i<RECORD_SLOTS;i++)delete_record(b,state,&records[i],r);
  if(b!=2)r->validator_checks++;
  if(!validate_backend(b,state))r->validation_errors++;
  if(r->live_requested||r->live_records)r->integrity_errors++;
  return r->integrity_errors==0&&r->validation_errors==0;
}
static int parse_args(int argc,char **argv,uint64_t *seed,size_t *backend_order) {
  for(int i=1;i<argc;i++) {
    if(strcmp(argv[i],"--help")==0){puts("usage: memoman_lab_doc_store_workload [--seed UINT64] [--backend-order 0..3]");return 1;}
    if(strcmp(argv[i],"--seed")==0&&i+1<argc){char *end=NULL;unsigned long long v=strtoull(argv[++i],&end,0);if(!end||*end||!v){fputs("seed must be nonzero unsigned 64-bit integer\n",stderr);return -1;}*seed=(uint64_t)v;}
    else if(strcmp(argv[i],"--backend-order")==0&&i+1<argc){char *end=NULL;unsigned long v=strtoul(argv[++i],&end,10);if(!end||*end||v>=BACKENDS){fputs("backend order must be an integer from 0 through 3\n",stderr);return -1;}*backend_order=(size_t)v;}
    else {fprintf(stderr,"unknown or incomplete argument: %s\n",argv[i]);return -1;}
  }return 0;
}
int main(int argc,char **argv) {
  uint64_t seed=SEED;size_t backend_order=0;int parsed=parse_args(argc,argv,&seed,&backend_order);if(parsed)return parsed<0?2:0;
  trace=(event_t *)malloc(OPS*sizeof(*trace));if(!trace)return 2;
  uint64_t hash=make_trace(seed);result_t results[BACKENDS]={0};int integrity=1;
  for(size_t i=0;i<BACKENDS;i++){size_t b=(backend_order+i)%BACKENDS;if(!run_backend(b,&results[b]))integrity=0;}
  printf("{\"schema_version\":1,\"scenario\":\"document_store\",\"seed\":\"0x%016llx\",\"trace_hash\":\"%016llx\",\"operations\":%u,\"total_budget_bytes\":%u,\"shared_alignment_bytes\":%zu,\"harness_trace_bytes_excluded\":%zu,\"harness_pointer_table_bytes_excluded\":%zu,\"backend_execution_order\":[",
    (unsigned long long)seed,(unsigned long long)hash,OPS,BUDGET,ALIGNMENT,OPS*sizeof(*trace),RECORD_SLOTS*sizeof(record_t *));
  for(size_t i=0;i<BACKENDS;i++){if(i)putchar(',');printf("\"%s\"",allocators[(backend_order+i)%BACKENDS]->name);}
  int replayed_all=1;for(size_t b=0;b<BACKENDS;b++)if(!results[b].initialized)replayed_all=0;
  printf("],\"realloc_semantics\":\"allocate_copy_free\",\"native_example_differences\":[\"realloc is emulated because adapters expose alloc/free only\",\"optional 64-byte SIMD alignment is omitted; shared alignment matches O1Heap's natural 2*sizeof(void*) guarantee\",\"latency and in-place realloc rate are not measured\"],\"trace_replayed_for_each_backend\":%s,\"integrity_ok\":%s,\"backends\":[",replayed_all?"true":"false",integrity?"true":"false");
  for(size_t b=0;b<BACKENDS;b++) {
    if(b)putchar(',');
    size_t control=allocators[b]->overhead();
    printf("{\"name\":\"%s\",\"version\":\"%s\",\"initialized\":%s,\"adapter_control_bytes\":%zu,\"control_bytes_measured\":%s,\"external_control_bytes\":%zu,\"arena_bytes_provided\":%zu,\"integrity_ok\":%s,\"service_complete\":%s,\"validator\":\"%s\",\"validator_checks\":%zu,\"attempts\":%zu,\"successes\":%zu,\"oom\":%zu,\"alignment_misses\":%zu,\"peak_live_records\":%zu,\"peak_requested_bytes\":%zu,\"realloc_emulations\":%zu,\"realloc_failures\":%zu,\"buffer_replacements\":%zu,\"buffer_replacement_failures\":%zu,\"integrity_errors\":%zu,\"validation_errors\":%zu}",
      allocators[b]->name,allocators[b]->version,results[b].initialized?"true":"false",control,b==3?"false":"true",b==2?control:0,arena_bytes_for(b),
      !results[b].initialized||results[b].integrity_errors||results[b].validation_errors?"false":"true",results[b].initialized&&!results[b].oom&&!results[b].alignment_misses?"true":"false",!results[b].initialized?"not_run":b==2?"unavailable":results[b].validator_checks>0&&results[b].validation_errors==0?"pass":"fail",results[b].validator_checks,
      results[b].attempts,results[b].successes,results[b].oom,results[b].alignment_misses,results[b].peak_records,results[b].peak_requested,results[b].realloc_emulations,results[b].realloc_failures,
      results[b].buffer_replacements,results[b].buffer_replacement_failures,results[b].integrity_errors,results[b].validation_errors);
  }
  puts("]}");free(trace);return integrity?0:1;
}
