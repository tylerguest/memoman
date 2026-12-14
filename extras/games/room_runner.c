/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "raylib.h"
#include "memoman.h"
#ifdef ROOM_STREAM_HEADLESS
#include "room_allocator.h"
#endif

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SCREEN_W 1280
#define SCREEN_H 800
#ifndef ROOM_STREAM_ARENA_MB
#define ROOM_STREAM_ARENA_MB 8u
#endif
#define ARENA_BYTES (ROOM_STREAM_ARENA_MB * 1024u * 1024u)
#define MAX_PLATFORMS 256u
#define MAX_OBJECTS 128u
#define MAX_EFFECTS 48u
#define ROOM_COUNT 4
#define MAX_TIMING_SAMPLES 4096u
#define MAX_GAME_TRACE_EVENTS 32768u /* 32K events bounds imported files to about 16 MiB. */
#define TRACE_REPLAY_ROUNDS 64u
#define MAX_TRACE_ALLOC_EVENTS (MAX_GAME_TRACE_EVENTS/2u)
#define MAX_TRACE_TIMING_SAMPLES 65536u
#define ROOM_TILE_COLUMNS 32u
#define ROOM_TILE_ROWS 18u

/* Raylib's window and graphics allocations deliberately stay on libc. */
void *raylib_test_malloc(size_t n) { return malloc(n); }
void *raylib_test_calloc(size_t n,size_t s) {
  if (s && n>SIZE_MAX/s) return NULL;
  return calloc(n,s);
}
void *raylib_test_realloc(void *p,size_t n) { return realloc(p,n); }
void raylib_test_free(void *p) { free(p); }
#ifdef ROOM_STREAM_HEADLESS
/* The pinned no_std rlsf bridge is built with panic=abort and has no unwinder. */
void rust_eh_personality(void) {}
#endif

typedef union { struct { size_t size, block_bytes, trace_id, alignment; } h; max_align_t alignment; } alloc_header_t;
typedef struct { Rectangle rect; } platform_t;
typedef enum { ROOM_ENEMY, ROOM_RELIC } room_object_type_t;
typedef struct {
  room_object_type_t type;
  Vector2 position;
  unsigned slot;
  unsigned char active;
} room_object_t;
typedef struct {
  int id, left, right, relic_gate;
  char image_path[192];
  char *source;
  platform_t *platforms;
  room_object_t *objects;
  uint8_t *tile_data;
  uint8_t *collision_grid;
  Image cpu_image;
  Texture2D texture;
  size_t source_bytes;
  unsigned platform_count, object_count, grid_width, grid_height;
} room_t;
typedef struct { Vector2 position; float life; unsigned char active; } effect_t;

static _Alignas(64) unsigned char allocator_arena[ARENA_BYTES];
static mm_t game_mm;
static int use_memoman;
#ifdef ROOM_STREAM_HEADLESS
static int benchmark_mode;
#endif
#ifndef ROOM_STREAM_HEADLESS
static int graphics_ready;
#endif
static char raylib_root[512]="../raylib";
static size_t live_bytes, peak_bytes, live_block_bytes, peak_block_bytes;
static uint64_t alloc_calls, free_calls, failures, requested_total, decoded_asset_total;
#ifdef ROOM_STREAM_HEADLESS
static uint64_t load_failures;
static uint64_t alloc_samples[MAX_TIMING_SAMPLES], load_samples[MAX_TIMING_SAMPLES], transition_samples[MAX_TIMING_SAMPLES];
static unsigned alloc_sample_count, load_sample_count, transition_sample_count;
typedef struct { uint32_t operation,id; size_t bytes,alignment; } game_trace_event_t;
enum { TRACE_ALLOC=1u, TRACE_FREE=2u };
static game_trace_event_t game_trace[MAX_GAME_TRACE_EVENTS];
static unsigned game_trace_count, game_trace_next_id;
static int game_trace_capture, game_trace_overflow;
static void game_trace_record(uint32_t operation,uint32_t id,size_t bytes);
#endif
static room_t current_room;
static uint64_t killed_enemies[ROOM_COUNT][2];
static int has_relic;
#ifndef ROOM_STREAM_HEADLESS
static effect_t effects[MAX_EFFECTS];
static unsigned effect_cursor;
static Vector2 player, velocity;
static int grounded;
static float attack_cooldown, dash_time, dash_cooldown, hurt_cooldown;
static unsigned health=5, rooms_entered=1;
#endif
static char status[96]="Find the relic in the next room";

#ifdef ROOM_STREAM_HEADLESS
static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec;
}
#endif
#ifdef ROOM_STREAM_HEADLESS
static void record_sample(uint64_t *samples,unsigned *count,uint64_t value) {
  if (*count<MAX_TIMING_SAMPLES) samples[(*count)++]=value;
}
static void game_trace_record(uint32_t operation,uint32_t id,size_t bytes) {
  if (game_trace_count>=MAX_GAME_TRACE_EVENTS) { game_trace_overflow=1; return; }
  game_trace[game_trace_count++]=(game_trace_event_t){operation,id,bytes,_Alignof(max_align_t)};
}
#endif

