/* SPDX-License-Identifier: MIT */
#ifndef ROOM_ALLOCATOR_H
#define ROOM_ALLOCATOR_H
#include <stddef.h>
typedef enum { ROOM_ALLOC_LIBC, ROOM_ALLOC_MEMOMAN, ROOM_ALLOC_TLSF, ROOM_ALLOC_O1HEAP } room_allocator_t;
void room_allocator_init(room_allocator_t backend, void *arena, size_t bytes);
void room_allocator_destroy(void);
void *room_allocator_alloc(size_t bytes);
void room_allocator_free(void *ptr);
size_t room_allocator_block_size(void *ptr);
int room_allocator_validate(void);
size_t room_allocator_control_bytes(void);
size_t room_allocator_capacity_bytes(void);
size_t room_allocator_free_bytes(void);
size_t room_allocator_peak_used_bytes(void);
size_t room_allocator_oom_count(void);
size_t room_allocator_peak_request_size(void);
const char *room_allocator_name(room_allocator_t backend);
const char *room_allocator_version(room_allocator_t backend);
#endif
