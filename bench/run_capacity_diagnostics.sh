#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."

OUT=${OUT:-build/capacity-diagnostics}
mkdir -p "$OUT"
if ! command -v cargo >/dev/null && [ -x "$HOME/.cargo/bin/cargo" ]; then
  export PATH="$HOME/.cargo/bin:$PATH"
fi
bench/fetch.sh tlsf o1heap
cargo build --quiet --locked --release --manifest-path bench/rlsf_ffi/Cargo.toml --target-dir "$OUT/cargo"
MEMOMAN_CFLAGS=${MEMOMAN_CFLAGS:--DMEMOMAN_MAX_BLOCK_LOG2=17 -DMEMOMAN_SL_LOG2=4}
read -r -a memoman_flags <<< "$MEMOMAN_CFLAGS"
"${CC:-gcc}" -O2 -DNDEBUG -Wall -Wextra -Werror -std=c11 -Isrc \
  "${memoman_flags[@]}" '-DBENCH_MEMOMAN_VERSION="capacity-diagnostics"' \
  -Ibench/third_party/tlsf -Ibench/third_party/o1heap/o1heap \
  bench/capacity_diagnostics.c src/memoman.c bench/adapters/{memoman,tlsf,rlsf,o1heap}.c \
  bench/third_party/tlsf/tlsf.c bench/third_party/o1heap/o1heap/o1heap.c \
  "$OUT/cargo/release/librlsf_ffi.a" -lpthread -ldl -o "$OUT/capacity"
"$OUT/capacity" > "$OUT/results.tmp"
mv "$OUT/results.tmp" "$OUT/results.jsonl"
echo "Capacity diagnostics: $OUT/results.jsonl"
