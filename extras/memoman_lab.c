/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "raylib.h"
#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include "memoman.h"
#include "../bench/alloc_api.h"
#include "../bench/third_party/tlsf/tlsf.h"
#include "../bench/third_party/o1heap/o1heap/o1heap.h"

#include <stdint.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define ARENA_BYTES (1024u * 1024u)
#define MAX_ALLOCS 16384
#define MAP_BLOCKS 32768
#define MAP_COLS 128
#define MAP_ROWS 12
#define MAP_CELLS (MAP_COLS * MAP_ROWS)
#define EVENT_LOG 128
#define BACKEND_COUNT 4
#define TIMING_WINDOW 128
#define FRAGMENT_SETUP_BLOCKS 1880
#define FRAGMENT_BLOCK_BYTES 492
#define FRAGMENT_PROBE_BYTES (96u * 1024u)
#define EDGE_SIZE_COUNT 16
#define EDGE_ALIGN_COUNT 5
#define EDGE_CASE_COUNT (EDGE_SIZE_COUNT * EDGE_ALIGN_COUNT)
#define SCREEN_W 1440
#define SCREEN_H 900

typedef struct { void *ptr[BACKEND_COUNT]; size_t requested[BACKEND_COUNT], alignment; unsigned char pattern; int logical; } allocation_t;
typedef struct { size_t bytes; int used; } map_block_t;
typedef struct { size_t bytes, used; unsigned starts; } map_cell_t;
typedef struct { char op; size_t id, bytes, align; int ok; } event_t;
typedef struct {
  void *state;
  size_t live_requested, peak_requested, live_allocs, failures, align_unmet, data_errors, contract_violations;
  uint64_t alloc_ns[TIMING_WINDOW], free_ns[TIMING_WINDOW];
  size_t alloc_next, free_next, alloc_count, free_count;
} backend_state_t;

extern const bench_alloc_t bench_memoman;
extern const bench_alloc_t bench_tlsf;
extern const bench_alloc_t bench_rlsf;
extern const bench_alloc_t bench_o1heap;
static const bench_alloc_t *backends[BACKEND_COUNT]={
  &bench_memoman,&bench_tlsf,&bench_rlsf,&bench_o1heap
};

static _Alignas(64) unsigned char arenas[BACKEND_COUNT][ARENA_BYTES];
static backend_state_t backend_state[BACKEND_COUNT];
static allocation_t allocations[MAX_ALLOCS];
static map_block_t map_blocks[MAP_BLOCKS];
static map_cell_t map_cells[MAP_CELLS];
static event_t events[EVENT_LOG];
static size_t map_count, operations;
static size_t alloc_count, map_used, map_free, largest_free, free_blocks;
static unsigned run_seed = 0x4d454d4fu, seed = 0x4d454d4fu;
static size_t event_count, step_limit;
static size_t backend_order_offset;
static int profile, paused, slow = 2, validate_each = 1, invariant_failed, failed_size, harness_limit, export_ok;
static int fragment_stage, fragment_cursor, fragment_count, scenario_complete;
static int fragment_slots[2048];
static size_t fragment_setup_failures[BACKEND_COUNT];
static int fragment_probe_failed[BACKEND_COUNT], fragment_probe_oom[BACKEND_COUNT];
static int fragment_probe_alignment_miss[BACKEND_COUNT];
static int fragment_recovery_ok[BACKEND_COUNT], fragment_recovery_oom[BACKEND_COUNT];
static int fragment_recovery_alignment_miss[BACKEND_COUNT];
static int fragment_probe_attempted, fragment_recovery_attempted, expected_capacity_probe;
static size_t fragment_memoman_free, fragment_memoman_largest, fragment_probe_alignment, forced_alignment;
static const size_t edge_sizes[EDGE_SIZE_COUNT]={1,15,16,17,31,32,33,63,64,65,127,128,129,1024,4096,8192};
static const size_t edge_alignments[EDGE_ALIGN_COUNT]={16,32,64,256,4096};
static int edge_stage,edge_cursor,edge_slots[EDGE_CASE_COUNT],edge_failure_slot,edge_recovery_slot;
static size_t edge_served[BACKEND_COUNT],edge_unsupported[BACKEND_COUNT],edge_contract_violations[BACKEND_COUNT];
static int edge_oom_preserved[BACKEND_COUNT],edge_recovery_ok[BACKEND_COUNT];
static int backend_integrity_failed[BACKEND_COUNT];
static size_t backend_check_count[BACKEND_COUNT];
static unsigned char *text_pixels;
static unsigned char *text_rgba;
static cairo_surface_t *text_surface;
static cairo_t *text_cr;
static PangoLayout *text_layout;
static Texture2D text_texture;
static const char *profile_names[] = {"Particle churn", "Size spectrum", "Fragmentation gauntlet", "Boundary + alignment gauntlet"};
static const char *profile_labels[] = {"Particle churn", "Size spectrum", "Fragmentation", "Edge + alignment"};
static const char *profile_desc[] = {
  "Short and long lived objects collide in a steady stream.",
  "Sweeps mixed sizes, alignments, frees, and moving reallocs.",
  "Fill the arena, free alternating blocks, then probe a 96 KiB fit.",
  "Sweep size boundaries and alignment support; check OOM preservation and recovery."
};
static const char *backend_names[]={"Memoman","Conte TLSF","rlsf","O1Heap"};

/* Raylib is built with the repository's allocator-hook compile definitions. */
void *raylib_test_malloc(size_t n) { return malloc(n); }
void *raylib_test_calloc(size_t n, size_t s) { return s && n > SIZE_MAX/s ? NULL : calloc(n,s); }
void *raylib_test_realloc(void *p, size_t n) { return realloc(p,n); }
void raylib_test_free(void *p) { free(p); }

/* The pinned no_std rlsf bridge aborts on panic and has no unwinder. */
void rust_eh_personality(void) {}

static Color bg = {10, 15, 27, 255};
static Color panel = {19, 27, 44, 255};
static Color panel2 = {25, 36, 56, 255};
static Color muted = {135, 154, 180, 255};
static Color green = {54, 211, 153, 255};
static Color cyan = {64, 190, 235, 255};
static Color orange = {255, 174, 74, 255};
static Color red = {255, 92, 112, 255};

static Vector2 measure_ui_text(const char *text,int size) {
  PangoFontDescription *font=pango_font_description_new();
  pango_font_description_set_family(font,"Noto Sans");
  pango_font_description_set_absolute_size(font,(double)size*PANGO_SCALE);
  pango_layout_set_font_description(text_layout,font);
  pango_layout_set_text(text_layout,text,-1);
  PangoRectangle logical;
  pango_layout_get_pixel_extents(text_layout,NULL,&logical);
  pango_font_description_free(font);
  return (Vector2){(float)logical.width,(float)logical.height};
}

static void ui_text(const char *text, int x, int y, int size, Color color) {
  PangoFontDescription *font=pango_font_description_new();
  pango_font_description_set_family(font,"Noto Sans");
  pango_font_description_set_absolute_size(font,(double)size*PANGO_SCALE);
  pango_layout_set_font_description(text_layout,font);
  pango_layout_set_text(text_layout,text,-1);
  cairo_set_source_rgba(text_cr,color.r/255.0,color.g/255.0,color.b/255.0,color.a/255.0);
  cairo_move_to(text_cr,x,y);
  pango_cairo_show_layout(text_cr,text_layout);
  pango_font_description_free(font);
}

