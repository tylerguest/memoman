#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# The pre-push gate (`make check`). Builds every configuration into
# build/check/<config>/ (never touches tests/bin) and runs:
#   1. unit tests at -O0, -O2, -O3 -flto, ASan+UBSan and ThreadSanitizer, in every configuration of
#      scripts/layouts.sh, and as 32-bit x86 under ASan+UBSan if gcc-multilib is installed
#   2. framework self-tests (must fail: they prove broken tests are caught)
#   3. the op fuzzer under ASan+UBSan and at -O2
#   4. multi_heap under ThreadSanitizer
#   5. the example workloads (scripts/run_examples.sh)
#   6. a short randomized soak
#   7. packaging: `make install` into build/check, a program built against it with pkg-config, the library
#      built by clang with -Werror, and (if clang-cl is installed) memoman.c in MSVC mode, 64- and 32-bit
#
# Known failures are listed in XFAIL with the regression or issue they track.
# They are reported but don't fail the gate; one that starts passing does fail
# it, so the list has to be updated together with the fix.
#
# Env:
#   FUZZ_SECONDS=N   seconds per fuzz configuration (default 10)
#   JOBS=N           parallel test processes (default: nproc)
set -uo pipefail

cd "$(dirname "$0")/.."

FUZZ_SECONDS=${FUZZ_SECONDS:-10}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
CC=${CC:-gcc}
OUT=build/check
BASE="-Wall -Wextra -Werror -std=c99 -Isrc"

# name|reason
XFAIL=()

declare -A CONFIG=(
  [O0]="-O0 -g"
  [O2]="-O2 -DNDEBUG"
  [O3lto]="-O3 -flto -DNDEBUG"
  [asan]="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
  [tsan]="-O1 -g -fsanitize=thread"
)
CONFIGS=(O0 O2 O3lto asan tsan)
# shellcheck source=scripts/layouts.sh
. scripts/layouts.sh
for l in "${LAYOUTS[@]}"; do CONFIG[$l]="-O2 -DNDEBUG ${LAYOUT_FLAGS[$l]}"; done
CONFIGS+=("${LAYOUTS[@]}")
# Native 32-bit x86 under ASan+UBSan, where 32-bit glibc is installed (Ubuntu: gcc-multilib).
FUZZ_CONFIGS=(asan O2 "${LAYOUTS[@]}")
if echo 'int main(void) { return 0; }' | $CC -m32 -x c - -o /dev/null 2>/dev/null; then
  CONFIG[m32]="-m32 ${CONFIG[asan]}"
  CONFIGS+=(m32)
  FUZZ_CONFIGS+=(m32)
else
  echo "note: no 32-bit x86 toolchain (gcc-multilib), m32 skipped"
fi

export ASAN_OPTIONS="detect_leaks=1:abort_on_error=0:halt_on_error=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
export TSAN_OPTIONS="halt_on_error=1:exitcode=66"

pass=0
fail=0
xfail=0
failures=()

xfail_reason() {
  local entry
  for entry in "${XFAIL[@]}"; do
    if [ "${entry%%|*}" = "$1" ]; then
      echo "${entry#*|}"
      return 0
    fi
  done
  return 1
}

# result <name> <exit-status> <logfile>
result() {
  local name=$1 status=$2 log=$3 reason
  if reason=$(xfail_reason "$name"); then
    if [ "$status" -ne 0 ]; then
      xfail=$((xfail + 1))
      printf '  XFAIL %-34s (%s)\n' "$name" "$reason"
    else
      fail=$((fail + 1))
      failures+=("$name")
      printf '  XPASS %-34s now passes: remove it from XFAIL in scripts/check.sh\n' "$name"
    fi
  elif [ "$status" -eq 0 ]; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    failures+=("$name")
    printf '  FAIL  %-34s exit %s, log: %s\n' "$name" "$status" "$log"
    tail -n 15 "$log" | sed 's/^/        /'
  fi
}

compile() { # <out> <flags> <sources...>
  local out=$1 flags=$2
  shift 2
  # shellcheck disable=SC2086
  $CC $BASE $flags -o "$out" "$@" -pthread
}

rm -rf "$OUT"
mkdir -p "$OUT"
start=$(date +%s)

# 0. Memory Lab must keep its outline-based text renderer.
echo "[ui] Memory Lab text renderer regression"
log=$OUT/memoman_lab_text_renderer.log
if tests/test_memoman_lab_text_renderer.sh >"$log" 2>&1; then
  result "ui:memoman-lab-text" 0 "$log"
else
  result "ui:memoman-lab-text" 1 "$log"
fi

# 1. Unit tests in every configuration.
tests=()
for src in tests/test_*.c; do
  [ "$src" = tests/test_soak.c ] && continue
  tests+=("$(basename "$src" .c)")
done

for cfg in "${CONFIGS[@]}"; do
  dir=$OUT/$cfg
  mkdir -p "$dir"
  mapfile -t cfg_tests < <(layout_tests "$cfg" "${tests[@]}")
  echo "[$cfg] building ${#cfg_tests[@]} tests"
  build_failed=0
  for t in "${cfg_tests[@]}"; do
    if ! compile "$dir/$t" "${CONFIG[$cfg]}" tests/$t.c 2>"$dir/$t.build.log"; then
      result "$cfg:$t:build" 1 "$dir/$t.build.log"
      build_failed=1
    fi
  done
  [ $build_failed -eq 0 ] || continue
  printf '%s\n' "${cfg_tests[@]}" |
    xargs -P "$JOBS" -I{} sh -c "timeout 300 '$dir/{}' >'$dir/{}.log' 2>&1; echo \$? >'$dir/{}.status'"
  for t in "${cfg_tests[@]}"; do
    result "$cfg:$t" "$(cat "$dir/$t.status")" "$dir/$t.log"
  done