static void *game_alloc(size_t bytes) {
  if (!bytes) bytes=1;
  if (bytes>SIZE_MAX-sizeof(alloc_header_t)) { failures++; return NULL; }
  alloc_calls++;
#ifdef ROOM_STREAM_HEADLESS
  uint64_t t0=benchmark_mode?now_ns():0;
#endif
  alloc_header_t *h;
#ifdef ROOM_STREAM_HEADLESS
  h=room_allocator_alloc_aligned(sizeof(*h)+bytes,_Alignof(max_align_t));
#else
  h=use_memoman?mm_memalign(game_mm,_Alignof(max_align_t),sizeof(*h)+bytes):malloc(sizeof(*h)+bytes);
#endif
#ifdef ROOM_STREAM_HEADLESS
  if (benchmark_mode) record_sample(alloc_samples,&alloc_sample_count,now_ns()-t0);
#endif
  if (!h) { failures++; return NULL; }
  if ((uintptr_t)h%_Alignof(max_align_t)) {
#ifdef ROOM_STREAM_HEADLESS
  room_allocator_free_aligned(h,h->h.alignment);
#else
    if (use_memoman) mm_free(game_mm,h); else free(h);
#endif
    failures++;
    return NULL;
  }
  h->h.size=bytes;
  h->h.alignment=_Alignof(max_align_t);
  h->h.block_bytes=
#ifdef ROOM_STREAM_HEADLESS
    room_allocator_block_size(h);
#else
    use_memoman?mm_block_size(h)+mm_alloc_overhead():0;
#endif
#ifdef ROOM_STREAM_HEADLESS
  h->h.trace_id=game_trace_next_id++;
  if (game_trace_capture) game_trace_record(TRACE_ALLOC,(uint32_t)h->h.trace_id,bytes);
#endif
  requested_total+=(uint64_t)bytes;
  live_bytes+=bytes;
  if (live_bytes>peak_bytes) peak_bytes=live_bytes;
  live_block_bytes+=h->h.block_bytes;
  if (live_block_bytes>peak_block_bytes) peak_block_bytes=live_block_bytes;
  return h+1;
}
static void game_free(void *ptr) {
  if (!ptr) return;
  alloc_header_t *h=(alloc_header_t *)ptr-1;
#ifdef ROOM_STREAM_HEADLESS
  if (game_trace_capture) game_trace_record(TRACE_FREE,(uint32_t)h->h.trace_id,h->h.size);
#endif
  if (live_bytes>=h->h.size) live_bytes-=h->h.size;
  if (live_block_bytes>=h->h.block_bytes) live_block_bytes-=h->h.block_bytes;
  free_calls++;
#ifdef ROOM_STREAM_HEADLESS
  uint64_t t0=benchmark_mode?now_ns():0;
#endif
#ifdef ROOM_STREAM_HEADLESS
  room_allocator_free_aligned(h,h->h.alignment);
#else
  if (use_memoman) mm_free(game_mm,h); else free(h);
#endif
#ifdef ROOM_STREAM_HEADLESS
  if (benchmark_mode) record_sample(alloc_samples,&alloc_sample_count,now_ns()-t0);
#endif
}
static void destroy_room(room_t *room) {
#ifndef ROOM_STREAM_HEADLESS
  if (room->texture.id && graphics_ready) UnloadTexture(room->texture);
#endif
  if (room->cpu_image.data) game_free(room->cpu_image.data);
  game_free(room->source);
  game_free(room->platforms);
  game_free(room->objects);
  game_free(room->tile_data);
  game_free(room->collision_grid);
  memset(room,0,sizeof(*room));
}
static int load_room_image(room_t *room) {
  char path[1024];
  snprintf(path,sizeof(path),"%s/%s",raylib_root,room->image_path);
  FILE *f=fopen(path,"rb");
  if (!f) { snprintf(status,sizeof(status),"Image missing for room %d",room->id); return 0; }
  if (fseek(f,0,SEEK_END)!=0) { fclose(f); return 0; }
  long length=ftell(f);
  if (length<=0 || length>INT32_MAX || fseek(f,0,SEEK_SET)!=0) { fclose(f); return 0; }
  unsigned char *compressed=game_alloc((size_t)length);
  if (!compressed) { fclose(f); return 0; }
  if (fread(compressed,1,(size_t)length,f)!=(size_t)length) {
    fclose(f); game_free(compressed); return 0;
  }
  fclose(f);
  Image decoded=LoadImageFromMemory(".png",compressed,(int)length);
  if (!decoded.data || decoded.width<=0 || decoded.height<=0) {
    if (decoded.data) UnloadImage(decoded);
    game_free(compressed); return 0;
  }
  int decoded_bytes=GetPixelDataSize(decoded.width,decoded.height,decoded.format);
  if (decoded_bytes<=0) { UnloadImage(decoded); game_free(compressed); return 0; }
  void *owned_pixels=game_alloc((size_t)decoded_bytes);
  if (!owned_pixels) { UnloadImage(decoded); game_free(compressed); return 0; }
  memcpy(owned_pixels,decoded.data,(size_t)decoded_bytes);
  decoded_asset_total+=(uint64_t)decoded_bytes;
  room->cpu_image=decoded;
  room->cpu_image.data=owned_pixels;
  UnloadImage(decoded); /* decoder scratch stays on libc; retained pixels use selected backend */
  game_free(compressed);
#ifndef ROOM_STREAM_HEADLESS
  if (graphics_ready) room->texture=LoadTextureFromImage(room->cpu_image);
#endif
  return 1;
}
static int load_room(int id,room_t *out) {
  if (id<0||id>=ROOM_COUNT) return 0;
  char path[96];
  snprintf(path,sizeof(path),"extras/games/rooms/room_%02d.lvl",id);
  FILE *f=fopen(path,"rb");
  if (!f) { snprintf(status,sizeof(status),"Room %d file not found",id); return 0; }
  if (fseek(f,0,SEEK_END)!=0) { fclose(f); return 0; }
  long length=ftell(f);
  if (length<=0 || fseek(f,0,SEEK_SET)!=0) { fclose(f); return 0; }
  room_t next={0};
  next.source_bytes=(size_t)length;
  next.source=game_alloc(next.source_bytes+1);
  if (!next.source) { fclose(f); return 0; }
  if (fread(next.source,1,next.source_bytes,f)!=next.source_bytes) {
    fclose(f); destroy_room(&next); return 0;
  }
  fclose(f);
  next.source[next.source_bytes]='\0';

  unsigned platforms=0,objects=0;
  int got_header=0;
  char *cursor=next.source;
  while (*cursor) {
    char linebuf[256];
    char *end=strchr(cursor,'\n');
    size_t n=end?(size_t)(end-cursor):strlen(cursor);
    if (n>=sizeof(linebuf)) { destroy_room(&next); return 0; }
    memcpy(linebuf,cursor,n); linebuf[n]='\0';
    const char *line=linebuf;
    cursor=end?end+1:cursor+n;
    if (line[0]=='#' || line[0]=='\0') continue;
    if (!got_header) {
      if (sscanf(line,"room %d %d %d %d %191s %u %u",&next.id,&next.left,&next.right,
                 &next.relic_gate,next.image_path,&next.grid_width,&next.grid_height)!=7) break;
      got_header=1;
    } else if (!strncmp(line,"platform ",9)) platforms++;
    else if (!strncmp(line,"enemy ",6) || !strncmp(line,"relic ",6)) objects++;
  }
  if (!got_header || next.id!=id || platforms>MAX_PLATFORMS || objects>MAX_OBJECTS ||
      !next.grid_width || !next.grid_height || next.grid_width>256 || next.grid_height>160) {
    destroy_room(&next); return 0;
  }
  next.platform_count=platforms;
  next.object_count=objects;
  if (platforms) next.platforms=game_alloc((size_t)platforms*sizeof(*next.platforms));
  if (objects) next.objects=game_alloc((size_t)objects*sizeof(*next.objects));
  next.tile_data=game_alloc(ROOM_TILE_COLUMNS*ROOM_TILE_ROWS);
  next.collision_grid=game_alloc((size_t)next.grid_width*next.grid_height);
  if ((platforms&&!next.platforms)||(objects&&!next.objects)||!next.tile_data||!next.collision_grid) {
    destroy_room(&next); return 0;
  }

  unsigned pi=0,oi=0;
  cursor=next.source;
  while (*cursor) {
    char linebuf[256];
    char *end=strchr(cursor,'\n');
    size_t n=end?(size_t)(end-cursor):strlen(cursor);
    if (n>=sizeof(linebuf)) { destroy_room(&next); return 0; }
    memcpy(linebuf,cursor,n); linebuf[n]='\0';
    const char *line=linebuf;
    cursor=end?end+1:cursor+n;
    float x,y,a,b;
    if (sscanf(line,"platform %f %f %f %f",&x,&y,&a,&b)==4 && pi<platforms) {
      next.platforms[pi++].rect=(Rectangle){x,y,a,b};
    } else if (sscanf(line,"enemy %f %f",&x,&y)==2 && oi<objects) {
      next.objects[oi]=(room_object_t){ROOM_ENEMY,{x,y},oi,1};
      if (killed_enemies[id][oi/64u]&(UINT64_C(1)<<(oi%64u))) next.objects[oi].active=0;
      oi++;
    } else if (sscanf(line,"relic %f %f",&x,&y)==2 && oi<objects) {
      next.objects[oi]=(room_object_t){ROOM_RELIC,{x,y},oi,!has_relic};
      oi++;
    }
  }
  memset(next.collision_grid,0,(size_t)next.grid_width*next.grid_height);
  for (unsigned y=0;y<ROOM_TILE_ROWS;y++) for (unsigned x=0;x<ROOM_TILE_COLUMNS;x++)
    next.tile_data[(size_t)y*ROOM_TILE_COLUMNS+x]=(uint8_t)((x*7u+y*13u+(unsigned)id*5u)%4u);
  float gcw=(float)SCREEN_W/(float)next.grid_width;
  float gch=(float)(SCREEN_H-70)/(float)next.grid_height;
  for (unsigned i=0;i<next.platform_count;i++) {
    Rectangle p=next.platforms[i].rect;
    int x0=(int)floorf(p.x/gcw),x1=(int)floorf((p.x+p.width)/gcw);
    int y0=(int)floorf((p.y-70.0f)/gch),y1=(int)floorf((p.y+p.height-70.0f)/gch);
    if (x0<0) x0=0;
    if (y0<0) y0=0;
    if (x1>=(int)next.grid_width) x1=(int)next.grid_width-1;
    if (y1>=(int)next.grid_height) y1=(int)next.grid_height-1;
    for (int y=y0;y<=y1;y++) for (int x=x0;x<=x1;x++)
      next.collision_grid[(size_t)y*next.grid_width+(unsigned)x]=1;
  }
  if (!load_room_image(&next)) { destroy_room(&next); return 0; }
  *out=next;
  return 1;
}

#ifndef ROOM_STREAM_HEADLESS
static int rects_overlap(Rectangle a,Rectangle b) {
  return a.x < b.x+b.width && a.x+a.width > b.x &&
         a.y < b.y+b.height && a.y+a.height > b.y;
}
static int collides_platform(Rectangle body) {
  if (current_room.collision_grid && current_room.grid_width && current_room.grid_height) {
    float cell_w=(float)SCREEN_W/(float)current_room.grid_width;
    float cell_h=(float)(SCREEN_H-70)/(float)current_room.grid_height;
    int x0=(int)floorf(body.x/cell_w),x1=(int)floorf((body.x+body.width)/cell_w);
    int y0=(int)floorf((body.y-70.0f)/cell_h),y1=(int)floorf((body.y+body.height-70.0f)/cell_h);
    int hit=0;
    if (x0<0) x0=0;
    if (y0<0) y0=0;
    if (x1>=(int)current_room.grid_width)x1=(int)current_room.grid_width-1;
    if (y1>=(int)current_room.grid_height)y1=(int)current_room.grid_height-1;
    for (int y=y0;y<=y1&&!hit;y++) for (int x=x0;x<=x1;x++)
      if (current_room.collision_grid[(size_t)y*current_room.grid_width+(unsigned)x]) { hit=1; break; }
    if (!hit) return 0;
  }
  for (unsigned i=0;i<current_room.platform_count;i++)
    if (rects_overlap(body,current_room.platforms[i].rect)) return 1;
  return 0;
}
static void add_effect(Vector2 p) {
  effects[effect_cursor]=(effect_t){p,0.28f,1};
  effect_cursor=(effect_cursor+1u)%MAX_EFFECTS;
}
static void transition(int next_id,int entering_from_right) {
  room_t incoming;
  if (!load_room(next_id,&incoming)) {
    snprintf(status,sizeof(status),"Room %d could not be loaded",next_id);
    player.x=entering_from_right?SCREEN_W-19.0f:19.0f;
    return;
  }
  /* Keep the current room resident until every incoming allocation succeeds. */
  destroy_room(&current_room);
  current_room=incoming;
  player.x=entering_from_right?SCREEN_W-52.0f:52.0f;
  player.y=SCREEN_H-74.0f;
  velocity=(Vector2){0,0}; grounded=0; rooms_entered++;
  snprintf(status,sizeof(status),"Room %d loaded (%zu bytes)",current_room.id,current_room.source_bytes);
}