static int init_text_renderer(void) {
  const size_t bytes=(size_t)SCREEN_W*SCREEN_H*4;
  text_pixels=calloc(1,bytes);
  text_rgba=malloc(bytes);
  if (!text_pixels || !text_rgba) return 0;
  text_surface=cairo_image_surface_create_for_data(text_pixels,CAIRO_FORMAT_ARGB32,SCREEN_W,SCREEN_H,SCREEN_W*4);
  if (cairo_surface_status(text_surface)!=CAIRO_STATUS_SUCCESS) return 0;
  text_cr=cairo_create(text_surface);
  if (cairo_status(text_cr)!=CAIRO_STATUS_SUCCESS) return 0;
  cairo_font_options_t *options=cairo_font_options_create();
  cairo_font_options_set_antialias(options,CAIRO_ANTIALIAS_GRAY);
  cairo_font_options_set_hint_style(options,CAIRO_HINT_STYLE_FULL);
  cairo_font_options_set_hint_metrics(options,CAIRO_HINT_METRICS_ON);
  cairo_set_font_options(text_cr,options);
  PangoContext *context=pango_font_map_create_context(pango_cairo_font_map_get_default());
  pango_cairo_context_set_font_options(context,options);
  cairo_font_options_destroy(options);
  text_layout=pango_layout_new(context);
  g_object_unref(context);
  Image blank=GenImageColor(SCREEN_W,SCREEN_H,BLANK);
  text_texture=LoadTextureFromImage(blank);
  UnloadImage(blank);
  return text_texture.id!=0 && text_layout!=NULL;
}

static void begin_text_frame(void) {
  cairo_save(text_cr);
  cairo_set_operator(text_cr,CAIRO_OPERATOR_CLEAR);
  cairo_paint(text_cr);
  cairo_restore(text_cr);
  cairo_set_operator(text_cr,CAIRO_OPERATOR_OVER);
}

static void present_text_frame(void) {
  cairo_surface_flush(text_surface);
  for (size_t i=0;i<(size_t)SCREEN_W*SCREEN_H;i++) {
    const unsigned char *src=text_pixels+i*4;
    unsigned char *dst=text_rgba+i*4;
    unsigned a=src[3];
    dst[0]=a?(unsigned char)((src[2]*255u+a/2u)/a):0;
    dst[1]=a?(unsigned char)((src[1]*255u+a/2u)/a):0;
    dst[2]=a?(unsigned char)((src[0]*255u+a/2u)/a):0;
    dst[3]=(unsigned char)a;
  }
  UpdateTexture(text_texture,text_rgba);
  DrawTexture(text_texture,0,0,WHITE);
}

static void close_text_renderer(void) {
  if (text_texture.id) UnloadTexture(text_texture);
  if (text_layout) g_object_unref(text_layout);
  if (text_cr) cairo_destroy(text_cr);
  if (text_surface) cairo_surface_destroy(text_surface);
  free(text_rgba);
  free(text_pixels);
}

static uint32_t random_u32(void) {
  seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
  return seed;
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec;
}

static void record_timing(size_t backend,int is_free,uint64_t ns) {
  backend_state_t *s=&backend_state[backend];
  uint64_t *row=is_free?s->free_ns:s->alloc_ns;
  size_t *next=is_free?&s->free_next:&s->alloc_next;
  size_t *count=is_free?&s->free_count:&s->alloc_count;
  row[*next]=ns;
  *next=(*next+1)%TIMING_WINDOW;
  if (*count<TIMING_WINDOW) ++*count;
}

static uint64_t percentile_ns(size_t backend,int is_free,unsigned percentile) {
  backend_state_t *s=&backend_state[backend];
  size_t count=is_free?s->free_count:s->alloc_count;
  if (!count) return 0;
  uint64_t copy[TIMING_WINDOW];
  uint64_t *row=is_free?s->free_ns:s->alloc_ns;
  memcpy(copy,row,count*sizeof(*copy));
  for (size_t i=1;i<count;i++) {
    uint64_t v=copy[i]; size_t j=i;
    while (j && copy[j-1]>v) { copy[j]=copy[j-1]; --j; }
    copy[j]=v;
  }
  size_t at=(count*percentile+99)/100;
  if (!at) at=1;
  if (at>count) at=count;
  return copy[at-1];
}

static int choose_slot(void) {
  if (!alloc_count) return -1;
  size_t start = random_u32() % MAX_ALLOCS;
  for (size_t i = 0; i < MAX_ALLOCS; ++i) {
    size_t at = (start + i) % MAX_ALLOCS;
    if (allocations[at].logical) return (int)at;
  }
  return -1;
}

static int free_slot(void) {
  size_t start = random_u32() % MAX_ALLOCS;
  for (size_t i = 0; i < MAX_ALLOCS; ++i) {
    size_t at = (start + i) % MAX_ALLOCS;
    if (!allocations[at].logical) return (int)at;
  }
  return -1;
}

static size_t request_size(void) {
  uint32_t r = random_u32();
  if (profile == 0) {
    if ((r & 15u) == 0) return 2048 + (r % 8192);
    return 24 + (r % 480);
  }
  if (profile == 1) {
    unsigned band = (r >> 8) % 5;
    size_t base = (size_t)16 << band;
    return base + (r % (base * 3 + 1));
  }
  return (operations % 4 == 0) ? 4096 + (r % 16384) : 64 + (r % 1024);
}

static void note_failure(size_t bytes,size_t backend) {
  ++backend_state[backend].failures;
  if (!expected_capacity_probe) paused = 1;
  failed_size=(int)(bytes>0x7fffffff?0x7fffffff:bytes);
}

static void record_event(char op, size_t id, size_t bytes, size_t align, int ok) {
  events[event_count % EVENT_LOG]=(event_t){op,id,bytes,align,ok};
  ++event_count;
}

static int payload_matches(const void *ptr,size_t bytes,unsigned char pattern) {
  if (!bytes) return 1;
  const unsigned char *p=(const unsigned char*)ptr;
  size_t check[]={0,bytes/4,bytes/2,(bytes*3)/4,bytes-1};
  for (size_t i=0;i<sizeof(check)/sizeof(check[0]);i++) if (p[check[i]]!=pattern) return 0;
  return 1;
}

static int do_alloc(size_t requested) {
  int slot = free_slot();
  size_t bytes = requested ? requested : request_size();
  if (slot < 0) { harness_limit=1; paused=1; record_event('H',0,bytes,16,0); ++operations; return -1; }
  size_t alignment = forced_alignment?forced_alignment:16;
  allocation_t *a=&allocations[slot];
  memset(a,0,sizeof(*a)); a->logical=1; a->alignment=alignment;
  a->pattern=(unsigned char)(0x5b^(slot*37u)^(run_seed&0xffu));
  int any_failure=0,service_miss=0;
  for (size_t i=0;i<BACKEND_COUNT;i++) {
    size_t b=(i+backend_order_offset)%BACKEND_COUNT;
    a->requested[b]=bytes;
    uint64_t start=now_ns();
    a->ptr[b]=backends[b]->alloc(backend_state[b].state,bytes,alignment);
    uint64_t elapsed=now_ns()-start; record_timing(b,0,elapsed);
    if (!a->ptr[b]) { note_failure(bytes,b); any_failure=1; continue; }
    if ((uintptr_t)a->ptr[b]%alignment && backends[b]->honors_align) {
      ++backend_state[b].contract_violations; invariant_failed=1; paused=1; backends[b]->free(backend_state[b].state,a->ptr[b],bytes,alignment);
      a->ptr[b]=NULL; continue;
    }
    if ((uintptr_t)a->ptr[b]%alignment) {
      ++backend_state[b].align_unmet;
      service_miss=1;
    }
    memset(a->ptr[b],a->pattern,bytes);
    backend_state[b].live_requested+=bytes;
    ++backend_state[b].live_allocs;
    if (backend_state[b].live_requested>backend_state[b].peak_requested)
      backend_state[b].peak_requested=backend_state[b].live_requested;
  }
  backend_order_offset=(backend_order_offset+1)%BACKEND_COUNT;
  if (any_failure && !expected_capacity_probe) paused=1;
  ++alloc_count;
  ++operations;
  record_event('A',(size_t)slot,bytes,alignment,!any_failure&&!service_miss&&!invariant_failed);
  return slot;
}

