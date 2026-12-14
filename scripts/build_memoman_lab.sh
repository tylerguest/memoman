#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."

RAYLIB_DIR=${RAYLIB_DIR:-../raylib}
RAYLIB_DIR=$(cd "$RAYLIB_DIR" && pwd)
"$PWD/bench/fetch.sh" tlsf o1heap
if command -v cargo >/dev/null 2>&1; then
  CARGO_BIN=$(command -v cargo)
elif [[ -x "$HOME/.cargo/bin/cargo" ]]; then
  CARGO_BIN="$HOME/.cargo/bin/cargo"
else
  echo "error: Cargo is required to include the pinned rlsf comparison backend" >&2
  exit 2
fi
"$CARGO_BIN" build --release --locked --manifest-path bench/rlsf_ffi/Cargo.toml \
  --target-dir build/memoman-lab-cargo
RLSF_LIBRARY="$PWD/build/memoman-lab-cargo/release/librlsf_ffi.a"
cmake -S bench/raylib -B build/memoman-lab \
  -DRAYLIB_SOURCE_DIR="$RAYLIB_DIR" -DRAYLIB_WINDOWED_ONLY=ON -DRLSF_LIBRARY="$RLSF_LIBRARY" \
  -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build/memoman-lab \
  --target memoman_lab memoman_lab_frame_workload memoman_lab_mcu_queue_workload \
  memoman_lab_scene_stream_workload memoman_lab_doc_store_workload --parallel >&2