static void update_game(float dt) {
  if (IsKeyPressed(KEY_R)) {
    room_t first;
    if (load_room(0,&first)) {
      destroy_room(&current_room); current_room=first;
      memset(killed_enemies,0,sizeof(killed_enemies)); has_relic=0;
      health=5; rooms_entered=1; player=(Vector2){55,SCREEN_H-74}; velocity=(Vector2){0,0};
      snprintf(status,sizeof(status),"Find the relic in the next room");
    }
  }
  float direction=(IsKeyDown(KEY_D)||IsKeyDown(KEY_RIGHT))-(IsKeyDown(KEY_A)||IsKeyDown(KEY_LEFT));
  if (IsKeyPressed(KEY_LEFT_SHIFT)&&has_relic&&dash_cooldown<=0) { dash_time=0.16f; dash_cooldown=0.9f; }
  if (dash_time>0) dash_time-=dt;
  if (dash_cooldown>0) dash_cooldown-=dt;
  if (attack_cooldown>0) attack_cooldown-=dt;
  if (hurt_cooldown>0) hurt_cooldown-=dt;
  float speed=dash_time>0?680.0f:260.0f;
  velocity.x=direction*speed;
  if (IsKeyPressed(KEY_SPACE)&&grounded) { velocity.y=-510.0f; grounded=0; }
  velocity.y+=1100.0f*dt;
  if (velocity.y>760) velocity.y=760;

  Rectangle body={player.x-12,player.y-28,24,56};
  body.x+=velocity.x*dt;
  if (collides_platform(body)) body.x=player.x-12;
  player.x=body.x+12;
  float old_bottom=player.y+28;
  body.y=player.y-28+velocity.y*dt;
  grounded=0;
  if (velocity.y>=0) {
    for (unsigned i=0;i<current_room.platform_count;i++) {
      Rectangle p=current_room.platforms[i].rect;
      if (body.x<p.x+p.width && body.x+body.width>p.x &&
          old_bottom<=p.y+8 && body.y+body.height>=p.y && body.y<p.y+p.height) {
        body.y=p.y-body.height; velocity.y=0; grounded=1; break;
      }
    }
  } else if (collides_platform(body)) { body.y=player.y-28; velocity.y=0; }
  player.y=body.y+28;

  if (IsKeyPressed(KEY_X)&&attack_cooldown<=0) {
    attack_cooldown=0.28f;
    for (unsigned i=0;i<current_room.object_count;i++) {
      room_object_t *o=&current_room.objects[i];
      if (o->active&&o->type==ROOM_ENEMY&&fabsf(o->position.y-player.y)<70&&
          fabsf(o->position.x-player.x)<74) {
        o->active=0;
        killed_enemies[current_room.id][o->slot/64u]|=UINT64_C(1)<<(o->slot%64u);
        add_effect(o->position);
      }
    }
  }
  for (unsigned i=0;i<current_room.object_count;i++) {
    room_object_t *o=&current_room.objects[i];
    if (!o->active) continue;
    if (o->type==ROOM_RELIC&&fabsf(o->position.x-player.x)<26&&fabsf(o->position.y-player.y)<42) {
      o->active=0; has_relic=1;
      snprintf(status,sizeof(status),"Relic found: hold SHIFT to dash; the sealed route is open");
      add_effect(o->position);
    } else if (o->type==ROOM_ENEMY&&fabsf(o->position.y-player.y)<45) {
      float dx=player.x-o->position.x;
      o->position.x+=((dx>0)?1.0f:-1.0f)*75.0f*dt;
      if (fabsf(dx)<28&&hurt_cooldown<=0) {
        health=health?health-1:0; hurt_cooldown=0.8f; velocity.x=dx>0?-220:220;
        if (!health) { health=5; player=(Vector2){55,SCREEN_H-74}; snprintf(status,sizeof(status),"Recovered at the entrance"); }
      }
    }
  }
  for (unsigned i=0;i<MAX_EFFECTS;i++) if (effects[i].active) {
    effects[i].life-=dt; if (effects[i].life<=0) effects[i].active=0;
  }
  if (player.x>SCREEN_W-18) {
    if (current_room.relic_gate&&!has_relic) { player.x=SCREEN_W-19; snprintf(status,sizeof(status),"Sealed: find the relic first"); }
    else if (current_room.right>=0) transition(current_room.right,0);
    else player.x=SCREEN_W-19;
  } else if (player.x<18) {
    if (current_room.left>=0) transition(current_room.left,1);
    else player.x=19;
  }
}

static void draw_game(void) {
  BeginDrawing();
  ClearBackground((Color){12,17,27,255});
  DrawRectangle(0,70,SCREEN_W,SCREEN_H-70,(Color){21,31,42,255});
  for (unsigned y=0;y<ROOM_TILE_ROWS;y++) for (unsigned x=0;x<ROOM_TILE_COLUMNS;x++) {
    unsigned char v=(unsigned char)(18u+current_room.tile_data[(size_t)y*ROOM_TILE_COLUMNS+x]*2u);
    DrawRectangle((int)(x*40u),(int)(70u+y*40u),40,40,
      (Color){v,(unsigned char)(v+5u),(unsigned char)(v+12u),255});
  }
  if (current_room.texture.id) {
    DrawTexturePro(current_room.texture,
      (Rectangle){0,0,(float)current_room.texture.width,(float)current_room.texture.height},
      (Rectangle){0,70,SCREEN_W,SCREEN_H-70},(Vector2){0,0},0,
      (Color){255,255,255,48});
  }
  DrawRectangle(0,0,SCREEN_W,70,(Color){19,27,40,255});
  DrawText("ROOM RUNNER  /  MEMOMAN STREAMING DEMO",22,10,23,RAYWHITE);
  DrawText("A/D move   SPACE jump   X attack   SHIFT dash (relic)   R restart",22,42,15,LIGHTGRAY);
  for (unsigned i=0;i<current_room.platform_count;i++) {
    Rectangle p=current_room.platforms[i].rect;
    DrawRectangleRec(p,(Color){70,91,103,255});
    DrawRectangle((int)p.x,(int)p.y,(int)p.width,4,(Color){135,170,177,255});
  }
  if (current_room.left>=0) DrawRectangle(0,SCREEN_H-140,18,70,(Color){92,153,180,255});
  if (current_room.right>=0) {
    Color gate=(current_room.relic_gate&&!has_relic)?(Color){224,93,74,255}:(Color){92,153,180,255};
    DrawRectangle(SCREEN_W-18,SCREEN_H-140,18,70,gate);
  }
  for (unsigned i=0;i<current_room.object_count;i++) {
    room_object_t *o=&current_room.objects[i];
    if (!o->active) continue;
    if (o->type==ROOM_ENEMY) {
      DrawRectangle((int)o->position.x-14,(int)o->position.y-24,28,42,(Color){205,75,82,255});
      DrawCircle((int)o->position.x-5,(int)o->position.y-12,3,RAYWHITE);
      DrawCircle((int)o->position.x+5,(int)o->position.y-12,3,RAYWHITE);
    } else {
      DrawPoly(o->position,4,16,45,(Color){112,231,201,255});
      DrawCircleV(o->position,6,(Color){225,255,236,255});
    }
  }
  for (unsigned i=0;i<MAX_EFFECTS;i++) if (effects[i].active)
    DrawCircleLines((int)effects[i].position.x,(int)effects[i].position.y,
      10.0f+(0.28f-effects[i].life)*42.0f,(Color){255,204,112,220});
  Color player_color=hurt_cooldown>0?(Color){255,157,139,255}:(Color){92,185,255,255};
  DrawRectangle((int)player.x-12,(int)player.y-28,24,56,player_color);
  DrawRectangle((int)player.x-8,(int)player.y-20,5,5,RAYWHITE);
  DrawText(TextFormat("ROOM %d   HEALTH %u   %s",current_room.id,health,has_relic?"RELIC: DASH READY":"NO RELIC"),
    SCREEN_W-430,14,18,RAYWHITE);
  DrawText(TextFormat("Room data %zu B   live %zu B   peak %zu B   rooms entered %u",
    current_room.source_bytes,live_bytes,peak_bytes,rooms_entered),22,SCREEN_H-38,16,(Color){152,212,192,255});
  DrawText(status,22,SCREEN_H-63,15,LIGHTGRAY);
  EndDrawing();
}
#endif

#ifdef ROOM_STREAM_HEADLESS
typedef struct {
  uint64_t fingerprint,alloc_calls,free_calls,failures,load_failures,requested_total;
  uint64_t peak_requested,peak_used_blocks,decoded_asset_total;
  uint64_t load_p50,load_p95,load_p99,transition_p50,transition_p95,transition_p99;
  uint64_t allocator_p50,allocator_p95,allocator_p99;
  uint64_t allocator_sample_count;
  uint64_t control_bytes,free_bytes,capacity_bytes,oom_count,peak_request_size;
  unsigned transitions,room_visits,revisits,blocked_gates,validation_available,validation_ok,route_completed;
  size_t final_live;
} benchmark_result_t;
typedef struct {
  const char *name;
  const int *route;
  unsigned route_steps,expected_transitions;
} route_scenario_t;
static const int campaign_route[]={1,2,-3,1,2,3,2,1,0,1,2,3,2,1,0};
static const int backtrack_route[]={1,2,-3,1,0,1,0,1,2,3,2,3,2,3,2,1,2,3,2,1,0};
static const int large_asset_route[]={1,2,-3,1,2,3,2,3,2,3,2,3,2,1,0};
static const route_scenario_t route_scenarios[]={
  {"campaign",campaign_route,sizeof(campaign_route)/sizeof(campaign_route[0]),14},
  {"backtrack",backtrack_route,sizeof(backtrack_route)/sizeof(backtrack_route[0]),20},
  {"large_asset_churn",large_asset_route,sizeof(large_asset_route)/sizeof(large_asset_route[0]),14}
};