static void do_free_slot(int slot) {
  if (slot<0 || slot>=MAX_ALLOCS || !allocations[slot].logical) return;
  allocation_t *a=&allocations[slot];
  size_t bytes=a->requested[0],alignment=a->alignment;
  int data_ok=1;
  for (size_t i=0;i<BACKEND_COUNT;i++) {
    size_t b=(i+backend_order_offset)%BACKEND_COUNT;
    if (!a->ptr[b]) continue;
    if (!payload_matches(a->ptr[b],a->requested[b],a->pattern)) {
      ++backend_state[b].data_errors; invariant_failed=1; paused=1; data_ok=0;
    }
    uint64_t start=now_ns(); backends[b]->free(backend_state[b].state,a->ptr[b],a->requested[b],a->alignment);
    record_timing(b,1,now_ns()-start);
    backend_state[b].live_requested-=a->requested[b];
    --backend_state[b].live_allocs;
  }
  backend_order_offset=(backend_order_offset+1)%BACKEND_COUNT;
  memset(a,0,sizeof(*a));
  --alloc_count; ++operations; record_event('F',(size_t)slot,bytes,alignment,data_ok);
}

static void do_free(void) {
  int slot = choose_slot();
  if (slot < 0) { (void)do_alloc(0); return; }
  do_free_slot(slot);
}

static void do_realloc(void) {
  int slot = choose_slot();
  if (slot < 0) { (void)do_alloc(0); return; }
  size_t next_size = request_size();
  allocation_t *a=&allocations[slot];
  int any_failure=0,service_miss=0;
  for (size_t i=0;i<BACKEND_COUNT;i++) {
    size_t b=(i+backend_order_offset)%BACKEND_COUNT;
    if (!a->ptr[b]) continue;
    if (!payload_matches(a->ptr[b],a->requested[b],a->pattern)) {
      ++backend_state[b].data_errors; invariant_failed=1; paused=1; continue;
    }
    uint64_t start=now_ns();
    void *p=backends[b]->alloc(backend_state[b].state,next_size,a->alignment);
    int align_bad=0;
    if (p) {
      if ((uintptr_t)p%a->alignment && backends[b]->honors_align) {
        ++backend_state[b].contract_violations; invariant_failed=1; paused=1;
        backends[b]->free(backend_state[b].state,p,next_size,a->alignment);
        p=NULL; align_bad=1;
      } else if ((uintptr_t)p%a->alignment) {
        ++backend_state[b].align_unmet;
        service_miss=1;
      }
    }
    if (p) {
      size_t keep=a->requested[b]<next_size?a->requested[b]:next_size;
      memcpy(p,a->ptr[b],keep);
      if (!payload_matches(p,keep,a->pattern)) {
        ++backend_state[b].data_errors; invariant_failed=1; paused=1;
        backends[b]->free(backend_state[b].state,p,next_size,a->alignment);
        p=NULL; align_bad=1;
      }
      if (p && next_size>keep) memset((unsigned char*)p+keep,a->pattern,next_size-keep);
    }
    if (p) {
      backends[b]->free(backend_state[b].state,a->ptr[b],a->requested[b],a->alignment);
      backend_state[b].live_requested-=a->requested[b];
      backend_state[b].live_requested+=next_size;
      a->ptr[b]=p; a->requested[b]=next_size;
      if (backend_state[b].live_requested>backend_state[b].peak_requested)
        backend_state[b].peak_requested=backend_state[b].live_requested;
    } else if (!align_bad) { note_failure(next_size,b); any_failure=1; }
    record_timing(b,0,now_ns()-start);
  }
  backend_order_offset=(backend_order_offset+1)%BACKEND_COUNT;
  ++operations;
  record_event('R',(size_t)slot,next_size,a->alignment,!any_failure&&!service_miss&&!invariant_failed);
  if (any_failure) paused=1;
}

static int validate_now(void) {
  return backend_state[0].state && mm_validate((mm_t)backend_state[0].state);
}

static int backend_service_complete(size_t backend) {
  return backend_state[backend].failures==0 && backend_state[backend].align_unmet==0;
}

static int validate_backends(void) {
  int ok=1;
  for (size_t b=0;b<BACKEND_COUNT;b++) {
    int valid=1;
    if (b!=2) ++backend_check_count[b];
    if (b==0) valid=validate_now();
    else if (b==1) {
      tlsf_t tlsf=(tlsf_t)backend_state[b].state;
      valid=tlsf && !tlsf_check(tlsf) && !tlsf_check_pool(tlsf_get_pool(tlsf));
    } else if (b==3) {
      valid=backend_state[b].state && o1heapDoInvariantsHold((O1HeapInstance*)backend_state[b].state);
    }
    if (!valid) {
      backend_integrity_failed[b]=1;
      ok=0;
    }
  }
  return ok;
}

static const char *structural_check_status(size_t backend) {
  if (backend==2) return "unavailable";
  if (!backend_check_count[backend]) return "not_run";
  return backend_integrity_failed[backend]?"failed":"pass";
}

static const char *fragment_probe_label(size_t backend) {
  if (!fragment_probe_attempted) return "NOT RUN";
  if (fragment_probe_oom[backend]) return "OOM";
  if (fragment_probe_alignment_miss[backend]) return "ALIGN";
  return fragment_probe_failed[backend]?"FAIL":"FIT";
}

static const char *fragment_recovery_label(size_t backend) {
  if (!fragment_recovery_attempted) return "NOT RUN";
  if (fragment_recovery_oom[backend]) return "OOM";
  if (fragment_recovery_alignment_miss[backend]) return "ALIGN";
  return fragment_recovery_ok[backend]?"PASS":"FAIL";
}

static int memoman_probe_is_fragmentation_limited(void) {
  return fragment_probe_attempted &&
    fragment_memoman_free >= FRAGMENT_PROBE_BYTES &&
    fragment_memoman_largest < FRAGMENT_PROBE_BYTES;
}

static void refresh_map(void);

