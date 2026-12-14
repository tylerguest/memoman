cmake_minimum_required(VERSION 3.22)
project(memoman_raylib_benchmark C)

if(NOT RAYLIB_SOURCE_DIR)
  message(FATAL_ERROR "Set RAYLIB_SOURCE_DIR to a Raylib checkout")
endif()
if(NOT EXISTS "${RAYLIB_SOURCE_DIR}/src/raylib.h")
  message(FATAL_ERROR "RAYLIB_SOURCE_DIR does not contain src/raylib.h")
endif()

option(RAYLIB_WINDOWED_ONLY "Build only the rendered desktop workload" OFF)
set(ROOM_STREAM_ARENA_MB 16 CACHE STRING "Fixed arena size in MiB for room-stream allocator comparisons")
if(RAYLIB_WINDOWED_ONLY)
  set(PLATFORM "Desktop" CACHE STRING "Raylib platform" FORCE)
else()
  # Headless allocator tests do not need window-system/GPU dependencies.
  set(PLATFORM "Memory" CACHE STRING "Raylib platform" FORCE)
endif()
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(CUSTOMIZE_BUILD ON CACHE BOOL "" FORCE)
set(SUPPORT_MODULE_RAUDIO OFF CACHE BOOL "" FORCE)
set(SUPPORT_MODULE_RMODELS OFF CACHE BOOL "" FORCE)
if(RAYLIB_WINDOWED_ONLY)
  set(SUPPORT_MODULE_RSHAPES ON CACHE BOOL "" FORCE)
  set(SUPPORT_MODULE_RTEXT ON CACHE BOOL "" FORCE)
else()
  set(SUPPORT_MODULE_RSHAPES OFF CACHE BOOL "" FORCE)
  set(SUPPORT_MODULE_RTEXT OFF CACHE BOOL "" FORCE)
endif()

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