static int compare_u64(const void *a,const void *b) {
  uint64_t x=*(const uint64_t *)a,y=*(const uint64_t *)b;
  return (x>y)-(x<y);
}
static uint64_t sample_percentile(uint64_t *values,unsigned count,unsigned pct) {
  if (!count) return 0;
  qsort(values,count,sizeof(*values),compare_u64);
  unsigned index=(count*pct+99u)/100u;
  if (!index) index=1;
  return values[index-1u];
}
static uint64_t trace_percentile(uint64_t *values,unsigned count,unsigned percentile,unsigned scale) {
  if (!count) return 0;
  qsort(values,count,sizeof(*values),compare_u64);
  unsigned index=(count*percentile+scale-1u)/scale;
  if (!index) index=1;
  if (index>count) index=count;
  return values[index-1u];
}
static uint64_t measure_timer_pair_overhead(void) {
  uint64_t samples[256];
  for (unsigned i=0;i<256;i++) { uint64_t start=now_ns(); samples[i]=now_ns()-start; }
  return trace_percentile(samples,256,50,100);
}
static uint64_t timer_resolution_ns(void) {
  struct timespec resolution={0,0};
  if (clock_getres(CLOCK_MONOTONIC,&resolution)!=0) return 0;
  return (uint64_t)resolution.tv_sec*1000000000ull+(uint64_t)resolution.tv_nsec;
}
static uint64_t hash_data(uint64_t hash,const void *data,size_t n) {
  const unsigned char *p=(const unsigned char *)data;
  for (size_t i=0;i<n;i++) hash=(hash^p[i])*1099511628211ull;
  return hash;
}
static uint64_t hash_trace_u64_le(uint64_t hash,uint64_t value) {
  for (unsigned i=0;i<8;i++) {
    unsigned char byte=(unsigned char)(value&0xffu);
    hash=(hash^byte)*1099511628211ull;
    value>>=8;
  }
  return hash;
}
static void finish_room_visit(room_t *room,unsigned visits[ROOM_COUNT],uint64_t *hash,int *ok) {
  if (room->id<0||room->id>=ROOM_COUNT) { *ok=0; return; }
  visits[room->id]++;
  *hash=hash_data(*hash,&room->id,sizeof(room->id));
  *hash=hash_data(*hash,&room->source_bytes,sizeof(room->source_bytes));
  *hash=hash_data(*hash,room->source,room->source_bytes);
  *hash=hash_data(*hash,room->platforms,(size_t)room->platform_count*sizeof(*room->platforms));
  *hash=hash_data(*hash,room->tile_data,ROOM_TILE_COLUMNS*ROOM_TILE_ROWS);
  *hash=hash_data(*hash,room->collision_grid,(size_t)room->grid_width*room->grid_height);
  *hash=hash_data(*hash,room->cpu_image.data,(size_t)GetPixelDataSize(room->cpu_image.width,
    room->cpu_image.height,room->cpu_image.format));
  for (unsigned i=0;i<room->object_count;i++) {
    room_object_t *o=&room->objects[i];
    if (o->type==ROOM_ENEMY) {
      int should_be_active=(killed_enemies[room->id][o->slot/64u]&
                            (UINT64_C(1)<<(o->slot%64u)))==0;
      if ((int)o->active!=should_be_active) *ok=0;
      if (o->active && !(killed_enemies[room->id][o->slot/64u]&
                         (UINT64_C(1)<<(o->slot%64u)))) {
        o->active=0;
        killed_enemies[room->id][o->slot/64u]|=UINT64_C(1)<<(o->slot%64u);
        break; /* one deterministic kill on each room's first visit */
      }
    }
  }
  *hash=hash_data(*hash,&has_relic,sizeof(has_relic));
  *hash=hash_data(*hash,killed_enemies,sizeof(killed_enemies));
}
#endif
#ifdef ROOM_STREAM_HEADLESS
static void reset_backend(room_allocator_t backend) {
  use_memoman=backend==ROOM_ALLOC_MEMOMAN;
  live_bytes=peak_bytes=live_block_bytes=peak_block_bytes=0;
  alloc_calls=free_calls=failures=load_failures=requested_total=decoded_asset_total=0;
  alloc_sample_count=load_sample_count=transition_sample_count=0;
  memset(killed_enemies,0,sizeof(killed_enemies));
#ifndef ROOM_STREAM_HEADLESS
  memset(effects,0,sizeof(effects));
#endif
  has_relic=0; current_room=(room_t){0};
  game_mm=NULL;
  game_trace_next_id=0;
  memset(allocator_arena,0,sizeof(allocator_arena));
  room_allocator_init(backend,allocator_arena,sizeof(allocator_arena));
}
static int run_backend_benchmark(room_allocator_t backend,const route_scenario_t *scenario,benchmark_result_t *out) {
  reset_backend(backend);
  out->validation_available=room_allocator_validation_available();
  if (out->validation_available&&!room_allocator_validate()) return 0;
  benchmark_mode=1;
  unsigned visits[ROOM_COUNT]={0};
  uint64_t hash=1469598103934665603ull;
  int ok=1;

  uint64_t start=now_ns();
  if (!load_room(0,&current_room)) { load_failures++; ok=0; }
  record_sample(load_samples,&load_sample_count,now_ns()-start);
  if (ok) finish_room_visit(&current_room,visits,&hash,&ok);
  if (out->validation_available&&!room_allocator_validate()) ok=0;

  for (unsigned step=0;ok&&step<scenario->route_steps;step++) {
    int target=scenario->route[step];
    if (target==-3) {
      if (current_room.id!=2||!current_room.relic_gate||has_relic) ok=0;
      else { out->blocked_gates++; hash=hash_data(hash,&target,sizeof(target)); }
      continue;
    }
    if (target<0||target>=ROOM_COUNT||
        (target!=current_room.left&&target!=current_room.right)) { ok=0; break; }
    if (target==current_room.right&&current_room.relic_gate&&!has_relic) { ok=0; break; }
    room_t incoming;
    start=now_ns();
    int loaded=load_room(target,&incoming);
    uint64_t load_ns=now_ns()-start;
    record_sample(load_samples,&load_sample_count,load_ns);
    if (!loaded) { load_failures++; ok=0; break; }
    if (out->validation_available&&!room_allocator_validate()) ok=0;
    if (target==1&&visits[1]>=1&&!has_relic) {
      for (unsigned i=0;i<incoming.object_count;i++)
        if (incoming.objects[i].type==ROOM_RELIC) {
          incoming.objects[i].active=0;
          has_relic=1;
          break;
        }
    }
    finish_room_visit(&incoming,visits,&hash,&ok);
    room_t previous=current_room;
    current_room=incoming;
    uint64_t unload_start=now_ns();
    destroy_room(&previous);
    record_sample(transition_samples,&transition_sample_count,load_ns+now_ns()-unload_start);
    out->transitions++;
    if (out->validation_available&&!room_allocator_validate()) ok=0;
  }
  for (unsigned i=0;i<ROOM_COUNT;i++) {
    out->room_visits+=visits[i];
    if (visits[i]>1) out->revisits+=visits[i]-1;
  }
  out->route_completed=ok&&out->transitions==scenario->expected_transitions;
  out->fingerprint=hash;
  out->alloc_calls=alloc_calls;
  out->failures=failures; out->load_failures=load_failures;
  out->requested_total=requested_total; out->peak_requested=peak_bytes;
  out->peak_used_blocks=peak_block_bytes; out->decoded_asset_total=decoded_asset_total;
  destroy_room(&current_room);
  out->free_calls=free_calls;
  out->final_live=live_bytes;
  out->validation_ok=out->validation_available?room_allocator_validate():0;
  if (backend!=ROOM_ALLOC_LIBC) {
    out->control_bytes=room_allocator_control_bytes();
    out->capacity_bytes=room_allocator_capacity_bytes();
    out->free_bytes=room_allocator_free_bytes();
    if (room_allocator_peak_used_bytes()) out->peak_used_blocks=room_allocator_peak_used_bytes();
    out->oom_count=room_allocator_oom_count();
    out->peak_request_size=room_allocator_peak_request_size();
  }
  out->load_p50=sample_percentile(load_samples,load_sample_count,50);
  out->load_p95=sample_percentile(load_samples,load_sample_count,95);
  out->load_p99=sample_percentile(load_samples,load_sample_count,99);
  out->transition_p50=sample_percentile(transition_samples,transition_sample_count,50);
  out->transition_p95=sample_percentile(transition_samples,transition_sample_count,95);
  out->transition_p99=sample_percentile(transition_samples,transition_sample_count,99);
  out->allocator_p50=sample_percentile(alloc_samples,alloc_sample_count,50);
  out->allocator_sample_count=alloc_sample_count;
  out->allocator_p95=sample_percentile(alloc_samples,alloc_sample_count,95);
  out->allocator_p99=sample_percentile(alloc_samples,alloc_sample_count,99);
  benchmark_mode=0;
  room_allocator_destroy(); game_mm=NULL;
  return ok&&out->failures==0&&out->load_failures==0&&out->final_live==0&&
    (!out->validation_available||out->validation_ok);
}
static void print_backend_result(const benchmark_result_t *r,room_allocator_t backend) {
  const char *validation=r->validation_available?(r->validation_ok?"true":"false"):"null";
  printf("{\"allocator_version\":\"%s\",\"alloc_calls\":%llu,\"free_calls\":%llu,\"failures\":%llu,\"load_failures\":%llu,"
    "\"requested_total_bytes\":%llu,\"peak_live_requested_bytes\":%llu,"
    "\"peak_used_block_bytes\":",
    room_allocator_version(backend),(unsigned long long)r->alloc_calls,(unsigned long long)r->free_calls,
    (unsigned long long)r->failures,(unsigned long long)r->load_failures,
    (unsigned long long)r->requested_total,
    (unsigned long long)r->peak_requested);
  if (backend!=ROOM_ALLOC_LIBC&&backend!=ROOM_ALLOC_RLSF) printf("%llu",(unsigned long long)r->peak_used_blocks); else printf("null");
  printf(",\"final_live_bytes\":%zu,\"control_bytes\":",r->final_live);
  if (backend!=ROOM_ALLOC_LIBC) printf("%llu",(unsigned long long)r->control_bytes); else printf("null");
  printf(",\"usable_capacity_bytes\":");
  if (backend!=ROOM_ALLOC_LIBC&&backend!=ROOM_ALLOC_RLSF) printf("%llu",(unsigned long long)r->capacity_bytes); else printf("null");
  printf(",\"final_free_bytes\":");
  if (backend!=ROOM_ALLOC_LIBC&&backend!=ROOM_ALLOC_RLSF&&backend!=ROOM_ALLOC_O1HEAP) printf("%llu",(unsigned long long)r->free_bytes); else printf("null");
  printf(",\"oom_count\":%llu,\"peak_request_size_bytes\":%llu,\"route_completed\":%s,\"decoded_asset_total_bytes\":%llu,\"fingerprint\":\"%016llx\",\"validation_ok\":%s,"
    "\"load_time_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu},"
    "\"transition_time_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu},"
    "\"allocator_call_sample_count\":%llu,\"allocator_call_p999_supported\":false,"
    "\"allocator_call_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu}}",
    (unsigned long long)r->oom_count,(unsigned long long)r->peak_request_size,r->route_completed?"true":"false",
    (unsigned long long)r->decoded_asset_total,(unsigned long long)r->fingerprint,
    validation,
    (unsigned long long)r->load_p50,(unsigned long long)r->load_p95,(unsigned long long)r->load_p99,
    (unsigned long long)r->transition_p50,(unsigned long long)r->transition_p95,(unsigned long long)r->transition_p99,
    (unsigned long long)r->allocator_sample_count,
    (unsigned long long)r->allocator_p50,(unsigned long long)r->allocator_p95,(unsigned long long)r->allocator_p99);
}
typedef struct {
  uint64_t alloc_calls,free_calls,failures,requested_total,peak_requested,peak_blocks;
  uint64_t trace_fingerprint;
  uint64_t alloc_p50,alloc_p95,alloc_p99,alloc_p999,alloc_max;
  uint64_t free_p50,free_p95,free_p99,free_p999,free_max;
  uint64_t control_bytes,capacity_bytes,free_bytes,oom_count;
  size_t final_live;
  size_t failure_bytes,failure_alignment,failure_live,failure_free_bytes;
  uint32_t failure_id,failure_operation;
  unsigned failure_present,failure_round,failure_free_bytes_available;
  size_t failure_event;
  const char *failure_class;
  unsigned route_completed,validation_available,validation_ok,alloc_sample_count,free_sample_count;
  unsigned alloc_sample_stride,free_sample_stride;
} trace_replay_result_t;
static void trace_record_failure(trace_replay_result_t *out,unsigned round,size_t event_index,
    const game_trace_event_t *event,const char *failure_class,size_t live) {
  if (out->failure_present) return;
  out->failure_present=1;
  out->failure_round=round;
  out->failure_event=event_index;
  out->failure_id=event?event->id:0;
  out->failure_operation=event?event->operation:0;
  out->failure_bytes=event?event->bytes:0;
  out->failure_alignment=event?event->alignment:0;
  out->failure_class=failure_class;
  out->failure_live=live;
  if (out->failure_free_bytes_available) out->failure_free_bytes=room_allocator_free_bytes();
}
static int run_trace_replay_backend(room_allocator_t backend,trace_replay_result_t *out) {
  enum { MAX_TRACE_ALLOCS=MAX_GAME_TRACE_EVENTS };
  void **pointers=(void**)calloc(MAX_TRACE_ALLOCS,sizeof(*pointers));
  size_t *sizes=(size_t*)calloc(MAX_TRACE_ALLOCS,sizeof(*sizes));
  size_t *blocks=(size_t*)calloc(MAX_TRACE_ALLOCS,sizeof(*blocks));
  static uint64_t alloc_times[MAX_TRACE_TIMING_SAMPLES];
  static uint64_t free_times[MAX_TRACE_TIMING_SAMPLES];
  if(!pointers||!sizes||!blocks) {
    free(pointers); free(sizes); free(blocks);
    trace_record_failure(out,0,SIZE_MAX,NULL,"replay_bookkeeping_oom",0);
    fprintf(stderr,"out of memory allocating replay bookkeeping for %u IDs\n",MAX_TRACE_ALLOCS);
    return 0;
  }
  unsigned alloc_samples_count=0,free_samples_count=0;
  unsigned expected_allocs=0,expected_frees=0;
  int all_rounds_ok=1;
  for (unsigned i=0;i<game_trace_count;i++) {
    if (game_trace[i].operation==TRACE_ALLOC) expected_allocs++;
    else if (game_trace[i].operation==TRACE_FREE) expected_frees++;
    else {
      trace_record_failure(out,0,i,&game_trace[i],"unknown_operation",0);
      all_rounds_ok=0;
    }
  }
  if (!expected_allocs) {
    trace_record_failure(out,0,SIZE_MAX,NULL,"empty_trace",0);
    all_rounds_ok=0;
  } else if (expected_allocs!=expected_frees) {
    const size_t last=game_trace_count?game_trace_count-1u:SIZE_MAX;
    trace_record_failure(out,0,last,last!=SIZE_MAX?&game_trace[last]:NULL,"unbalanced_trace_counts",0);
    all_rounds_ok=0;
  }
  if (game_trace_overflow) {
    trace_record_failure(out,0,SIZE_MAX,NULL,"trace_overflow",0);
    all_rounds_ok=0;
  }
  if (!all_rounds_ok) { free(pointers); free(sizes); free(blocks); return 0; }
  const unsigned total_alloc_samples=expected_allocs*TRACE_REPLAY_ROUNDS;
  const unsigned total_free_samples=expected_frees*TRACE_REPLAY_ROUNDS;
  out->alloc_sample_stride=(total_alloc_samples+MAX_TRACE_TIMING_SAMPLES-1u)/MAX_TRACE_TIMING_SAMPLES;
  out->free_sample_stride=(total_free_samples+MAX_TRACE_TIMING_SAMPLES-1u)/MAX_TRACE_TIMING_SAMPLES;
  if(!out->alloc_sample_stride) out->alloc_sample_stride=1;
  if(!out->free_sample_stride) out->free_sample_stride=1;
  unsigned alloc_timing_index=0,free_timing_index=0;
  room_allocator_init(backend,allocator_arena,sizeof(allocator_arena));
  out->validation_available=room_allocator_validation_available();
  out->failure_free_bytes_available=backend==ROOM_ALLOC_MEMOMAN||backend==ROOM_ALLOC_TLSF;
  room_allocator_destroy();
  for (unsigned round=0;round<TRACE_REPLAY_ROUNDS;round++) {
    memset(allocator_arena,0,sizeof(allocator_arena));
    memset(pointers,0,MAX_TRACE_ALLOCS*sizeof(*pointers));
    memset(sizes,0,MAX_TRACE_ALLOCS*sizeof(*sizes)); memset(blocks,0,MAX_TRACE_ALLOCS*sizeof(*blocks));
    room_allocator_init(backend,allocator_arena,sizeof(allocator_arena));
    out->failure_free_bytes_available=backend==ROOM_ALLOC_MEMOMAN||backend==ROOM_ALLOC_TLSF;
    if (out->validation_available&&!room_allocator_validate()) {
      trace_record_failure(out,round,SIZE_MAX,NULL,"invariant_failed",0);
      all_rounds_ok=0; room_allocator_destroy(); break;
    }
    if (!round) {
      out->control_bytes=room_allocator_control_bytes();
      out->capacity_bytes=room_allocator_capacity_bytes();
    }
    size_t live=0,live_blocks=0;
    int round_ok=1;
    for (unsigned i=0;i<game_trace_count;i++) {
      const game_trace_event_t *event=&game_trace[i];
      if (event->id>=MAX_TRACE_ALLOCS) {
        trace_record_failure(out,round,i,event,"bad_id",live); round_ok=0; break;
      }
      if (event->operation==TRACE_ALLOC) {
        if (pointers[event->id]) {
          trace_record_failure(out,round,i,event,"allocation_lifecycle",live); round_ok=0; break;
        }
        if (event->bytes>SIZE_MAX-sizeof(alloc_header_t)) {
          trace_record_failure(out,round,i,event,"size_overflow",live); round_ok=0; break;
        }
        uint64_t t0=now_ns();
        void *ptr=room_allocator_alloc_aligned(sizeof(alloc_header_t)+event->bytes,event->alignment);
        uint64_t elapsed=now_ns()-t0;
        if (alloc_timing_index%out->alloc_sample_stride==0&&alloc_samples_count<MAX_TRACE_TIMING_SAMPLES)
          alloc_times[alloc_samples_count++]=elapsed;
        alloc_timing_index++;
        out->alloc_calls++;
        if (!ptr || (uintptr_t)ptr%event->alignment) {
          if (ptr) room_allocator_free_aligned(ptr,event->alignment);
          out->failures++;
          trace_record_failure(out,round,i,event,ptr?"misaligned_result":"allocation_failed",live);
          round_ok=0; break;
        }
        pointers[event->id]=ptr; sizes[event->id]=event->bytes;
        blocks[event->id]=room_allocator_block_size(ptr);
        live+=event->bytes; live_blocks+=blocks[event->id];
        out->requested_total+=event->bytes;
        if (live>out->peak_requested) out->peak_requested=live;
        if (live_blocks>out->peak_blocks) out->peak_blocks=live_blocks;
        size_t backend_peak=room_allocator_peak_used_bytes();
        if (backend_peak>out->peak_blocks) out->peak_blocks=backend_peak;
      } else if (event->operation==TRACE_FREE) {
        if (!pointers[event->id]) {
          trace_record_failure(out,round,i,event,"allocation_lifecycle",live); round_ok=0; break;
        }
        uint64_t t0=now_ns();
        room_allocator_free_aligned(pointers[event->id],event->alignment);
        uint64_t elapsed=now_ns()-t0;
        if (free_timing_index%out->free_sample_stride==0&&free_samples_count<MAX_TRACE_TIMING_SAMPLES)
          free_times[free_samples_count++]=elapsed;
        free_timing_index++;
        out->free_calls++;
        live-=sizes[event->id]; live_blocks-=blocks[event->id];
        pointers[event->id]=NULL; sizes[event->id]=blocks[event->id]=0;
      } else {
        trace_record_failure(out,round,i,event,"unknown_operation",live); round_ok=0; break;
      }
    }
    for (unsigned i=0;i<MAX_TRACE_ALLOCS;i++) if (pointers[i]) {
      room_allocator_free_aligned(pointers[i],_Alignof(max_align_t));
      pointers[i]=NULL;
      trace_record_failure(out,round,game_trace_count,NULL,"live_allocation_leak",live);
      round_ok=0;
    }
    out->final_live=live;
    out->free_bytes=room_allocator_free_bytes();
    out->oom_count+=room_allocator_oom_count();
    out->validation_ok=out->validation_available?room_allocator_validate():0;
    if (out->validation_available&&!out->validation_ok) {
      trace_record_failure(out,round,game_trace_count,NULL,"invariant_failed",live); round_ok=0;
    }
    if (live!=0) { trace_record_failure(out,round,game_trace_count,NULL,"live_bytes_nonzero",live); round_ok=0; }
    if (backend!=ROOM_ALLOC_LIBC&&backend!=ROOM_ALLOC_RLSF&&backend!=ROOM_ALLOC_O1HEAP&&out->free_bytes!=out->capacity_bytes) {
      trace_record_failure(out,round,game_trace_count,NULL,"free_capacity_mismatch",live); round_ok=0;
    }
    room_allocator_destroy();
    if (!round_ok) { all_rounds_ok=0; break; }
  }
  out->alloc_p50=trace_percentile(alloc_times,alloc_samples_count,50,100);
  out->alloc_sample_count=alloc_samples_count;
  out->alloc_p95=trace_percentile(alloc_times,alloc_samples_count,95,100);
  out->alloc_p99=trace_percentile(alloc_times,alloc_samples_count,99,100);
  out->alloc_p999=trace_percentile(alloc_times,alloc_samples_count,999,1000);
  out->alloc_max=trace_percentile(alloc_times,alloc_samples_count,100,100);
  out->free_p50=trace_percentile(free_times,free_samples_count,50,100);
  out->free_sample_count=free_samples_count;
  out->free_p95=trace_percentile(free_times,free_samples_count,95,100);
  out->free_p99=trace_percentile(free_times,free_samples_count,99,100);
  out->free_p999=trace_percentile(free_times,free_samples_count,999,1000);
  out->free_max=trace_percentile(free_times,free_samples_count,100,100);
  out->route_completed=all_rounds_ok&&out->alloc_calls==expected_allocs*TRACE_REPLAY_ROUNDS&&
    out->free_calls==expected_frees*TRACE_REPLAY_ROUNDS;
  free(pointers); free(sizes); free(blocks);
  return out->route_completed&&out->failures==0&&out->alloc_calls==out->free_calls&&
    (!out->validation_available||out->validation_ok);
}
static void print_trace_result(const trace_replay_result_t *r,room_allocator_t backend) {
  const char *validation=r->validation_available?(r->validation_ok?"true":"false"):"null";
  printf("{\"allocator_version\":\"%s\",\"alloc_calls\":%llu,\"free_calls\":%llu,\"failures\":%llu,"
    "\"requested_total_bytes\":%llu,\"peak_live_requested_bytes\":%llu,\"peak_used_block_bytes\":",
    room_allocator_version(backend),(unsigned long long)r->alloc_calls,(unsigned long long)r->free_calls,
    (unsigned long long)r->failures,(unsigned long long)r->requested_total,(unsigned long long)r->peak_requested);
  if (backend==ROOM_ALLOC_LIBC||backend==ROOM_ALLOC_RLSF) printf("null"); else printf("%llu",(unsigned long long)r->peak_blocks);
  printf(",\"control_bytes\":");
  if (backend==ROOM_ALLOC_LIBC) printf("null"); else printf("%llu",(unsigned long long)r->control_bytes);
  printf(",\"usable_capacity_bytes\":");
  if (backend==ROOM_ALLOC_LIBC||backend==ROOM_ALLOC_RLSF) printf("null"); else printf("%llu",(unsigned long long)r->capacity_bytes);
  printf(",\"final_free_bytes\":");
  if (backend==ROOM_ALLOC_LIBC||backend==ROOM_ALLOC_RLSF||backend==ROOM_ALLOC_O1HEAP) printf("null"); else printf("%llu",(unsigned long long)r->free_bytes);
  printf(",\"oom_count\":%llu,\"final_live_bytes\":%zu,\"route_completed\":%s,\"validation_ok\":%s,\"diagnostic_schema_version\":1,\"first_failure\":",
    (unsigned long long)r->oom_count,r->final_live,r->route_completed?"true":"false",validation);
  if (!r->failure_present) printf("null");
  else {
    const char *operation=r->failure_operation==TRACE_ALLOC?"alloc":r->failure_operation==TRACE_FREE?"free":"unknown";
    printf("{\"trace_fingerprint\":\"%016llx\",\"class\":\"%s\",\"round\":%u,\"event_index\":",
      (unsigned long long)r->trace_fingerprint,r->failure_class,r->failure_round);
    if (r->failure_event==SIZE_MAX) printf("null"); else printf("%zu",r->failure_event);
    printf(",\"allocation_id\":%u,\"operation\":\"%s\",\"requested_bytes\":%zu,\"alignment\":%zu,\"live_requested_bytes\":%zu,\"free_bytes\":",
      r->failure_id,operation,r->failure_bytes,r->failure_alignment,r->failure_live);
    if (r->failure_free_bytes_available) printf("%zu",r->failure_free_bytes); else printf("null");
    printf(",\"largest_free_block_bytes\":null}");
  }
  printf(",\"allocation_sample_count\":%u,\"allocation_sample_stride\":%u,\"free_sample_count\":%u,\"free_sample_stride\":%u,\"p999_supported\":%s,"
    "\"allocation_time_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu,\"p999\":%llu,\"max\":%llu},"
    "\"free_time_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu,\"p999\":%llu,\"max\":%llu}}",
    r->alloc_sample_count,r->alloc_sample_stride,r->free_sample_count,r->free_sample_stride,
    (r->alloc_sample_count>=10000&&r->free_sample_count>=10000)?"true":"false",
    (unsigned long long)r->alloc_p50,(unsigned long long)r->alloc_p95,(unsigned long long)r->alloc_p99,
    (unsigned long long)r->alloc_p999,(unsigned long long)r->alloc_max,
    (unsigned long long)r->free_p50,(unsigned long long)r->free_p95,(unsigned long long)r->free_p99,
    (unsigned long long)r->free_p999,(unsigned long long)r->free_max);
}
static int export_game_trace(const char *path,const route_scenario_t *scenario,
    unsigned alloc_events,unsigned free_events,uint64_t fingerprint,int capture_ok) {
  if (!path||!*path) return 1;
  size_t path_length=strlen(path);
  if (path_length>SIZE_MAX-5u) { fprintf(stderr,"trace export path is too long\n"); return 0; }
  char *temporary_path=(char *)malloc(path_length+5u);
  if (!temporary_path) { fprintf(stderr,"cannot allocate trace export path\n"); return 0; }
  memcpy(temporary_path,path,path_length);
  memcpy(temporary_path+path_length,".tmp",5u);
  FILE *f=fopen(temporary_path,"w");
  if (!f) {
    fprintf(stderr,"cannot open trace export '%s'\n",temporary_path);
    free(temporary_path);
    return 0;
  }
  int complete=capture_ok&&!game_trace_overflow&&alloc_events==free_events&&alloc_events>0;
  int ok=fprintf(f,"{\"record_type\":\"header\",\"schema\":\"memoman.game-allocation-trace\","
    "\"schema_version\":2,\"fingerprint_format\":\"fnv1a64-canonical-u64le-fields\","
    "\"scenario\":\"%s\",\"source\":\"raylib_room_stream.game_alloc\","
    "\"requested_size_semantics\":\"bytes requested by game_alloc; allocator header excluded\","
    "\"alignment_semantics\":\"guaranteed natural alignment of game_alloc result\","
    "\"alignment_bytes\":%zu,\"event_count\":%u,\"alloc_events\":%u,\"free_events\":%u,"
    "\"fingerprint\":\"%016llx\",\"complete\":%s,\"overflow\":%s}\n",
    scenario->name,(size_t)_Alignof(max_align_t),game_trace_count,alloc_events,free_events,
    (unsigned long long)fingerprint,complete?"true":"false",game_trace_overflow?"true":"false")>=0;
  for (unsigned i=0;ok&&i<game_trace_count;i++) {
    const game_trace_event_t *event=&game_trace[i];
    const char *operation=event->operation==TRACE_ALLOC?"alloc":event->operation==TRACE_FREE?"free":"unknown";
    ok=fprintf(f,"{\"record_type\":\"event\",\"sequence\":%u,\"operation\":\"%s\","
      "\"allocation_id\":%u,\"requested_bytes\":%zu,\"alignment_bytes\":%zu}\n",
      i,operation,event->id,event->bytes,event->alignment)>=0;
  }
  if (fclose(f)!=0) ok=0;
  if (ok&&rename(temporary_path,path)!=0) ok=0;
  if (!ok) {
    fprintf(stderr,"failed while writing trace export '%s'\n",path);
    remove(temporary_path);
  }
  free(temporary_path);
  return ok;
}
/* The importer intentionally accepts the canonical JSONL emitted above.  This
   keeps the interchange format strict and dependency-free in the C runner. */