static void step_workload(void) {
  if (profile==3) {
    if (edge_stage==0) {
      if (edge_cursor<EDGE_CASE_COUNT) {
        size_t i=(size_t)edge_cursor;
        size_t b=i/EDGE_ALIGN_COUNT;
        size_t a=i%EDGE_ALIGN_COUNT;
        forced_alignment=edge_alignments[a];
        size_t before_misses[BACKEND_COUNT],before_violations[BACKEND_COUNT];
        for (size_t k=0;k<BACKEND_COUNT;k++) {
          before_misses[k]=backend_state[k].align_unmet;
          before_violations[k]=backend_state[k].contract_violations;
        }
        int slot=do_alloc(edge_sizes[b]);
        forced_alignment=0;
        edge_slots[i]=slot;
        for (size_t k=0;k<BACKEND_COUNT;k++) {
          int unsupported=!backends[k]->honors_align && edge_alignments[a]>16;
          if (unsupported) ++edge_unsupported[k];
          else if (slot>=0 && allocations[slot].ptr[k] && backend_state[k].align_unmet==before_misses[k]) ++edge_served[k];
          if (backend_state[k].contract_violations>before_violations[k]) ++edge_contract_violations[k];
        }
        ++edge_cursor;
      } else { edge_stage=1; }
    } else if (edge_stage==1) {
      /* The oversized request must fail without disturbing any live payload. */
      size_t failures_before[BACKEND_COUNT];
      for (size_t k=0;k<BACKEND_COUNT;k++) failures_before[k]=backend_state[k].failures;
      expected_capacity_probe=1;
      int slot=do_alloc(ARENA_BYTES);
      expected_capacity_probe=0;
      edge_failure_slot=slot;
      for (size_t k=0;k<BACKEND_COUNT;k++) {
        int intact=1;
        for (size_t i=0;i<EDGE_CASE_COUNT;i++) if (edge_slots[i]>=0) {
          allocation_t *a=&allocations[edge_slots[i]];
          if (a->ptr[k]) {
            const unsigned char *bytes=(const unsigned char*)a->ptr[k];
            for (size_t j=0;j<a->requested[k];j++) if (bytes[j]!=a->pattern) { intact=0; break; }
          }
        }
        edge_oom_preserved[k]=!backend_state[k].data_errors && intact && backend_state[k].failures>failures_before[k];
        if (!intact) { ++backend_state[k].data_errors; invariant_failed=1; paused=1; }
      }
      edge_stage=2;
    } else if (edge_stage==2) {
      for (size_t i=0;i<EDGE_CASE_COUNT;i++) if (edge_slots[i]>=0) do_free_slot(edge_slots[i]);
      if (edge_failure_slot>=0) do_free_slot(edge_failure_slot);
      edge_stage=3;
    } else if (edge_stage==3) {
      int slot=do_alloc(64u*1024u);
      edge_recovery_slot=slot;
      for (size_t k=0;k<BACKEND_COUNT;k++) edge_recovery_ok[k]=slot>=0&&allocations[slot].ptr[k]!=NULL;
      edge_stage=4; scenario_complete=1;
    }
    if (validate_each && !validate_backends()) { invariant_failed=1; paused=1; }
    return;
  }
  if (profile==2) {
    if (fragment_stage==0) {
      expected_capacity_probe=1;
      int slot=do_alloc(FRAGMENT_BLOCK_BYTES);
      expected_capacity_probe=0;
      if (slot>=0) {
        fragment_slots[fragment_count++]=slot;
        for (size_t b=0;b<BACKEND_COUNT;b++)
          if (!allocations[slot].ptr[b]) ++fragment_setup_failures[b];
      }
      if (fragment_count>=FRAGMENT_SETUP_BLOCKS) { fragment_stage=1; fragment_cursor=0; }
    } else if (fragment_stage==1) {
      if (fragment_cursor<fragment_count) {
        do_free_slot(fragment_slots[fragment_cursor]); fragment_cursor+=2;
      } else { fragment_stage=2; }
    } else if (fragment_stage==2) {
      refresh_map();
      fragment_memoman_free=map_free;
      fragment_memoman_largest=largest_free;
      expected_capacity_probe=1;
      forced_alignment=16;
      int slot=do_alloc(FRAGMENT_PROBE_BYTES);
      forced_alignment=0;
      expected_capacity_probe=0;
      fragment_probe_attempted=1;
      if (slot>=0) for (size_t b=0;b<BACKEND_COUNT;b++) {
        void *p=allocations[slot].ptr[b];
        fragment_probe_oom[b]=p==NULL;
        fragment_probe_alignment_miss[b]=p && (uintptr_t)p%allocations[slot].alignment!=0;
        fragment_probe_failed[b]=!p || fragment_probe_alignment_miss[b];
      }
      fragment_probe_alignment=slot>=0?allocations[slot].alignment:16;
      if (slot>=0 && fragment_count<2048) fragment_slots[fragment_count++]=slot;
      fragment_stage=3; fragment_cursor=0;
    } else if (fragment_stage==3) {
      if (fragment_cursor<fragment_count) {
        do_free_slot(fragment_slots[fragment_cursor]); fragment_cursor++;
      } else { fragment_stage=4; }
    } else if (fragment_stage==4) {
      forced_alignment=fragment_probe_alignment?fragment_probe_alignment:16;
      int slot=do_alloc(FRAGMENT_PROBE_BYTES);
      forced_alignment=0;
      fragment_recovery_attempted=1;
      for (size_t b=0;b<BACKEND_COUNT;b++) {
        void *p=slot>=0?allocations[slot].ptr[b]:NULL;
        fragment_recovery_oom[b]=p==NULL;
        fragment_recovery_alignment_miss[b]=p && (uintptr_t)p%allocations[slot].alignment!=0;
        fragment_recovery_ok[b]=p && !fragment_recovery_alignment_miss[b];
      }
      fragment_stage=5;
      scenario_complete=1;
    } else { paused=1; scenario_complete=1; }
    if (validate_each && !validate_backends()) { invariant_failed=1; paused=1; }
    return;
  }
  int choice = (int)(random_u32() % 100);
  if (choice < 47) (void)do_alloc(0);
  else if (choice < 86) do_free();
  else do_realloc();
  if (validate_each && !validate_backends()) { invariant_failed=1; paused=1; }
}

static void capture_block(void *ptr, size_t size, int used, void *user) {
  (void)ptr; (void)user;
  if (map_count >= MAP_BLOCKS) return;
  map_blocks[map_count++] = (map_block_t){size, used};
  if (used) map_used += size;
  else { map_free += size; ++free_blocks; if (size > largest_free) largest_free = size; }
}

static void refresh_map(void) {
  map_count = map_used = map_free = largest_free = free_blocks = 0;
  if (backend_state[0].state) mm_walk_pool(mm_get_pool((mm_t)backend_state[0].state), capture_block, NULL);
  memset(map_cells,0,sizeof(map_cells));
  size_t total=map_used+map_free, offset=0;
  if (!total) return;
  for (size_t i=0;i<map_count;i++) {
    size_t block_end=offset+map_blocks[i].bytes;
    size_t first=offset*MAP_CELLS/total;
    size_t last=block_end ? (block_end-1)*MAP_CELLS/total : first;
    if (first>=MAP_CELLS) first=MAP_CELLS-1;
    if (last>=MAP_CELLS) last=MAP_CELLS-1;
    for (size_t c=first;c<=last;c++) {
      size_t cell_start=c*total/MAP_CELLS, cell_end=(c+1)*total/MAP_CELLS;
      size_t lo=offset>cell_start?offset:cell_start;
      size_t hi=block_end<cell_end?block_end:cell_end;
      if (hi>lo) {
        map_cells[c].bytes=cell_end-cell_start;
        if (map_blocks[i].used) map_cells[c].used+=hi-lo;
      }
      if (c==first) ++map_cells[c].starts;
    }
    offset=block_end;
  }
}

static void reset_lab(unsigned new_seed) {
  memset(allocations, 0, sizeof(allocations));
  memset(backend_state,0,sizeof(backend_state));
  memset(backend_integrity_failed,0,sizeof(backend_integrity_failed));
  memset(backend_check_count,0,sizeof(backend_check_count));
  backend_order_offset=0;
  invariant_failed=0;
  paused=0;
  for (size_t b=0;b<BACKEND_COUNT;b++) {
    memset(arenas[b],0,sizeof(arenas[b]));
    size_t budget=ARENA_BYTES;
    if (backends[b]==&bench_rlsf && backends[b]->overhead()<budget) budget-=backends[b]->overhead();
    backend_state[b].state=backends[b]->init(arenas[b],budget);
    if (!backend_state[b].state) { invariant_failed=1; paused=1; }
  }
  alloc_count = operations = 0;
  failed_size = harness_limit = 0;
  fragment_stage=fragment_cursor=fragment_count=scenario_complete=0;
  memset(fragment_setup_failures,0,sizeof(fragment_setup_failures));
  memset(fragment_probe_failed,0,sizeof(fragment_probe_failed));
  memset(fragment_probe_oom,0,sizeof(fragment_probe_oom));
  memset(fragment_probe_alignment_miss,0,sizeof(fragment_probe_alignment_miss));
  memset(fragment_recovery_ok,0,sizeof(fragment_recovery_ok));
  memset(fragment_recovery_oom,0,sizeof(fragment_recovery_oom));
  memset(fragment_recovery_alignment_miss,0,sizeof(fragment_recovery_alignment_miss));
  fragment_probe_attempted=fragment_recovery_attempted=expected_capacity_probe=0;
  fragment_memoman_free=fragment_memoman_largest=fragment_probe_alignment=forced_alignment=0;
  edge_stage=edge_cursor=0; edge_failure_slot=edge_recovery_slot=-1;
  memset(edge_served,0,sizeof(edge_served)); memset(edge_unsupported,0,sizeof(edge_unsupported));
  memset(edge_contract_violations,0,sizeof(edge_contract_violations));
  memset(edge_oom_preserved,0,sizeof(edge_oom_preserved)); memset(edge_recovery_ok,0,sizeof(edge_recovery_ok));
  for (size_t i=0;i<EDGE_CASE_COUNT;i++) edge_slots[i]=-1;
  run_seed = seed = new_seed ? new_seed : 1u;
  event_count=0;
  export_ok=0;
  memset(events,0,sizeof(events));
  refresh_map();
}