if(RAYLIB_WINDOWED_ONLY)
  add_executable(raylib_windowed_benchmark raylib_windowed_benchmark.c ../../src/memoman.c)
  target_include_directories(raylib_windowed_benchmark PRIVATE ../../src)
  target_compile_options(raylib_windowed_benchmark PRIVATE -Wall -Wextra -Wpedantic)
  target_link_libraries(raylib_windowed_benchmark PRIVATE raylib)
  if(UNIX)
    target_link_libraries(raylib_windowed_benchmark PRIVATE m)
  endif()

  add_executable(raylib_simple_particles_benchmark raylib_simple_particles_benchmark.c ../../src/memoman.c)
  target_include_directories(raylib_simple_particles_benchmark PRIVATE ../../src)
  target_compile_definitions(raylib_simple_particles_benchmark PRIVATE
    RL_CALLOC=raylib_test_calloc RL_FREE=raylib_test_free)
  target_compile_options(raylib_simple_particles_benchmark PRIVATE -Wall -Wextra -Wpedantic)
  target_link_libraries(raylib_simple_particles_benchmark PRIVATE raylib)
  if(UNIX)
    target_link_libraries(raylib_simple_particles_benchmark PRIVATE m)
  endif()

  add_executable(raylib_arena_game ../../extras/games/room_runner.c ../../src/memoman.c)
  target_include_directories(raylib_arena_game PRIVATE ../../src)
  target_compile_options(raylib_arena_game PRIVATE -Wall -Wextra -Wpedantic)
  target_link_libraries(raylib_arena_game PRIVATE raylib)
  if(RLSF_LIBRARY AND EXISTS "${RLSF_LIBRARY}")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PANGOCAIRO REQUIRED IMPORTED_TARGET pangocairo)
    add_executable(memoman_lab
      ../../extras/memoman_lab.c ../../src/memoman.c
      ../../bench/adapters/memoman.c
      ../../bench/adapters/tlsf.c ../../bench/third_party/tlsf/tlsf.c
      ../../bench/adapters/rlsf.c
      ../../bench/adapters/o1heap.c ../../bench/third_party/o1heap/o1heap/o1heap.c)
    target_include_directories(memoman_lab PRIVATE
      ../../src ../../bench ../../bench/third_party/tlsf ../../bench/third_party/o1heap/o1heap)
    target_compile_definitions(memoman_lab PRIVATE BENCH_MEMOMAN_VERSION=\"working-tree\")
    target_compile_options(memoman_lab PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(memoman_lab PRIVATE raylib "${RLSF_LIBRARY}" PkgConfig::PANGOCAIRO)
    if(UNIX)
      target_link_libraries(memoman_lab PRIVATE m)
    endif()

    add_executable(memoman_lab_frame_workload
      ../../bench/memoman_lab_frame_workload.c ../../src/memoman.c
      ../../bench/adapters/memoman.c
      ../../bench/adapters/tlsf.c ../../bench/third_party/tlsf/tlsf.c
      ../../bench/adapters/rlsf.c
      ../../bench/adapters/o1heap.c ../../bench/third_party/o1heap/o1heap/o1heap.c)
    target_include_directories(memoman_lab_frame_workload PRIVATE
      ../../src ../../bench ../../bench/third_party/tlsf ../../bench/third_party/o1heap/o1heap)
    target_compile_definitions(memoman_lab_frame_workload PRIVATE BENCH_MEMOMAN_VERSION="working-tree")
    target_compile_options(memoman_lab_frame_workload PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(memoman_lab_frame_workload PRIVATE "${RLSF_LIBRARY}")
    if(UNIX)
      target_link_libraries(memoman_lab_frame_workload PRIVATE m)
    endif()

    add_executable(memoman_lab_mcu_queue_workload
      ../../bench/memoman_lab_mcu_queue_workload.c
      ../../bench/adapters/memoman.c ../../src/memoman.c
      ../../bench/adapters/tlsf.c ../../bench/third_party/tlsf/tlsf.c
      ../../bench/adapters/rlsf.c
      ../../bench/adapters/o1heap.c ../../bench/third_party/o1heap/o1heap/o1heap.c)
    target_include_directories(memoman_lab_mcu_queue_workload PRIVATE
      ../../src ../../bench ../../bench/third_party/tlsf ../../bench/third_party/o1heap/o1heap)
    target_compile_definitions(memoman_lab_mcu_queue_workload PRIVATE BENCH_MEMOMAN_VERSION="working-tree")
    target_compile_options(memoman_lab_mcu_queue_workload PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(memoman_lab_mcu_queue_workload PRIVATE "${RLSF_LIBRARY}")
    if(UNIX)
      target_link_libraries(memoman_lab_mcu_queue_workload PRIVATE m)
    endif()

    add_executable(memoman_lab_scene_stream_workload
      ../../bench/memoman_lab_scene_stream_workload.c
      ../../bench/adapters/memoman.c ../../src/memoman.c
      ../../bench/adapters/tlsf.c ../../bench/third_party/tlsf/tlsf.c
      ../../bench/adapters/rlsf.c
      ../../bench/adapters/o1heap.c ../../bench/third_party/o1heap/o1heap/o1heap.c)
    target_include_directories(memoman_lab_scene_stream_workload PRIVATE
      ../../src ../../bench ../../bench/third_party/tlsf ../../bench/third_party/o1heap/o1heap)
    target_compile_definitions(memoman_lab_scene_stream_workload PRIVATE BENCH_MEMOMAN_VERSION="working-tree")
    target_compile_options(memoman_lab_scene_stream_workload PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(memoman_lab_scene_stream_workload PRIVATE "${RLSF_LIBRARY}")
    if(UNIX)
      target_link_libraries(memoman_lab_scene_stream_workload PRIVATE m)
    endif()

    add_executable(memoman_lab_doc_store_workload
      ../../bench/memoman_lab_doc_store_workload.c
      ../../bench/adapters/memoman.c ../../src/memoman.c
      ../../bench/adapters/tlsf.c ../../bench/third_party/tlsf/tlsf.c
      ../../bench/adapters/rlsf.c
      ../../bench/adapters/o1heap.c ../../bench/third_party/o1heap/o1heap/o1heap.c)
    target_include_directories(memoman_lab_doc_store_workload PRIVATE
      ../../src ../../bench ../../bench/third_party/tlsf ../../bench/third_party/o1heap/o1heap)
    target_compile_definitions(memoman_lab_doc_store_workload PRIVATE BENCH_MEMOMAN_VERSION="working-tree")
    target_compile_options(memoman_lab_doc_store_workload PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(memoman_lab_doc_store_workload PRIVATE "${RLSF_LIBRARY}")
    if(UNIX)
      target_link_libraries(memoman_lab_doc_store_workload PRIVATE m)
    endif()
  else()
    message(STATUS "Skipping memoman_lab; set RLSF_LIBRARY to the pinned rlsf_ffi archive to enable it")
  endif()
  if(UNIX)
    target_link_libraries(raylib_arena_game PRIVATE m)
  endif()
else()
  # The room-stream route is headless and should not need GLFW/X11/OpenGL.
  if(RLSF_LIBRARY AND EXISTS "${RLSF_LIBRARY}")
    add_executable(raylib_room_stream_benchmark
      ../../extras/games/room_runner.c ../../extras/games/room_allocator.c
      ../../src/memoman.c ../../bench/third_party/tlsf/tlsf.c
      ../../bench/third_party/o1heap/o1heap/o1heap.c)
    target_include_directories(raylib_room_stream_benchmark PRIVATE
      ../../src ../../bench/third_party/tlsf ../../bench/third_party/o1heap/o1heap)
    target_compile_definitions(raylib_room_stream_benchmark PRIVATE ROOM_STREAM_HEADLESS=1)
    target_compile_definitions(raylib_room_stream_benchmark PRIVATE ROOM_STREAM_ARENA_MB=${ROOM_STREAM_ARENA_MB})
    target_compile_options(raylib_room_stream_benchmark PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(raylib_room_stream_benchmark PRIVATE raylib "${RLSF_LIBRARY}")
    if(UNIX)
      find_package(Threads REQUIRED)
      target_link_libraries(raylib_room_stream_benchmark PRIVATE m pthread Threads::Threads ${CMAKE_DL_LIBS})
    endif()
  else()
    message(STATUS "Skipping raylib_room_stream_benchmark; set RLSF_LIBRARY to the pinned rlsf_ffi archive to enable it")
  endif()
endif()
