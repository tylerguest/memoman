# SPDX-License-Identifier: MIT
#
# Sourced by scripts/wasm.sh and bench/run.sh: fetches the pinned wasm tools on
# first use into toolchains/ (git-ignored; `make clean` keeps it) and sets
#   WASI       wasi-sdk (clang + WASI libc + wasm-ld + llvm-size)
#   WASMTIME   wasmtime (the WASI runtime)
#   WASI_CC    clang command line for wasm32-wasip1
# Returns non-zero if a tool can't be fetched. Linux x86_64 only; needs curl.
# shellcheck shell=bash

TOOLS=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/toolchains
WASI=$TOOLS/wasi-sdk-34.0-x86_64-linux
WASMTIME=$TOOLS/wasmtime-v51.0.0-x86_64-linux

fetch() { # <dir> <url> <sha256>: unpack the release archive into toolchains/<dir>
  local dir=$1 url=$2 sha=$3 tmp
  [ -d "$dir" ] && return 0
  [ "$(uname -sm)" = "Linux x86_64" ] || { echo "error: wasm tools are only fetched for Linux x86_64" >&2; return 1; }
  echo "fetching $(basename "$dir")"
  tmp=$(mktemp -d)
  curl -sSfL --retry 3 -o "$tmp/archive" "$url" || { rm -rf "$tmp"; return 1; }
  if [ "$(sha256sum "$tmp/archive" | cut -d' ' -f1)" != "$sha" ]; then
    echo "error: $(basename "$dir") checksum mismatch" >&2
    rm -rf "$tmp"
    return 1
  fi
  mkdir -p "$TOOLS"
  tar -xf "$tmp/archive" -C "$TOOLS"
  rm -rf "$tmp"
}
fetch "$WASI" https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-34/wasi-sdk-34.0-x86_64-linux.tar.gz \
  b761e3a0721dbae9c09a0059e5fdb2bf917d1b4a8a7b430fb3b5aafb0984b2c4 || return 1
fetch "$WASMTIME" https://github.com/bytecodealliance/wasmtime/releases/download/v51.0.0/wasmtime-v51.0.0-x86_64-linux.tar.xz \
  a18020674fac4107f329bc9ed720ea9c88e4b30a61e8a527787bcce051123d32 || return 1
WASI_CC="$WASI/bin/clang --target=wasm32-wasip1 --sysroot=$WASI/share/wasi-sysroot"