static void textf(int x, int y, int size, Color c, const char *fmt, ...) {
  char buffer[256]; va_list args;
  va_start(args, fmt); vsnprintf(buffer, sizeof(buffer), fmt, args); va_end(args);
  ui_text(buffer, x, y, size, c);
}

static void card(int x, int y, int w, int h) {
  DrawRectangleRounded((Rectangle){(float)x,(float)y,(float)w,(float)h}, 0.12f, 8, panel);
  DrawRectangleRoundedLines((Rectangle){(float)x,(float)y,(float)w,(float)h}, 0.12f, 8, (Color){42,58,82,255});
}

static void draw_header(void) {
  ui_text("MEMOMAN MEMORY LAB",36,25,29,RAYWHITE);
  ui_text("Same seeded workload, four real allocator backends",38,65,15,muted);
  int memoman_bad=backend_integrity_failed[0]||backend_state[0].data_errors;
  Color status=memoman_bad?red:validate_each?green:orange;
  DrawCircle(1196,47,6,status);
  textf(1212,37,15,status,memoman_bad?"MEMOMAN INTEGRITY FAILED":validate_each?"MEMOMAN INTEGRITY OK":"MEMOMAN CHECKS OFF");
  DrawLine(36,108,SCREEN_W-36,108,(Color){42,58,82,255});
}

static Color blend(Color a, Color b, float t) {
  if (t<0) t=0;
  if (t>1) t=1;
  return (Color){(unsigned char)(a.r+(b.r-a.r)*t),(unsigned char)(a.g+(b.g-a.g)*t),
    (unsigned char)(a.b+(b.b-a.b)*t),255};
}

static void draw_memory_map(void) {
  const int x=52,y=244,w=880,h=248;
  card(36,126,916,396);
  ui_text("MEMOMAN POOL MAP",56,143,18,RAYWHITE);
  ui_text("Address heatmap; bins may combine blocks; higher largest/free means less fragmented",56,169,13,muted);
  textf(56,196,13,muted,"FREE %zu KiB   |   LARGEST %zu KiB   |   LARGEST/FREE %.2f",
    map_free/1024,largest_free/1024,map_free?(float)largest_free/(float)map_free:1.0f);
  textf(570,193,11,muted,"LIVE"); textf(570,208,18,cyan,"%zu",backend_state[0].live_allocs);
  textf(668,193,11,muted,"REQUESTED"); textf(668,208,18,green,"%zu KiB",backend_state[0].live_requested/1024);
  textf(785,193,11,muted,"OOM"); textf(785,208,18,backend_state[0].failures?orange:green,"%zu",backend_state[0].failures);
  textf(860,193,11,muted,"PEAK"); textf(860,208,18,orange,"%zu",backend_state[0].peak_requested/1024);
  DrawRectangleRounded((Rectangle){(float)x,(float)y,(float)w,(float)h},0.035f,4,(Color){11,18,30,255});
  Vector2 mouse=GetMousePosition();
  int hover=-1;
  for (int i=0;i<MAP_CELLS;i++) {
    int col=i%MAP_COLS,row=i/MAP_COLS;
    float cw=(float)w/MAP_COLS,ch=(float)h/MAP_ROWS;
    Rectangle cell={(float)x+col*cw+0.5f,(float)y+row*ch+1,cw-1,ch-2};
    float used=map_cells[i].bytes?(float)map_cells[i].used/(float)map_cells[i].bytes:0;
    Color shade=blend((Color){38,55,78,255},(Color){50,204,159,255},used);
    if (used>0.05f && used<0.95f) shade=blend(shade,cyan,0.26f);
    DrawRectangleRounded(cell,0.16f,2,shade);
    if (CheckCollisionPointRec(mouse,cell)) hover=i;
  }
  DrawRectangle(56,505,10,10,green); ui_text("allocated",72,501,12,muted);
  DrawRectangle(164,505,10,10,(Color){38,55,78,255}); ui_text("free",180,501,12,muted);
  DrawRectangle(238,505,10,10,cyan); ui_text("mixed",254,501,12,muted);
  if (hover>=0) {
    float used=map_cells[hover].bytes?(float)map_cells[hover].used/(float)map_cells[hover].bytes:0;
    textf(575,501,12,cyan,"Region %d / %d  |  %.0f%% used  |  %u block starts",
      hover+1,MAP_CELLS,used*100,map_cells[hover].starts);
  } else textf(820,501,12,muted,"%zu physical blocks",map_count);
}

static void draw_size_bubbles(void) {
  const int x=978,y=126,w=426,h=396;
  card(x,y,w,h);
  ui_text("MEMOMAN SIZE MIX",x+22,y+17,18,RAYWHITE);
  ui_text("Exact counts; bubble size is capped for display",x+22,y+43,14,muted);
  int buckets[8]={0};
  for (size_t i=0;i<MAX_ALLOCS;i++) if (allocations[i].logical && allocations[i].ptr[0]) {
    size_t n=allocations[i].requested[0]; int b=0;
    while (n>32 && b<7) { n>>=1; ++b; }
    ++buckets[b];
  }
  const char *names[]={"<=32 B","64 B","128 B","256 B","512 B","1 KiB","2 KiB","4 KiB+"};
  for (int i=0;i<8;i++) {
    int cx=x+58+(i%4)*99,cy=y+145+(i/4)*124;
    float r=17.0f+sqrtf((float)buckets[i])*2.0f;
    if (r>36.0f) r=36.0f;
    Color c=(Color){(unsigned char)(50+i*12),(unsigned char)(164+i*7),(unsigned char)(208-i*7),245};
    DrawCircle(cx,cy,r,c); DrawCircleLines(cx,cy,r+1,(Color){205,232,248,170});
    char count[32]; snprintf(count,sizeof(count),"%d",buckets[i]);
    Vector2 measure=measure_ui_text(count,13);
    ui_text(count,(int)(cx-measure.x/2),(int)(cy-measure.y/2),13,RAYWHITE);
    Vector2 label=measure_ui_text(names[i],13);
    ui_text(names[i],(int)(cx-label.x/2),cy+44,13,muted);
  }
  if (GetMousePosition().x>=x && GetMousePosition().x<=x+w && GetMousePosition().y>=y+70 && GetMousePosition().y<=y+320)
    ui_text("Live objects, not requested bytes",x+22,y+350,12,muted);
}

