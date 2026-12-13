/* SPDX-License-Identifier: MIT */
#include "room_allocator.h"
#include "memoman.h"
#include "tlsf.h"
#include "o1heap.h"
#include <stdlib.h>
#include <string.h>

static room_allocator_t selected;
static mm_t mm;
static tlsf_t tlsf;
static O1HeapInstance *o1;
static void *arena_base;
static size_t arena_size;

const char *room_allocator_name(room_allocator_t b) {
  static const char *names[]={"libc","memoman","conte_tlsf","o1heap"};
  return names[(unsigned)b<4u?(unsigned)b:0u];
}
const char *room_allocator_version(room_allocator_t b) {
  static const char *versions[]={"system","repository","deff9ab","3.0.0"};
  return versions[(unsigned)b<4u?(unsigned)b:0u];
}
void room_allocator_init(room_allocator_t b,void *arena,size_t bytes) {
  selected=b; arena_base=arena; arena_size=bytes; mm=NULL; tlsf=NULL; o1=NULL;
  if (b==ROOM_ALLOC_MEMOMAN) mm=mm_create_with_pool(arena,bytes);
  else if (b==ROOM_ALLOC_TLSF) tlsf=tlsf_create_with_pool(arena,bytes);
  else if (b==ROOM_ALLOC_O1HEAP) o1=o1heapInit(arena,bytes);
}
void room_allocator_destroy(void) {
  if (selected==ROOM_ALLOC_MEMOMAN) mm_destroy(mm);
  else if (selected==ROOM_ALLOC_TLSF) tlsf_destroy(tlsf);
  mm=NULL; tlsf=NULL; o1=NULL;
}
void *room_allocator_alloc(size_t n) {
  if (selected==ROOM_ALLOC_MEMOMAN) return mm_malloc(mm,n);
  if (selected==ROOM_ALLOC_TLSF) return tlsf_malloc(tlsf,n);
  if (selected==ROOM_ALLOC_O1HEAP) return o1heapAllocate(o1,n);
  return malloc(n);
}
void room_allocator_free(void *p) {
  if (selected==ROOM_ALLOC_MEMOMAN) mm_free(mm,p);
  else if (selected==ROOM_ALLOC_TLSF) tlsf_free(tlsf,p);
  else if (selected==ROOM_ALLOC_O1HEAP) o1heapFree(o1,p);
  else free(p);
}
size_t room_allocator_block_size(void *p) {
  if (selected==ROOM_ALLOC_MEMOMAN) return mm_block_size(p)+mm_alloc_overhead();
  if (selected==ROOM_ALLOC_TLSF) return tlsf_block_size(p)+tlsf_alloc_overhead();
  return 0;
}
int room_allocator_validate(void) {
  if (selected==ROOM_ALLOC_MEMOMAN) return mm&&mm_validate(mm);
  if (selected==ROOM_ALLOC_TLSF) return tlsf&&!tlsf_check(tlsf)&&!tlsf_check_pool(tlsf_get_pool(tlsf));
  if (selected==ROOM_ALLOC_O1HEAP) return o1&&o1heapDoInvariantsHold(o1);
  return 1;
}
size_t room_allocator_control_bytes(void) {
  if (selected==ROOM_ALLOC_MEMOMAN) return mm_size();
  if (selected==ROOM_ALLOC_TLSF) return tlsf_size();
  if (selected==ROOM_ALLOC_O1HEAP) return arena_size-room_allocator_capacity_bytes();
  return 0;
}
size_t room_allocator_capacity_bytes(void) {
  if (selected==ROOM_ALLOC_MEMOMAN) return arena_size-mm_size()-mm_pool_overhead();
  if (selected==ROOM_ALLOC_TLSF) return arena_size-tlsf_size()-tlsf_pool_overhead();
  if (selected==ROOM_ALLOC_O1HEAP&&o1) return o1heapGetDiagnostics(o1).capacity;
  return 0;
}
static void pool_walk(void *ptr,size_t size,int used,void *user) {
  (void)ptr;
  if (!used) *(size_t *)user+=size;
}
size_t room_allocator_free_bytes(void) {
  size_t result=0;
  if (selected==ROOM_ALLOC_MEMOMAN) { mm_pool_t pool=mm_get_pool(mm); if(pool) mm_walk_pool(pool,(mm_walker)pool_walk,&result); }
  else if (selected==ROOM_ALLOC_TLSF) tlsf_walk_pool(tlsf_get_pool(tlsf),pool_walk,&result);
  else if (selected==ROOM_ALLOC_O1HEAP&&o1) { O1HeapDiagnostics d=o1heapGetDiagnostics(o1); result=d.capacity-d.allocated; }
  return result;
}
size_t room_allocator_peak_used_bytes(void) {
  if (selected==ROOM_ALLOC_O1HEAP&&o1) return o1heapGetDiagnostics(o1).peak_allocated;
  return 0;
}
size_t room_allocator_oom_count(void) {
  if (selected==ROOM_ALLOC_O1HEAP&&o1) return (size_t)o1heapGetDiagnostics(o1).oom_count;
  return 0;
}
size_t room_allocator_peak_request_size(void) {
  if (selected==ROOM_ALLOC_O1HEAP&&o1) return o1heapGetDiagnostics(o1).peak_request_size;
  return 0;
}
