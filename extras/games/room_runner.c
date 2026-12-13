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

typedef union { struct { size_t size, block_bytes; } h; max_align_t alignment; } alloc_header_t;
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
  h=room_allocator_alloc(sizeof(*h)+bytes);
#else
  h=use_memoman?mm_malloc(game_mm,sizeof(*h)+bytes):malloc(sizeof(*h)+bytes);
#endif
#ifdef ROOM_STREAM_HEADLESS
  if (benchmark_mode) record_sample(alloc_samples,&alloc_sample_count,now_ns()-t0);
#endif
  if (!h) { failures++; return NULL; }
  h->h.size=bytes;
  h->h.block_bytes=
#ifdef ROOM_STREAM_HEADLESS
    room_allocator_block_size(h);
#else
    use_memoman?mm_block_size(h)+mm_alloc_overhead():0;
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
  if (live_bytes>=h->h.size) live_bytes-=h->h.size;
  if (live_block_bytes>=h->h.block_bytes) live_block_bytes-=h->h.block_bytes;
  free_calls++;
#ifdef ROOM_STREAM_HEADLESS
  uint64_t t0=benchmark_mode?now_ns():0;
#endif
#ifdef ROOM_STREAM_HEADLESS
  room_allocator_free(h);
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
  uint64_t control_bytes,free_bytes,capacity_bytes,oom_count,peak_request_size;
  unsigned transitions,room_visits,revisits,blocked_gates,validation_ok,route_completed;
  size_t final_live;
} benchmark_result_t;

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
static uint64_t hash_data(uint64_t hash,const void *data,size_t n) {
  const unsigned char *p=(const unsigned char *)data;
  for (size_t i=0;i<n;i++) hash=(hash^p[i])*1099511628211ull;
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
  memset(allocator_arena,0,sizeof(allocator_arena));
  room_allocator_init(backend,allocator_arena,sizeof(allocator_arena));
}
static int run_backend_benchmark(room_allocator_t backend,benchmark_result_t *out) {
  reset_backend(backend);
  if (!room_allocator_validate()) return 0;
  benchmark_mode=1;
  unsigned visits[ROOM_COUNT]={0};
  uint64_t hash=1469598103934665603ull;
  int ok=1;
  static const int route[]={1,2,-3,1,2,3,2,1,0,1,2,3,2,1,0};

  uint64_t start=now_ns();
  if (!load_room(0,&current_room)) { load_failures++; ok=0; }
  record_sample(load_samples,&load_sample_count,now_ns()-start);
  if (ok) finish_room_visit(&current_room,visits,&hash,&ok);
  if (!room_allocator_validate()) ok=0;

  for (unsigned step=0;ok&&step<sizeof(route)/sizeof(route[0]);step++) {
    int target=route[step];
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
    if (!room_allocator_validate()) ok=0;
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
    if (!room_allocator_validate()) ok=0;
  }
  for (unsigned i=0;i<ROOM_COUNT;i++) {
    out->room_visits+=visits[i];
    if (visits[i]>1) out->revisits+=visits[i]-1;
  }
  out->route_completed=ok&&out->transitions==14;
  out->fingerprint=hash;
  out->alloc_calls=alloc_calls;
  out->failures=failures; out->load_failures=load_failures;
  out->requested_total=requested_total; out->peak_requested=peak_bytes;
  out->peak_used_blocks=peak_block_bytes; out->decoded_asset_total=decoded_asset_total;
  destroy_room(&current_room);
  out->free_calls=free_calls;
  out->final_live=live_bytes;
  out->validation_ok=room_allocator_validate();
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
  out->allocator_p95=sample_percentile(alloc_samples,alloc_sample_count,95);
  out->allocator_p99=sample_percentile(alloc_samples,alloc_sample_count,99);
  benchmark_mode=0;
  room_allocator_destroy(); game_mm=NULL;
  return ok&&out->failures==0&&out->load_failures==0&&out->final_live==0&&out->validation_ok;
}
static void print_backend_result(const benchmark_result_t *r,room_allocator_t backend) {
  printf("{\"allocator_version\":\"%s\",\"alloc_calls\":%llu,\"free_calls\":%llu,\"failures\":%llu,\"load_failures\":%llu,"
    "\"requested_total_bytes\":%llu,\"peak_live_requested_bytes\":%llu,"
    "\"peak_used_block_bytes\":",
    room_allocator_version(backend),(unsigned long long)r->alloc_calls,(unsigned long long)r->free_calls,
    (unsigned long long)r->failures,(unsigned long long)r->load_failures,
    (unsigned long long)r->requested_total,
    (unsigned long long)r->peak_requested);
  if (backend!=ROOM_ALLOC_LIBC) printf("%llu",(unsigned long long)r->peak_used_blocks); else printf("null");
  printf(",\"final_live_bytes\":%zu,\"control_bytes\":",r->final_live);
  if (backend!=ROOM_ALLOC_LIBC) printf("%llu",(unsigned long long)r->control_bytes); else printf("null");
  printf(",\"usable_capacity_bytes\":");
  if (backend!=ROOM_ALLOC_LIBC) printf("%llu",(unsigned long long)r->capacity_bytes); else printf("null");
  printf(",\"final_free_bytes\":");
  if (backend!=ROOM_ALLOC_LIBC) printf("%llu",(unsigned long long)r->free_bytes); else printf("null");
  printf(",\"oom_count\":%llu,\"peak_request_size_bytes\":%llu,\"route_completed\":%s,\"decoded_asset_total_bytes\":%llu,\"fingerprint\":\"%016llx\",\"validation_ok\":%s,"
    "\"load_time_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu},"
    "\"transition_time_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu},"
    "\"allocator_call_ns\":{\"p50\":%llu,\"p95\":%llu,\"p99\":%llu}}",
    (unsigned long long)r->oom_count,(unsigned long long)r->peak_request_size,r->route_completed?"true":"false",
    (unsigned long long)r->decoded_asset_total,(unsigned long long)r->fingerprint,
    r->validation_ok?"true":"false",
    (unsigned long long)r->load_p50,(unsigned long long)r->load_p95,(unsigned long long)r->load_p99,
    (unsigned long long)r->transition_p50,(unsigned long long)r->transition_p95,(unsigned long long)r->transition_p99,
    (unsigned long long)r->allocator_p50,(unsigned long long)r->allocator_p95,(unsigned long long)r->allocator_p99);
}
static int run_paired_benchmark(unsigned start_index) {
  SetTraceLogLevel(LOG_NONE);
  const room_allocator_t order[]={ROOM_ALLOC_LIBC,ROOM_ALLOC_MEMOMAN,ROOM_ALLOC_TLSF,ROOM_ALLOC_O1HEAP};
  benchmark_result_t results[4]={{0}}; int backend_ok[4]={0};
  for(unsigned i=0;i<4;i++) backend_ok[i]=run_backend_benchmark(order[(start_index+i)%4],&results[(start_index+i)%4]);
  benchmark_result_t *baseline=&results[ROOM_ALLOC_LIBC];
  int same=1;
  for(unsigned i=1;i<4;i++) {
    benchmark_result_t *r=&results[i];
    same=same&&baseline->fingerprint==r->fingerprint&&baseline->alloc_calls==r->alloc_calls&&
      baseline->free_calls==r->free_calls&&baseline->decoded_asset_total==r->decoded_asset_total&&
      baseline->requested_total==r->requested_total&&baseline->peak_requested==r->peak_requested&&
      baseline->transitions==r->transitions&&baseline->room_visits==r->room_visits&&
      baseline->revisits==r->revisits&&baseline->blocked_gates==r->blocked_gates;
  }
  int all_ok=same&&baseline->blocked_gates==1&&baseline->revisits>0;
  for(unsigned i=0;i<4;i++) all_ok=all_ok&&backend_ok[i]&&results[i].blocked_gates==1&&results[i].revisits>0;
  printf("{\"example\":\"raylib_room_stream\",\"arena_bytes\":%u,\"route_transitions\":%u,"
    "\"rooms_visited\":%u,\"room_revisits\":%u,\"blocked_gate_checks\":%u,"
    "\"all_ok\":%s,\"fingerprints_match\":%s,\"baseline\":",
    ARENA_BYTES,results[ROOM_ALLOC_MEMOMAN].transitions,results[ROOM_ALLOC_MEMOMAN].room_visits,results[ROOM_ALLOC_MEMOMAN].revisits,results[ROOM_ALLOC_MEMOMAN].blocked_gates,
    all_ok?"true":"false",same?"true":"false");
  print_backend_result(&results[ROOM_ALLOC_LIBC],ROOM_ALLOC_LIBC);
  printf(",\"memoman\":"); print_backend_result(&results[ROOM_ALLOC_MEMOMAN],ROOM_ALLOC_MEMOMAN);
  printf(",\"conte_tlsf\":"); print_backend_result(&results[ROOM_ALLOC_TLSF],ROOM_ALLOC_TLSF);
  printf(",\"o1heap\":"); print_backend_result(&results[ROOM_ALLOC_O1HEAP],ROOM_ALLOC_O1HEAP); puts("}");
  return all_ok?0:1;
}
#endif

int main(int argc,char **argv) {
  SetTraceLogLevel(LOG_NONE);
#ifdef ROOM_STREAM_HEADLESS
  if (argc>1&&strcmp(argv[1],"--benchmark")==0) {
    benchmark_mode=1;
    if (argc>2) snprintf(raylib_root,sizeof(raylib_root),"%s",argv[2]);
    unsigned start=argc>3?(unsigned)atoi(argv[3])%4u:0u;
    return run_paired_benchmark(start);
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