static void draw_backend_comparison(void) {
  const int x=978,y=540,w=426,h=315;
  card(x,y,w,h);
  ui_text("LIVE BACKEND COMPARISON",x+20,y+12,17,RAYWHITE);
  ui_text("1 MiB each; rlsf control charged",x+20,y+37,12,muted);
  ui_text("Bars=live bytes; ALN=align misses; C=check D=data",x+20,y+54,10,muted);
  DrawLine(x+18,y+73,x+w-18,y+73,(Color){42,58,82,255});
  for (size_t b=0;b<BACKEND_COUNT;b++) {
    int row_y=y+82+(int)b*52;
    if (b==0) DrawRectangleRounded((Rectangle){(float)(x+12),(float)(row_y-5),(float)(w-24),50},0.1f,5,(Color){24,40,57,255});
    ui_text(backend_names[b],x+20,row_y,15,b==0?cyan:RAYWHITE);
    textf(x+112,row_y,13,muted,"OOM %zu",backend_state[b].failures);
    textf(x+178,row_y,13,muted,"ALN %zu",backend_state[b].align_unmet);
    float use=(float)backend_state[b].live_requested/ARENA_BYTES;
    if (use>1) use=1;
    DrawRectangleRounded((Rectangle){(float)(x+20),(float)(row_y+23),100,8},0.4f,3,(Color){37,53,74,255});
    if (use>0) DrawRectangleRounded((Rectangle){(float)(x+20),(float)(row_y+23),100*use,8},0.4f,3,b==0?green:cyan);
    textf(x+130,row_y+19,13,muted,"%zu KiB req",backend_state[b].live_requested/1024);
    textf(x+232,row_y+19,10,muted,"A/R %llu | F %llu ns",
      (unsigned long long)percentile_ns(b,0,50),(unsigned long long)percentile_ns(b,1,50));
    const char *check=!validate_each?"OFF":b==2?"N/A":backend_check_count[b]==0?"WAIT":backend_integrity_failed[b]?"FAIL":"OK";
    textf(x+320,row_y,9,(backend_integrity_failed[b]||backend_state[b].data_errors)?red:muted,
      "C:%s D:%zu",check,backend_state[b].data_errors);
  }
  ui_text("Live timing includes emulated realloc + timer overhead.",x+20,y+302,10,muted);
}

static int hit(Rectangle r) { return IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(GetMousePosition(),r); }

static void draw_button(Rectangle r,const char *label,int active,int accent) {
  int hot=CheckCollisionPointRec(GetMousePosition(),r);
  Color fill=active?cyan:(hot?(Color){43,62,89,255}:panel2);
  DrawRectangleRounded(r,0.16f,6,fill);
  if (!active) DrawRectangleRoundedLines(r,0.16f,6,(Color){53,72,99,255});
  Vector2 size=measure_ui_text(label,14);
  ui_text(label,(int)(r.x+(r.width-size.x)/2),(int)(r.y+(r.height-size.y)/2)-1,14,active?bg:(accent?cyan:RAYWHITE));
}

static int save_run(void) {
  char output[16000];
  size_t n=0;
  int allocator_integrity_ok=!invariant_failed&&validate_now();
  for (size_t b=0;b<BACKEND_COUNT;b++) if (backend_state[b].data_errors) allocator_integrity_ok=0;
  int workload_complete=!harness_limit&&(profile>=2?scenario_complete:(step_limit&&operations>=step_limit));
  int fragmentation_expectations_met=profile!=2 || (workload_complete &&
    memoman_probe_is_fragmentation_limited() && fragment_probe_oom[0] &&
    !fragment_probe_alignment_miss[0] && fragment_recovery_attempted && fragment_recovery_ok[0]);
  n+=(size_t)snprintf(output+n,sizeof(output)-n,
    "{\n  \"schema_version\":1,\n  \"total_budget_bytes\":1048576,\n  \"profile\":\"%s\",\n  \"profile_id\":%d,\n  \"seed\":\"0x%08X\",\n  \"operations\":%zu,\n  \"replay_command\":\"build/memoman-lab/memoman_lab --profile %d --seed 0x%08X --steps %zu\",\n  \"realloc_mode\":\"allocate-copy-free on every backend\",\n  \"operation_log_is_recent_tail\":true,\n  \"backends\":[",
    profile_names[profile],profile,run_seed,operations,profile,run_seed,operations);
  for (size_t b=0;b<BACKEND_COUNT;b++)
    n+=(size_t)snprintf(output+n,sizeof(output)-n,
      "%s{\"name\":\"%s\",\"version\":\"%s\",\"allocator_integrity_ok\":%s,\"requested_service_complete\":%s,\"structural_check\":\"%s\",\"structural_checks_run\":%zu,\"control_bytes\":%zu,\"live_requested_bytes\":%zu,\"peak_requested_bytes\":%zu,\"live_allocations\":%zu,\"allocation_failures\":%zu,\"alignment_misses\":%zu,\"contract_violations\":%zu,\"edge_cases_served\":%zu,\"edge_cases_unsupported\":%zu,\"edge_contract_violations\":%zu,\"oom_preserved_live_payload\":%s,\"recovery_allocation_ok\":%s,\"data_errors\":%zu,\"alloc_realloc_p50_ns\":%llu,\"alloc_realloc_p95_ns\":%llu,\"free_p50_ns\":%llu}",
      b?",":"",backend_names[b],backends[b]->version,
      backend_integrity_failed[b]||backend_state[b].data_errors?"false":"true",
      backend_service_complete(b)?"true":"false",structural_check_status(b),backend_check_count[b],backends[b]->overhead(),backend_state[b].live_requested,backend_state[b].peak_requested,
      backend_state[b].live_allocs,backend_state[b].failures,backend_state[b].align_unmet,backend_state[b].contract_violations,
      edge_served[b],edge_unsupported[b],edge_contract_violations[b],edge_oom_preserved[b]?"true":"false",edge_recovery_ok[b]?"true":"false",backend_state[b].data_errors,
      (unsigned long long)percentile_ns(b,0,50),(unsigned long long)percentile_ns(b,0,95),
      (unsigned long long)percentile_ns(b,1,50));
  n+=(size_t)snprintf(output+n,sizeof(output)-n,
    "],\n  \"allocator_integrity_ok\":%s,\n  \"workload_complete\":%s,\n  \"scenario_expectations_met\":%s,\n  \"harness_limit\":%s,\n  \"validation_each_op\":%s,\n  \"memoman\":{\"mm_validate\":%s,\"free_bytes\":%zu,\"largest_free_block\":%zu},\n"
    "  \"fragmentation\":{\"setup_blocks\":%d,\"block_bytes\":%d,\"probe_bytes\":%u,\"probe_alignment\":%zu,\"probe_attempted\":%s,\"memoman_free_before_probe\":%zu,\"memoman_largest_free_before_probe\":%zu,\"memoman_probe_is_fragmentation_limited\":%s,\"recovery_attempted\":%s,\"backends\":[",
    allocator_integrity_ok?"true":"false",workload_complete?"true":"false",fragmentation_expectations_met?"true":"false",harness_limit?"true":"false",validate_each?"true":"false",
    validate_now()?"true":"false",map_free,largest_free,FRAGMENT_SETUP_BLOCKS,FRAGMENT_BLOCK_BYTES,
    FRAGMENT_PROBE_BYTES,fragment_probe_alignment,fragment_probe_attempted?"true":"false",fragment_memoman_free,
    fragment_memoman_largest,
    memoman_probe_is_fragmentation_limited()?"true":"false",
    fragment_recovery_attempted?"true":"false");
  for (size_t b=0;b<BACKEND_COUNT;b++)
    n+=(size_t)snprintf(output+n,sizeof(output)-n,
      "%s{\"name\":\"%s\",\"setup_failures\":%zu,\"probe_failed\":%s,\"probe_expected_oom\":%s,\"probe_fragmentation_classified\":%s,\"probe_outcome_as_expected\":%s,\"probe_oom\":%s,\"probe_alignment_miss\":%s,\"recovery_oom\":%s,\"recovery_alignment_miss\":%s,\"recovery_ok\":%s}",
      b?",":"",backend_names[b],fragment_setup_failures[b],
      fragment_probe_attempted&&fragment_probe_failed[b]?"true":"false",
      b==0?(fragment_probe_attempted?(memoman_probe_is_fragmentation_limited()?"true":"false"):"null"):"null",
      b==0?(fragment_probe_attempted&&memoman_probe_is_fragmentation_limited()?(fragment_probe_oom[b]&&!fragment_probe_alignment_miss[b]?"true":"false"):"null"):"null",
      b==0?(fragment_probe_attempted?(memoman_probe_is_fragmentation_limited()?"true":"false"):"null"):"null",
      fragment_probe_attempted&&fragment_probe_oom[b]?"true":"false",
      fragment_probe_attempted&&fragment_probe_alignment_miss[b]?"true":"false",
      fragment_recovery_attempted&&fragment_recovery_oom[b]?"true":"false",
      fragment_recovery_attempted&&fragment_recovery_alignment_miss[b]?"true":"false",
      fragment_recovery_attempted&&fragment_recovery_ok[b]?"true":"false");
  n+=(size_t)snprintf(output+n,sizeof(output)-n," ]},\n  \"recent_operations\":[");
  size_t first=event_count>EVENT_LOG?event_count-EVENT_LOG:0;
  for (size_t i=first;i<event_count && n+80<sizeof(output);i++) {
    event_t e=events[i%EVENT_LOG];
    n+=(size_t)snprintf(output+n,sizeof(output)-n,"%s{\"op\":\"%c\",\"id\":%zu,\"bytes\":%zu,\"align\":%zu,\"ok\":%s}",
      i==first?"":",",e.op,e.id,e.bytes,e.align,e.ok?"true":"false");
  }
  snprintf(output+n,sizeof(output)-n,"]\n}\n");
  return SaveFileText("memoman-lab-run.json",output);
}

