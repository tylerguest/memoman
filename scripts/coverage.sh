#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

cd "$(dirname "$0")/.."
if ! command -v gcovr >/dev/null; then
  echo "make coverage requires gcovr (see README.md)" >&2
  exit 1
fi
out=build/coverage
mkdir -p "$out/bin" "$out/report"
# GCC accumulates counters across runs. Start each report from zero.
find "$out/bin" -maxdepth 1 -name '*.gcda' -type f -delete
if ! make --no-print-directory run CC=gcc BIN_DIR=build/coverage/bin \
  CFLAGS="-Wall -Wextra -std=c99 -Isrc -O0 -g --coverage -fprofile-abs-path" >"$out/tests.log" 2>&1; then
  tail -n 40 "$out/tests.log" >&2
  exit 1
fi

# Tests include memoman.c in separate translation units. gcovr merges the
# source coverage so each branch is counted once across the suite.
gcovr --filter '^src/memoman[.]c$' --txt-metric branch \
  --txt "$out/report/summary.txt" \
  --html-details "$out/report/index.html" \
  --json-summary "$out/report/summary.json" "$out/bin"
python3 - "$out/report/summary.json" <<'PYTHON'
import json
import sys

with open(sys.argv[1]) as report:
    coverage = json.load(report)
if not coverage["branch_total"]:
    sys.exit("No allocator branch coverage data was collected")
PYTHON
cat "$out/report/summary.txt"
