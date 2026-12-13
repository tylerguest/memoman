#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

cd "$(dirname "$0")/.."
RAYLIB_DIR=${RAYLIB_DIR:-../raylib}
RAYLIB_DIR=$(cd "$RAYLIB_DIR" && pwd)

if ! command -v cmake >/dev/null || ! command -v sha256sum >/dev/null; then
  echo "raylib benchmark requires cmake and sha256sum" >&2
  exit 2
fi

while read -r expected path; do
  actual=$(sha256sum "$RAYLIB_DIR/$path" | cut -d' ' -f1)
  if [[ "$actual" != "$expected" ]]; then
    echo "Raylib fixture hash mismatch: $path" >&2
    exit 2
  fi
done < bench/raylib/assets.sha256

raylib_commit=$(git -C "$RAYLIB_DIR" rev-parse HEAD)
cmake -S bench/raylib -B build/raylib-benchmark \
  -DRAYLIB_SOURCE_DIR="$RAYLIB_DIR" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build/raylib-benchmark --target raylib_allocator_benchmark --parallel >/dev/null
build/raylib-benchmark/raylib_allocator_benchmark "$RAYLIB_DIR" "$raylib_commit"