static int load_game_trace(const char *path,char scenario[64],uint64_t *fingerprint) {
  game_trace_count=0; game_trace_overflow=0;
  FILE *f=fopen(path,"r");
  if(!f) { fprintf(stderr,"cannot open trace '%s'\n",path); return 0; }
  char line[512],schema[64],fpformat[64],source[64],requested[96],align_semantics[96];
  char hash_text[17],complete[6],overflow[6]; unsigned version=0,count=0,allocs=0,frees=0;
  size_t header_align=0; int n=0;
  if(!fgets(line,sizeof(line),f)||!strchr(line,'\n')) {
    fclose(f); fprintf(stderr,"invalid or oversized trace header\n"); return 0;
  }
  int in_string=0;
  for(const char *p=line;*p;p++) {
    if(*p=='"') { in_string=!in_string; continue; }
    if(!in_string&&(*p=='-'||*p=='+')) { fclose(f); fprintf(stderr,"signed numeric field in trace header\n"); return 0; }
    if(!in_string&&*p>='0'&&*p<='9') {
      size_t digits=0; while(p[digits]>='0'&&p[digits]<='9') digits++;
      /* The current game trace is bounded well below 1 GB; keeping decimal
         fields to nine digits makes every destination conversion overflow-safe. */
      if(digits>9) { fclose(f); fprintf(stderr,"numeric field too large in trace header\n"); return 0; }
      p+=digits-1;
    }
  }
  if(sscanf(line,"{\"record_type\":\"header\",\"schema\":\"%63[^\"]\",\"schema_version\":%u,\"fingerprint_format\":\"%63[^\"]\",\"scenario\":\"%63[^\"]\",\"source\":\"%63[^\"]\",\"requested_size_semantics\":\"%95[^\"]\",\"alignment_semantics\":\"%95[^\"]\",\"alignment_bytes\":%zu,\"event_count\":%u,\"alloc_events\":%u,\"free_events\":%u,\"fingerprint\":\"%16[0-9a-f]\",\"complete\":%5[^,],\"overflow\":%5[^}]}%n",
       schema,&version,fpformat,scenario,source,requested,align_semantics,&header_align,&count,&allocs,&frees,hash_text,complete,overflow,&n)!=14||line[n]!='\n'||line[n+1]!='\0') {
    fclose(f); fprintf(stderr,"invalid trace header\n"); return 0;
  }
  /* We require exporter semantics and bounded input before populating globals. */
  if(strcmp(schema,"memoman.game-allocation-trace")||version!=2||
     strcmp(fpformat,"fnv1a64-canonical-u64le-fields")||
     strcmp(source,"raylib_room_stream.game_alloc")||
     strcmp(requested,"bytes requested by game_alloc; allocator header excluded")||
     strcmp(align_semantics,"guaranteed natural alignment of game_alloc result")||
     header_align!=_Alignof(max_align_t)||strcmp(complete,"true")||strcmp(overflow,"false")||
     count==0||count>MAX_GAME_TRACE_EVENTS||allocs+frees!=count||allocs!=frees||strlen(hash_text)!=16) {
    fclose(f); fprintf(stderr,"unsupported, incomplete, or oversized trace header\n"); return 0;
  }
  if(strcmp(scenario,"campaign")&&strcmp(scenario,"backtrack")&&strcmp(scenario,"large_asset_churn")) {
    fclose(f); fprintf(stderr,"unsupported trace scenario\n"); return 0;
  }
  (void)n;
  char expected_hash[17]; memcpy(expected_hash,hash_text,17);
  game_trace_count=0; game_trace_overflow=0; unsigned seen_alloc=0,seen_free=0;
  unsigned char live[MAX_GAME_TRACE_EVENTS]={0}; uint64_t actual=1469598103934665603ull;
  for(unsigned i=0;i<count;i++) {
    unsigned long long seq=0,id=0,bytes=0,align=0; char op[8];
    if(!fgets(line,sizeof(line),f)||!strchr(line,'\n')) { fclose(f); game_trace_count=0; fprintf(stderr,"truncated trace at sequence %u\n",i); return 0; }
    in_string=0;
    for(const char *p=line;*p;p++) {
      if(*p=='"') { in_string=!in_string; continue; }
      if(!in_string&&(*p=='-'||*p=='+')) { fclose(f); game_trace_count=0; fprintf(stderr,"signed numeric field at sequence %u\n",i); return 0; }
      if(!in_string&&*p>='0'&&*p<='9') {
        size_t digits=0; while(p[digits]>='0'&&p[digits]<='9') digits++;
        if(digits>9) { fclose(f); game_trace_count=0; fprintf(stderr,"numeric field too large at sequence %u\n",i); return 0; }
        p+=digits-1;
      }
    }
    if(
       sscanf(line,"{\"record_type\":\"event\",\"sequence\":%llu,\"operation\":\"%7[^\"]\",\"allocation_id\":%llu,\"requested_bytes\":%llu,\"alignment_bytes\":%llu}%n",
       &seq,op,&id,&bytes,&align,&n)!=5||
       line[n]!='\n'||line[n+1]!='\0'||seq!=i||id>=MAX_GAME_TRACE_EVENTS||bytes>SIZE_MAX||align>SIZE_MAX||
       align!=header_align||
       (strcmp(op,"alloc")&&strcmp(op,"free"))) { fclose(f); game_trace_count=0; fprintf(stderr,"invalid trace event at sequence %u\n",i); return 0; }
    if((!strcmp(op,"alloc")&&live[id])||(!strcmp(op,"free")&&!live[id])) { fclose(f); game_trace_count=0; fprintf(stderr,"invalid allocation lifecycle at sequence %u\n",i); return 0; }
    if(!strcmp(op,"alloc")) { live[id]=1; seen_alloc++; } else { live[id]=0; seen_free++; }
    game_trace[i]=(game_trace_event_t){!strcmp(op,"alloc")?TRACE_ALLOC:TRACE_FREE,(uint32_t)id,(size_t)bytes,(size_t)align};
    actual=hash_trace_u64_le(actual,game_trace[i].operation); actual=hash_trace_u64_le(actual,id);
    actual=hash_trace_u64_le(actual,bytes); actual=hash_trace_u64_le(actual,align);
    game_trace_count++;
  }
  int extra=fgetc(f); fclose(f);
  if(extra!=EOF||seen_alloc!=allocs||seen_free!=frees) { game_trace_count=0; fprintf(stderr,"trace count/trailing-data mismatch\n"); return 0; }
  for(unsigned i=0;i<MAX_GAME_TRACE_EVENTS;i++) if(live[i]) { game_trace_count=0; fprintf(stderr,"trace has live allocations at end\n"); return 0; }
  char actual_text[17]; snprintf(actual_text,sizeof(actual_text),"%016llx",(unsigned long long)actual);
  if(strcmp(actual_text,expected_hash)) { game_trace_count=0; fprintf(stderr,"trace fingerprint mismatch\n"); return 0; }
  *fingerprint=actual;
  return 1;
}
static int run_imported_trace(const char *path,unsigned start) {
  char scenario[64]={0}; uint64_t fingerprint=0;
  if(!load_game_trace(path,scenario,&fingerprint)) return 2;
  const room_allocator_t order[]={ROOM_ALLOC_LIBC,ROOM_ALLOC_MEMOMAN,ROOM_ALLOC_TLSF,ROOM_ALLOC_RLSF,ROOM_ALLOC_O1HEAP};
  trace_replay_result_t results[ROOM_ALLOC_COUNT]={{0}}; int ok[ROOM_ALLOC_COUNT]={0},all_ok=1;
  for(unsigned i=0;i<ROOM_ALLOC_COUNT;i++) {
    room_allocator_t backend=order[(start+i)%ROOM_ALLOC_COUNT];
    ok[backend]=run_trace_replay_backend(backend,&results[backend]);
    results[backend].trace_fingerprint=fingerprint;
    all_ok=all_ok&&ok[backend];
  }
  printf("{\"example\":\"raylib_room_stream_trace_replay\",\"scenario\":\"%s\",\"trace_fingerprint\":\"%016llx\",\"event_count\":%u,\"rounds\":%u,\"all_ok\":%s,\"backends\":{",
    scenario,(unsigned long long)fingerprint,game_trace_count,TRACE_REPLAY_ROUNDS,all_ok?"true":"false");
  for(unsigned i=0;i<ROOM_ALLOC_COUNT;i++) {
    room_allocator_t backend=order[(start+i)%ROOM_ALLOC_COUNT];
    if(i) putchar(',');
    printf("\"%s\":",room_allocator_name(backend)); print_trace_result(&results[backend],backend);
  }
  puts("}}");
  return all_ok?0:1;
}
static int run_paired_benchmark(unsigned start_index,const route_scenario_t *scenario,const char *trace_export) {
  SetTraceLogLevel(LOG_NONE);
  const room_allocator_t order[]={ROOM_ALLOC_LIBC,ROOM_ALLOC_MEMOMAN,ROOM_ALLOC_TLSF,ROOM_ALLOC_RLSF,ROOM_ALLOC_O1HEAP};
  benchmark_result_t results[ROOM_ALLOC_COUNT]={{0}}; int backend_ok[ROOM_ALLOC_COUNT]={0};
  trace_replay_result_t trace_results[ROOM_ALLOC_COUNT]={{0}}; int trace_backend_ok[ROOM_ALLOC_COUNT]={0};
  uint64_t timer_pair_overhead=measure_timer_pair_overhead();
  game_trace_count=0; game_trace_overflow=0; game_trace_next_id=0; game_trace_capture=1;
  benchmark_result_t captured={0};
  int capture_ok=run_backend_benchmark(ROOM_ALLOC_LIBC,scenario,&captured);
  game_trace_capture=0;
  unsigned trace_alloc_events=0,trace_free_events=0;
  uint64_t trace_hash=1469598103934665603ull;
  for (unsigned i=0;i<game_trace_count;i++) {
    game_trace_event_t *event=&game_trace[i];
    trace_hash=hash_trace_u64_le(trace_hash,(uint64_t)event->operation);
    trace_hash=hash_trace_u64_le(trace_hash,(uint64_t)event->id);
    trace_hash=hash_trace_u64_le(trace_hash,(uint64_t)event->bytes);
    trace_hash=hash_trace_u64_le(trace_hash,(uint64_t)event->alignment);
    if(event->operation==TRACE_ALLOC) trace_alloc_events++;
    else if(event->operation==TRACE_FREE) trace_free_events++;
  }
  int trace_export_ok=export_game_trace(trace_export,scenario,trace_alloc_events,trace_free_events,trace_hash,capture_ok);
  for(unsigned i=0;i<ROOM_ALLOC_COUNT;i++) backend_ok[i]=run_backend_benchmark(order[(start_index+i)%ROOM_ALLOC_COUNT],scenario,&results[(start_index+i)%ROOM_ALLOC_COUNT]);
  for(unsigned i=0;i<ROOM_ALLOC_COUNT;i++) {
    room_allocator_t backend=order[(start_index+i)%ROOM_ALLOC_COUNT];
    trace_backend_ok[backend]=run_trace_replay_backend(backend,&trace_results[backend]);
    trace_results[backend].trace_fingerprint=trace_hash;
  }
  benchmark_result_t *baseline=&results[ROOM_ALLOC_LIBC];
  int same=1;
  for(unsigned i=1;i<ROOM_ALLOC_COUNT;i++) {
    benchmark_result_t *r=&results[i];
    same=same&&baseline->fingerprint==r->fingerprint&&baseline->alloc_calls==r->alloc_calls&&
      baseline->free_calls==r->free_calls&&baseline->decoded_asset_total==r->decoded_asset_total&&
      baseline->requested_total==r->requested_total&&baseline->peak_requested==r->peak_requested&&
      baseline->transitions==r->transitions&&baseline->room_visits==r->room_visits&&
      baseline->revisits==r->revisits&&baseline->blocked_gates==r->blocked_gates;
  }
  int all_ok=same&&baseline->blocked_gates==1&&baseline->revisits>0&&
    baseline->transitions==scenario->expected_transitions;
  for(unsigned i=0;i<ROOM_ALLOC_COUNT;i++) all_ok=all_ok&&backend_ok[i]&&results[i].blocked_gates==1&&
    results[i].revisits>0&&results[i].transitions==scenario->expected_transitions;
  int trace_same=capture_ok&&!game_trace_overflow&&trace_alloc_events==trace_free_events&&trace_alloc_events>0;
  for(unsigned i=0;i<ROOM_ALLOC_COUNT;i++) {
    trace_replay_result_t *r=&trace_results[i];
    trace_same=trace_same&&trace_backend_ok[i]&&r->alloc_calls==trace_alloc_events*TRACE_REPLAY_ROUNDS&&
      r->free_calls==trace_free_events*TRACE_REPLAY_ROUNDS&&r->final_live==0;
  }
  all_ok=all_ok&&trace_same&&trace_export_ok;
  printf("{\"example\":\"raylib_room_stream\",\"scenario\":\"%s\",\"arena_bytes\":%u,\"route_transitions\":%u,"
    "\"rooms_visited\":%u,\"room_revisits\":%u,\"blocked_gate_checks\":%u,"
    "\"all_ok\":%s,\"fingerprints_match\":%s,\"baseline\":",
    scenario->name,ARENA_BYTES,results[ROOM_ALLOC_MEMOMAN].transitions,results[ROOM_ALLOC_MEMOMAN].room_visits,results[ROOM_ALLOC_MEMOMAN].revisits,results[ROOM_ALLOC_MEMOMAN].blocked_gates,
    all_ok?"true":"false",same?"true":"false");
  print_backend_result(&results[ROOM_ALLOC_LIBC],ROOM_ALLOC_LIBC);
  printf(",\"memoman\":"); print_backend_result(&results[ROOM_ALLOC_MEMOMAN],ROOM_ALLOC_MEMOMAN);
  printf(",\"conte_tlsf\":"); print_backend_result(&results[ROOM_ALLOC_TLSF],ROOM_ALLOC_TLSF);
  printf(",\"rlsf\":"); print_backend_result(&results[ROOM_ALLOC_RLSF],ROOM_ALLOC_RLSF);
  printf(",\"o1heap\":"); print_backend_result(&results[ROOM_ALLOC_O1HEAP],ROOM_ALLOC_O1HEAP);
  printf(",\"timer_resolution_ns\":%llu,\"timer_pair_overhead_ns\":%llu,\"trace_replay\":{\"event_count\":%u,\"alloc_events\":%u,\"free_events\":%u,\"rounds\":%u,"
    "\"trace_fingerprint\":\"%016llx\",\"export_ok\":%s,\"all_ok\":%s,\"baseline\":",
    (unsigned long long)timer_resolution_ns(),(unsigned long long)timer_pair_overhead,game_trace_count,trace_alloc_events,trace_free_events,TRACE_REPLAY_ROUNDS,
    (unsigned long long)trace_hash,trace_export_ok?"true":"false",trace_same?"true":"false");
  print_trace_result(&trace_results[ROOM_ALLOC_LIBC],ROOM_ALLOC_LIBC);
  printf(",\"memoman\":"); print_trace_result(&trace_results[ROOM_ALLOC_MEMOMAN],ROOM_ALLOC_MEMOMAN);
  printf(",\"conte_tlsf\":"); print_trace_result(&trace_results[ROOM_ALLOC_TLSF],ROOM_ALLOC_TLSF);
  printf(",\"rlsf\":"); print_trace_result(&trace_results[ROOM_ALLOC_RLSF],ROOM_ALLOC_RLSF);
  printf(",\"o1heap\":"); print_trace_result(&trace_results[ROOM_ALLOC_O1HEAP],ROOM_ALLOC_O1HEAP);
  puts("}}");
  return all_ok?0:1;
}
#endif

