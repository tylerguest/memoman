#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
RAYLIB_DIR=${RAYLIB_DIR:-../raylib}
RAYLIB_DIR=$(cd "$RAYLIB_DIR" && pwd)
ALLOCATOR=${ALLOCATOR:-memoman}
if [[ "$ALLOCATOR" != "memoman" && "$ALLOCATOR" != "system" ]]; then
  echo "ALLOCATOR must be memoman or system" >&2
  exit 2
fi
cmake -S bench/raylib -B build/raylib-windowed \
  -DRAYLIB_SOURCE_DIR="$RAYLIB_DIR" -DRAYLIB_WINDOWED_ONLY=ON \
  -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build/raylib-windowed --target raylib_arena_game --parallel >&2
exec build/raylib-windowed/raylib_arena_game "$ALLOCATOR" "$RAYLIB_DIR"