static void draw_controls(void) {
  const int x=36,y=540;
  card(x,y,916,315);
  ui_text("STRESS SCENARIO",x+20,y+16,15,muted);
  Rectangle profiles[4];
  for (int i=0;i<4;i++) {
    profiles[i]=(Rectangle){(float)(x+20+i*218),(float)(y+46),206,42};
    char label[96]; snprintf(label,sizeof(label),"%d   %s",i+1,profile_labels[i]);
    draw_button(profiles[i],label,i==profile,0);
    if (hit(profiles[i])) { profile=i; paused=0; reset_lab(run_seed); }
  }
  ui_text(profile_desc[profile],x+22,y+98,13,muted);
  DrawLine(x+20,y+125,x+896,y+125,(Color){42,58,82,255});
  Rectangle actions[]={
    {(float)(x+20),(float)(y+139),150,40},{(float)(x+182),(float)(y+139),118,40},
    {(float)(x+312),(float)(y+139),145,40},{(float)(x+469),(float)(y+139),190,40},
    {(float)(x+671),(float)(y+139),225,40}
  };
  draw_button(actions[0],paused?"Resume [Space]":"Pause [Space]",0,1);
  draw_button(actions[1],"Step [N]",0,0);
  draw_button(actions[2],"New seed [R]",0,0);
  draw_button(actions[3],validate_each?"Validate [V]  ON":"Validate [V]  OFF",validate_each,0);
  draw_button(actions[4],"Export [E]",0,1);
  if (hit(actions[0])) paused=!paused;
  if (hit(actions[1])) { if (!invariant_failed && !harness_limit && !scenario_complete) { paused=1; step_workload(); paused=1; } }
  if (hit(actions[2])) { unsigned next=run_seed+0x9e3779b9u; reset_lab(next); paused=0; }
  if (hit(actions[3])) validate_each=!validate_each;
  if (hit(actions[4])) export_ok=save_run();
  textf(x+22,y+190,12,muted,"RUN %zu ops   |   seed 0x%08X   |   speed %dx   |   +/-",operations,run_seed,slow);
  if (export_ok) ui_text("Saved memoman-lab-run.json",x+690,y+190,12,green);
  if (invariant_failed) {
    DrawRectangleRounded((Rectangle){(float)(x+20),(float)(y+218),876,70},0.10f,6,(Color){73,34,48,255});
    ui_text("INVARIANT FAILURE - run paused",x+34,y+228,15,red);
    textf(x+34,y+252,12,(Color){255,194,200,255},"Seed 0x%08X after %zu operations. Export to preserve the recent operation log.",run_seed,operations);
  } else if (scenario_complete && profile==2) {
    DrawRectangleRounded((Rectangle){(float)(x+20),(float)(y+218),876,70},0.10f,6,(Color){67,51,31,255});
    ui_text("FRAGMENTATION SCENARIO COMPLETE",x+34,y+228,15,orange);
    textf(x+34,y+249,10,(Color){247,218,171,255},"96 KiB probe: M %s / %s  TLSF %s / %s  rlsf %s / %s  O1 %s / %s  (probe / recovery)",
      fragment_probe_label(0),fragment_recovery_label(0),fragment_probe_label(1),fragment_recovery_label(1),
      fragment_probe_label(2),fragment_recovery_label(2),fragment_probe_label(3),fragment_recovery_label(3));
    textf(x+34,y+267,11,(Color){247,218,171,255},"Memoman before probe: largest %zu KiB of %zu KiB free; probe alignment %zu B.",
      fragment_memoman_largest/1024,fragment_memoman_free/1024,fragment_probe_alignment);
  } else if (scenario_complete && profile==3) {
    DrawRectangleRounded((Rectangle){(float)(x+20),(float)(y+218),876,70},0.10f,6,(Color){24,40,57,255});
    ui_text("EDGE / CAPABILITY GAUNTLET COMPLETE",x+34,y+228,15,green);
    textf(x+34,y+251,11,muted,"Memoman served %zu/%d; unsupported %zu; contract violations %zu; OOM payload preserved %s; recovery %s",
      edge_served[0],EDGE_CASE_COUNT,edge_unsupported[0],edge_contract_violations[0],edge_oom_preserved[0]?"YES":"NO",edge_recovery_ok[0]?"PASS":"FAIL");
    textf(x+34,y+268,10,muted,"TLSF %zu/%d  rlsf %zu/%d  O1Heap %zu/%d cases served; adapter capability is reported in export.",
      edge_served[1],EDGE_CASE_COUNT,edge_served[2],EDGE_CASE_COUNT,edge_served[3],EDGE_CASE_COUNT);
  } else if (failed_size || harness_limit || scenario_complete) {
    DrawRectangleRounded((Rectangle){(float)(x+20),(float)(y+218),876,70},0.10f,6,(Color){67,51,31,255});
    ui_text(scenario_complete?"SCENARIO COMPLETE":harness_limit?"HARNESS TRACKING LIMIT":"CAPACITY EDGE - allocator stayed valid",x+34,y+228,15,orange);
  textf(x+34,y+252,12,(Color){247,218,171,255},"Last failed request: %d B   |   total OOM %zu   |   Memoman mm_validate: %s",failed_size,
    backend_state[0].failures+backend_state[1].failures+backend_state[2].failures+backend_state[3].failures,
    validate_now()?"PASS":"FAIL");
  } else {
    ui_text("Each operation checks returned alignment; mm_validate runs after every step.",x+22,y+230,13,green);
    ui_text("Click a scenario, pause, single-step, or export the seed and recent operation sequence.",x+22,y+254,12,muted);
  }
}