int main(int argc,char **argv) {
  SetTraceLogLevel(LOG_NONE);
#ifdef ROOM_STREAM_HEADLESS
  if(argc>1&&strcmp(argv[1],"--replay-trace")==0) {
    if(argc<3||argc>4) { fputs("usage: --replay-trace trace.jsonl [backend-order]\n",stderr); return 2; }
    unsigned start=0;
    if(argc==4) { char *end=NULL; unsigned long parsed=strtoul(argv[3],&end,10); if(!end||*end||parsed>=ROOM_ALLOC_COUNT) { fputs("backend-order must be 0..4\n",stderr); return 2; } start=(unsigned)parsed; }
    return run_imported_trace(argv[2],start);
  }
  if (argc>1&&strcmp(argv[1],"--benchmark")==0) {
    benchmark_mode=1;
    if (argc>2) snprintf(raylib_root,sizeof(raylib_root),"%s",argv[2]);
    unsigned start=argc>3?(unsigned)atoi(argv[3])%ROOM_ALLOC_COUNT:0u;
    unsigned scenario=argc>4?(unsigned)atoi(argv[4]):0u;
    const char *trace_export=NULL;
    if (argc>5) {
      if (argc!=7||strcmp(argv[5],"--trace-export")!=0) {
        fputs("usage: --benchmark [raylib-root] [backend-order] [scenario] [--trace-export path]\n",stderr); return 2;
      }
      trace_export=argv[6];
    }
    if(scenario>=sizeof(route_scenarios)/sizeof(route_scenarios[0])) {
      fputs("invalid room-stream scenario index\n",stderr); return 2;
    }
    return run_paired_benchmark(start,&route_scenarios[scenario],trace_export);
  }
  fputs("this target only supports --benchmark\n",stderr);
  return 2;
#else
  use_memoman=argc>1&&strcmp(argv[1],"memoman")==0;
  if (argc>2) snprintf(raylib_root,sizeof(raylib_root),"%s",argv[2]);
  if (use_memoman) {
    game_mm=mm_create_with_pool(allocator_arena,sizeof(allocator_arena));
    if (!game_mm) { fputs("Memoman arena initialization failed\n",stderr); return 1; }
  }
  player=(Vector2){55,SCREEN_H-74};
  SetConfigFlags(FLAG_VSYNC_HINT|FLAG_WINDOW_RESIZABLE);
  InitWindow(SCREEN_W,SCREEN_H,"Room Runner / Memoman");
  graphics_ready=1;
  if (!load_room(0,&current_room)) {
    fprintf(stderr,"Initial room load failed: %s\n",status);
    CloseWindow(); mm_destroy(game_mm); return 1;
  }
  SetTargetFPS(120);
  while (!WindowShouldClose()) { update_game(GetFrameTime()); draw_game(); }
  destroy_room(&current_room);
  int valid=!use_memoman||mm_validate(game_mm);
  CloseWindow();
  fprintf(stdout,"allocator=%s rooms_entered=%u allocs=%llu frees=%llu failures=%llu peak_requested=%zu live_requested=%zu valid=%s\n",
    use_memoman?"memoman":"system",rooms_entered,(unsigned long long)alloc_calls,
    (unsigned long long)free_calls,(unsigned long long)failures,peak_bytes,live_bytes,valid?"true":"false");
  mm_destroy(game_mm);
  return valid&&failures==0&&live_bytes==0?0:1;
#endif
}
