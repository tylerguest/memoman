cmake_minimum_required(VERSION 3.22)
project(memoman_raylib_benchmark C)

if(NOT RAYLIB_SOURCE_DIR)
  message(FATAL_ERROR "Set RAYLIB_SOURCE_DIR to a Raylib checkout")
endif()
if(NOT EXISTS "${RAYLIB_SOURCE_DIR}/src/raylib.h")
  message(FATAL_ERROR "RAYLIB_SOURCE_DIR does not contain src/raylib.h")
endif()

# This benchmark only decodes CPU images. The Memory platform avoids pulling
# window-system and GPU dependencies into the integration benchmark.
set(PLATFORM "Memory" CACHE STRING "Raylib platform" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(CUSTOMIZE_BUILD ON CACHE BOOL "" FORCE)
set(SUPPORT_MODULE_RAUDIO OFF CACHE BOOL "" FORCE)
set(SUPPORT_MODULE_RMODELS OFF CACHE BOOL "" FORCE)
set(SUPPORT_MODULE_RSHAPES OFF CACHE BOOL "" FORCE)
set(SUPPORT_MODULE_RTEXT OFF CACHE BOOL "" FORCE)

add_subdirectory("${RAYLIB_SOURCE_DIR}" raylib-build EXCLUDE_FROM_ALL)

target_compile_definitions(raylib PRIVATE
  RL_MALLOC=raylib_test_malloc
  RL_CALLOC=raylib_test_calloc
  RL_REALLOC=raylib_test_realloc
  RL_FREE=raylib_test_free
)
target_compile_options(raylib PRIVATE -include "${CMAKE_CURRENT_LIST_DIR}/allocator_hooks.h")

add_executable(raylib_allocator_benchmark
  raylib_allocator_benchmark.c
  ../../src/memoman.c
)
target_include_directories(raylib_allocator_benchmark PRIVATE ../../src)
target_compile_options(raylib_allocator_benchmark PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(raylib_allocator_benchmark PRIVATE raylib)
if(UNIX)
  target_link_libraries(raylib_allocator_benchmark PRIVATE m)
endif()
