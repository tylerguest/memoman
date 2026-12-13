/* SPDX-License-Identifier: MIT */
#ifndef MEMOMAN_RAYLIB_ALLOCATOR_HOOKS_H
#define MEMOMAN_RAYLIB_ALLOCATOR_HOOKS_H

#include <stddef.h>

void *raylib_test_malloc(size_t size);
void *raylib_test_calloc(size_t count, size_t size);
void *raylib_test_realloc(void *ptr, size_t size);
void raylib_test_free(void *ptr);

#endif