done

# 2. Framework self-tests: each must exit non-zero.
mkdir -p "$OUT/selftest"
echo "[selftest] framework must catch broken tests"
for src in tests/selftest/*.c; do
  t=$(basename "$src" .c)
  log=$OUT/selftest/$t.log
  if compile "$OUT/selftest/$t" "${CONFIG[O0]}" "$src" >"$log" 2>&1; then
    timeout 60 "$OUT/selftest/$t" >>"$log" 2>&1
    status=$?
    # Inverted: success means the framework failed to notice the problem.
    if [ $status -ne 0 ] && [ $status -ne 124 ]; then result "selftest:$t" 0 "$log"; else result "selftest:$t" 1 "$log"; fi
  else
    result "selftest:$t:build" 1 "$log"
  fi
done

# 3. Fuzzer.
mkdir -p "$OUT/fuzz"
for cfg in "${FUZZ_CONFIGS[@]}"; do
  echo "[fuzz:$cfg] ${FUZZ_SECONDS}s"
  log=$OUT/fuzz/$cfg.log
  if compile "$OUT/fuzz/fuzz_ops_$cfg" "${CONFIG[$cfg]}" tests/fuzz/fuzz_ops.c src/memoman.c >"$log" 2>&1; then
    timeout $((FUZZ_SECONDS + 120)) "$OUT/fuzz/fuzz_ops_$cfg" "$FUZZ_SECONDS" >>"$log" 2>&1
    result "fuzz:$cfg" $? "$log"
    grep -h '^OK' "$log" | sed 's/^/  /'
  else
    result "fuzz:$cfg:build" 1 "$log"
  fi
done

# 4. multi_heap under ThreadSanitizer: the reliable signal for the registry race.
mkdir -p "$OUT/tsan_examples"
echo "[tsan] multi_heap"
log=$OUT/tsan_examples/multi_heap.log
if compile "$OUT/tsan_examples/multi_heap" "${CONFIG[tsan]}" examples/multi_heap.c src/memoman.c >"$log" 2>&1; then
  timeout 300 "$OUT/tsan_examples/multi_heap" >>"$log" 2>&1
  status=$?
  # multi_heap isolates each scenario in a child and always exits 0, so read its verdict.
  if [ $status -eq 0 ] && ! tail -n 1 "$log" | grep -q '"all_ok": *true'; then status=1; fi
  result "tsan:multi_heap" $status "$log"
else
  result "tsan:multi_heap:build" 1 "$log"
fi

# 5. Example workloads (exit non-zero on integrity or validation errors).
echo "[examples] scripts/run_examples.sh"
log=$OUT/examples.log
OUT=$OUT/examples.jsonl scripts/run_examples.sh >"$log" 2>&1
result "examples" $? "$log"

# 6. Short randomized soak (#11).
echo "[soak] 10s"
log=$OUT/soak.log
if compile "$OUT/test_soak" "${CONFIG[O2]}" tests/test_soak.c >"$log" 2>&1; then
  MM_SOAK_SECONDS=10 timeout 60 "$OUT/test_soak" >>"$log" 2>&1
  result "soak" $? "$log"
else
  result "soak:build" 1 "$log"
fi

# 7. Packaging (#10).
echo "[package] install + pkg-config"
prefix=$PWD/$OUT/prefix
log=$OUT/package.log
rm -rf "$prefix"
{
  make --no-print-directory install PREFIX="$prefix" CC="$CC" &&
    printf '#include <memoman.h>\nstatic _Alignas(16) unsigned char a[65536];\nint main(void) {\n  mm_t m = mm_create_with_pool(a, sizeof a);\n  mm_free(m, mm_malloc(m, 100));\n  return !mm_validate(m);\n}\n' >"$prefix/use.c" &&
    # shellcheck disable=SC2046
    $CC -std=c11 "$prefix/use.c" $(PKG_CONFIG_PATH=$prefix/lib/pkgconfig pkg-config --cflags --libs memoman) -o "$prefix/use" &&
    "$prefix/use"
} >"$log" 2>&1
result "package:install" $? "$log"
if command -v clang >/dev/null; then
  log=$OUT/package_clang.log
  clang -std=c99 -Wall -Wextra -Werror -O2 -Isrc -c src/memoman.c -o "$OUT/memoman_clang.o" >"$log" 2>&1
  result "package:clang" $? "$log"
fi
if command -v clang-cl >/dev/null; then
  # No Windows SDK here: a stub string.h, and builtins hidden so the MSVC intrinsics path is the one compiled.
  mkdir -p "$OUT/msvc"
  printf '#pragma once\n#include <stddef.h>\nvoid* memcpy(void*, const void*, size_t);\nvoid* memset(void*, int, size_t);\n' >"$OUT/msvc/string.h"
  for m in 64 32; do
    clang-cl -m$m /c /W4 /WX -U__clang__ -U__GNUC__ /Isrc "/I$OUT/msvc" src/memoman.c \
      "/Fo$OUT/msvc/memoman$m.obj" >"$OUT/msvc/$m.log" 2>&1
    result "package:msvc$m" $? "$OUT/msvc/$m.log"
  done
fi

echo
printf 'check: %d passed, %d failed, %d expected failures (%ds)\n' \
  "$pass" "$fail" "$xfail" $(($(date +%s) - start))
if [ $fail -gt 0 ]; then
  printf '  failed: %s\n' "${failures[@]}"
  exit 1
fi