static int run_headless(unsigned initial_seed) {
  size_t target=step_limit?step_limit:5000;
  reset_lab(initial_seed);
  size_t calls=0;
  while (operations<target && calls<target*4+64 && !invariant_failed && !harness_limit && !scenario_complete) {
    paused=0;
    step_workload();
    ++calls;
  }
  refresh_map();
  int allocator_correct=!invariant_failed&&validate_now();
  int requested_service_complete=1;
  size_t total_failures=0;
  for (size_t b=0;b<BACKEND_COUNT;b++) {
    if (backend_state[b].data_errors) allocator_correct=0;
    if (!backend_service_complete(b)) requested_service_complete=0;
    total_failures+=backend_state[b].failures;
  }
  int workload_complete=!harness_limit&&(profile>=2?scenario_complete:operations>=target);
  int probe_is_fragmentation_limited=memoman_probe_is_fragmentation_limited();
  int scenario_expectations_met=profile!=2 || (workload_complete && probe_is_fragmentation_limited &&
    fragment_probe_oom[0] && !fragment_probe_alignment_miss[0] &&
    fragment_recovery_attempted && fragment_recovery_ok[0]);
  printf("{\"schema_version\":1,\"profile\":%d,\"seed\":\"0x%08X\",\"steps_requested\":%zu,\"steps_executed\":%zu,\"allocator_correct\":%s,\"requested_service_complete\":%s,\"workload_complete\":%s,\"scenario_expectations_met\":%s,\"harness_limit\":%s,\"validation_each_op\":%s,\"memoman_validate\":%s,\"capacity_failures\":%zu,\"fragmentation\":{\"setup_blocks\":%d,\"block_bytes\":%d,\"probe_bytes\":%u,\"probe_alignment\":%zu,\"probe_attempted\":%s,\"memoman_free_before_probe\":%zu,\"memoman_largest_free_before_probe\":%zu,\"memoman_probe_is_fragmentation_limited\":%s,\"recovery_attempted\":%s,\"backends\":[",
    profile,run_seed,target,operations,allocator_correct?"true":"false",requested_service_complete?"true":"false",workload_complete?"true":"false",scenario_expectations_met?"true":"false",
    harness_limit?"true":"false",validate_each?"true":"false",validate_now()?"true":"false",total_failures,FRAGMENT_SETUP_BLOCKS,FRAGMENT_BLOCK_BYTES,
    FRAGMENT_PROBE_BYTES,fragment_probe_alignment,fragment_probe_attempted?"true":"false",fragment_memoman_free,
    fragment_memoman_largest,probe_is_fragmentation_limited?"true":"false",
    fragment_recovery_attempted?"true":"false");
  for (size_t b=0;b<BACKEND_COUNT;b++)
    printf("%s{\"name\":\"%s\",\"allocator_integrity_ok\":%s,\"requested_service_complete\":%s,\"structural_check\":\"%s\",\"structural_checks_run\":%zu,\"live_requested_bytes\":%zu,\"allocation_failures\":%zu,\"align_misses\":%zu,\"contract_violations\":%zu,\"edge_cases_served\":%zu,\"edge_cases_unsupported\":%zu,\"edge_contract_violations\":%zu,\"oom_preserved_live_payload\":%s,\"recovery_allocation_ok\":%s,\"data_errors\":%zu,\"fragment_setup_failures\":%zu,\"fragment_probe_failed\":%s,\"fragment_probe_expected_oom\":%s,\"fragment_probe_classified\":%s,\"fragment_probe_outcome_as_expected\":%s,\"fragment_probe_oom\":%s,\"fragment_probe_alignment_miss\":%s,\"fragment_recovery_oom\":%s,\"fragment_recovery_alignment_miss\":%s,\"fragment_recovery_ok\":%s}",
      b?",":"",backend_names[b],backend_integrity_failed[b]||backend_state[b].data_errors?"false":"true",
      backend_service_complete(b)?"true":"false",structural_check_status(b),backend_check_count[b],backend_state[b].live_requested,backend_state[b].failures,
      backend_state[b].align_unmet,backend_state[b].contract_violations,edge_served[b],edge_unsupported[b],edge_contract_violations[b],edge_oom_preserved[b]?"true":"false",edge_recovery_ok[b]?"true":"false",
      backend_state[b].data_errors,fragment_setup_failures[b],
      fragment_probe_attempted&&fragment_probe_failed[b]?"true":"false",
      b==0?(fragment_probe_attempted?(probe_is_fragmentation_limited?"true":"false"):"null"):"null",
      b==0?(fragment_probe_attempted&&probe_is_fragmentation_limited?(fragment_probe_oom[b]&&!fragment_probe_alignment_miss[b]?"true":"false"):"null"):"null",
      b==0?(fragment_probe_attempted&&probe_is_fragmentation_limited?(fragment_probe_oom[b]&&!fragment_probe_alignment_miss[b]?"true":"false"):"null"):"null",
      fragment_probe_attempted&&fragment_probe_oom[b]?"true":"false",
      fragment_probe_attempted&&fragment_probe_alignment_miss[b]?"true":"false",
      fragment_recovery_attempted&&fragment_recovery_oom[b]?"true":"false",
      fragment_recovery_attempted&&fragment_recovery_alignment_miss[b]?"true":"false",
      fragment_recovery_attempted&&fragment_recovery_ok[b]?"true":"false");
  printf("]}}\n");
  return allocator_correct&&workload_complete&&scenario_expectations_met?0:1;
}

int main(int argc,char **argv) {
  unsigned initial_seed=0x4d454d4fu;
  int self_test=0;
  for (int i=1;i<argc;i++) {
    if (!strcmp(argv[i],"--profile") && i+1<argc) { int p=atoi(argv[++i]); if (p>=0 && p<4) profile=p; }
    else if (!strcmp(argv[i],"--seed") && i+1<argc) initial_seed=(unsigned)strtoul(argv[++i],NULL,0);
    else if (!strcmp(argv[i],"--steps") && i+1<argc) step_limit=(size_t)strtoull(argv[++i],NULL,0);
    else if (!strcmp(argv[i],"--self-test")) self_test=1;
    else if (!strcmp(argv[i],"--help")) {
      printf("Usage: memoman_lab [--profile 0|1|2|3] [--seed N] [--steps N] [--self-test]\n");
      return 0;
    }
  }
  if (self_test) return run_headless(initial_seed);
  SetConfigFlags(FLAG_MSAA_4X_HINT|FLAG_VSYNC_HINT|FLAG_WINDOW_HIGHDPI);
  InitWindow(SCREEN_W,SCREEN_H,"Memoman Memory Lab");
  SetTargetFPS(60);
  if (!init_text_renderer()) {
    TraceLog(LOG_FATAL,"Failed to initialize Pango/Cairo text renderer");
    CloseWindow();
    return 1;
  }
  reset_lab(initial_seed);
  while (!WindowShouldClose()) {
    if (IsKeyPressed(KEY_ONE)) { profile=0; reset_lab(run_seed); paused=0; }
    if (IsKeyPressed(KEY_TWO)) { profile=1; reset_lab(run_seed); paused=0; }
    if (IsKeyPressed(KEY_THREE)) { profile=2; reset_lab(run_seed); paused=0; }
    if (IsKeyPressed(KEY_FOUR)) { profile=3; reset_lab(run_seed); paused=0; }
    if (IsKeyPressed(KEY_SPACE)) paused=!paused;
    if (IsKeyPressed(KEY_V)) validate_each=!validate_each;
    if (IsKeyPressed(KEY_E)) export_ok=save_run();
    if (IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD)) { if (slow<8) ++slow; }
    if (IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_KP_SUBTRACT)) { if (slow>1) --slow; }
    if (IsKeyPressed(KEY_R)) { unsigned next=run_seed+0x9e3779b9u; reset_lab(next); paused=0; }
    if (IsKeyPressed(KEY_N) && !invariant_failed && !harness_limit && !scenario_complete && (!step_limit || operations<step_limit)) { paused=1; step_workload(); paused=1; }
    if (!paused && !invariant_failed && !harness_limit && !scenario_complete) for (int i=0;i<slow*2 && !paused && !invariant_failed && !harness_limit && !scenario_complete;i++) {
      if (step_limit && operations>=step_limit) { paused=1; break; }
      step_workload();
    }
    refresh_map();

    BeginDrawing(); ClearBackground(bg); begin_text_frame(); draw_header();
    draw_memory_map(); draw_size_bubbles(); draw_controls(); draw_backend_comparison();
    textf(GetScreenWidth()-86,GetScreenHeight()-22,12,muted,"%d FPS",GetFPS());
    present_text_frame();
    EndDrawing();
  }
  close_text_renderer();
  CloseWindow();
  return 0;
}
