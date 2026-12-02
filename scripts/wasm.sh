#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# 32-bit gate (`make check-wasm`): builds the unit tests and the op fuzzer, in every layout, for
# wasm32 (WASI) and runs them under wasmtime. wasm32 is ILP32, so this runs
# memoman with a 4-byte size_t and 4-byte alignment, the configuration no
# x86-64 build exercises.
#
# The tools (wasi-sdk: clang + WASI libc; wasmtime: the runtime) are downloaded
# on first use from pinned, checksummed releases (scripts/wasm_tools.sh).
#
# Env:
#   FUZZ_SECONDS=N   seconds of fuzzing (default 5)
set -uo pipefail

cd "$(dirname "$0")/.."

FUZZ_SECONDS=${FUZZ_SECONDS:-5}
OUT=build/wasm
# shellcheck source=scripts/wasm_tools.sh
. scripts/wasm_tools.sh || exit 2

CC=$WASI_CC
# test_regress_pool_size needs <sys/mman.h>: WASI emulates it with malloc, and the multi-GiB mappings fail,
# which that test treats as a skip on 32-bit.
BASE="-std=c99 -Wall -Wextra -Werror -Isrc -D_WASI_EMULATED_MMAN"
# Several tests put pools of 128 KiB and more on the stack: give them Linux's default 8 MiB instead of
# wasm-ld's 64 KiB.
LIBS="-lwasi-emulated-mman -Wl,-z,stack-size=8388608"
run() { "$WASMTIME/wasmtime" run "$@"; }

rm -rf "$OUT"
pass=0
failures=()
check() { # <name> <log> <command...>
  local name=$1 log=$2
  shift 2
  if "$@" >"$log" 2>&1; then
    [[ $name == *:build ]] || pass=$((pass + 1))
    return 0
  fi
  failures+=("$name")
  printf '  FAIL  %-40s log: %s\n' "$name" "$log"
  tail -n 15 "$log" | sed 's/^/        /'
  return 1
}

# The default layout at -O0 and -O2, then every other layout (scripts/layouts.sh) at -O2.
# shellcheck source=scripts/layouts.sh
. scripts/layouts.sh
declare -A FLAGS=([O0]="-O0" [O2]="-O2")
for l in "${LAYOUTS[@]}"; do FLAGS[$l]="-O2 ${LAYOUT_FLAGS[$l]}"; done
tests=()
for src in tests/test_*.c; do
  t=$(basename "$src" .c)
  [ "$t" = test_soak ] || tests+=("$t")
done

for cfg in O0 O2 "${LAYOUTS[@]}"; do
  mkdir -p "$OUT/$cfg"
  echo "[wasm32 $cfg] unit tests"
  for t in $(layout_tests "$cfg" "${tests[@]}"); do
    bin=$OUT/$cfg/$t.wasm
    # shellcheck disable=SC2086
    check "$cfg:$t:build" "$OUT/$cfg/$t.build.log" $CC $BASE ${FLAGS[$cfg]} "tests/$t.c" -o "$bin" $LIBS &&
      check "$cfg:$t" "$OUT/$cfg/$t.log" run "$bin"
  done
  [ "$cfg" = O0 ] && continue
  echo "[wasm32 $cfg] fuzz ${FUZZ_SECONDS}s"
  # shellcheck disable=SC2086
  check "$cfg:fuzz:build" "$OUT/$cfg/fuzz.build.log" $CC $BASE ${FLAGS[$cfg]} tests/fuzz/fuzz_ops.c src/memoman.c \
    -o "$OUT/$cfg/fuzz.wasm" $LIBS &&
    check "$cfg:fuzz" "$OUT/$cfg/fuzz.log" run "$OUT/$cfg/fuzz.wasm" "$FUZZ_SECONDS"
  tail -n 1 "$OUT/$cfg/fuzz.log" 2>/dev/null | sed 's/^/  /'
done

echo
echo "check-wasm: $pass passed, ${#failures[@]} failed"
[ ${#failures[@]} -eq 0 ]
