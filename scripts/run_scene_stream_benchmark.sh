#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
CC=${CC:-gcc}
RUNS=${RUNS:-1}
RESULT_FILE=${RESULT_FILE:-build/scene-stream/latest.jsonl}
MEMOMAN_MAX_BLOCK_LOG2=${MEMOMAN_MAX_BLOCK_LOG2:-20}
MEMOMAN_SL_LOG2=${MEMOMAN_SL_LOG2:-4}
if ! [[ "$RUNS" =~ ^[1-9][0-9]*$ ]]; then echo "RUNS must be a positive integer" >&2; exit 2; fi
bench/fetch.sh tlsf >&2
mkdir -p build/scene-stream "$(dirname "$RESULT_FILE")"
"$CC" -O3 -DNDEBUG -Wall -Wextra -Werror -std=c99 -Isrc -Ibench/third_party/tlsf \
  -DMEMOMAN_MAX_BLOCK_LOG2="$MEMOMAN_MAX_BLOCK_LOG2" -DMEMOMAN_SL_LOG2="$MEMOMAN_SL_LOG2" ${MEMOMAN_CFLAGS:-} \
  bench/scene_stream.c src/memoman.c bench/third_party/tlsf/tlsf.c \
  -o build/scene-stream/scene_stream >&2
: > "$RESULT_FILE"
for ((run=1; run<=RUNS; run++)); do
  build/scene-stream/scene_stream "$((run%2))" | tee -a "$RESULT_FILE"
done
echo "result: $RESULT_FILE" >&2
