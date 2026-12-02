# SPDX-License-Identifier: MIT
# Configurations that `make check` and `make check-wasm` run besides the default: the unit tests and the fuzzer
# at -O2. Layouts (REVIEW.md #20), and the portable bit scans (#10). Sourced by scripts/check.sh and wasm.sh.

LAYOUTS=()
declare -A LAYOUT_FLAGS LAYOUT_SKIP
layout() { # <name> <compiler flags> [tests to skip]
  LAYOUTS+=("$1")
  LAYOUT_FLAGS[$1]=$2
  LAYOUT_SKIP[$1]=" $(echo ${3:-}) "
}

layout word_align "-DMEMOMAN_ALIGN=sizeof(size_t)"
layout sl16 "-DMEMOMAN_SL_LOG2=4"
layout portable "-DMEMOMAN_NO_BUILTINS"
# A 64 KiB max block rejects the larger pools and requests these tests use (#37 would allow the pools).
layout small "-DMEMOMAN_MAX_BLOCK_LOG2=16 -DMEMOMAN_SL_LOG2=4" "test_alignment test_edge_coverage
  test_fragmentation test_guards_edge test_lifecycle test_overflow test_overheads test_pool_handles
  test_pool_tracking test_realloc test_realloc_grow_inplace test_realloc_shrink_inplace
  test_regress_memalign_overflow test_smoke test_walk_validate_pool"

# layout_tests <config> <tests...>: the tests a config runs (all of them unless it is a layout that skips some).
layout_tests() {
  local skip=${LAYOUT_SKIP[$1]:- } t
  shift
  for t in "$@"; do [[ $skip == *" $t "* ]] || echo "$t"; done
}
