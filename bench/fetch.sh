#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Downloads the allocators memoman is compared against into bench/third_party/.
# Nothing third-party is kept in the repo: every source is pinned to a version
# and checked against its SHA-256 before use. rlsf is fetched by cargo from
# crates.io (pinned in bench/rlsf_ffi/Cargo.toml) when bench/run.sh builds it.
set -euo pipefail

cd "$(dirname "$0")"
DEST=third_party
mkdir -p "$DEST"
ONLY=("$@")

# name|url|sha256|archive-subdir (empty for a single file)
SOURCES=(
  "tlsf|https://github.com/mattconte/tlsf/archive/deff9ab509341f264addbd3c8ada533678591905.tar.gz|df67543d45ad5e67d96168b54022a0f4803f8d5ae9770d398e20dd9a0e2934d6|tlsf-deff9ab509341f264addbd3c8ada533678591905"
  "o1heap|https://github.com/pavel-kirienko/o1heap/archive/refs/tags/3.0.0.tar.gz|09adc81af534333ec16fb496581ea096b75cd62b92399978a845fbe51d26a19c|o1heap-3.0.0"
  "umm_malloc|https://github.com/rhempel/umm_malloc/archive/refs/tags/v1.1.2.tar.gz|46e17e1cca3940a0ac126f7f1e0249cc777e6622763ee5cc45ad68f9e04b5fba|umm_malloc-1.1.2"
  "dlmalloc|https://gee.cs.oswego.edu/pub/misc/malloc.c|be7be56b40b4b31417e74e77687f9b96127ea6cae534cf236aee40a4c739508d|"
)

for entry in "${SOURCES[@]}"; do
  IFS='|' read -r name url sha subdir <<<"$entry"
  if ((${#ONLY[@]})); then
    selected=0
    for want in "${ONLY[@]}"; do [[ "$want" == "$name" ]] && selected=1; done
    ((selected)) || continue
  fi
  if [ -f "$DEST/$name/.sha256" ] && [ "$(cat "$DEST/$name/.sha256")" = "$sha" ]; then
    continue
  fi
  echo "fetching $name"
  tmp=$(mktemp -d)
  curl -sSfL --retry 3 -o "$tmp/download" "$url"
  got=$(sha256sum "$tmp/download" | cut -d' ' -f1)
  if [ "$got" != "$sha" ]; then
    echo "error: $name checksum mismatch (expected $sha, got $got)" >&2
    rm -rf "$tmp"
    exit 1
  fi
  rm -rf "${DEST:?}/$name"
  mkdir -p "$DEST/$name"
  if [ -n "$subdir" ]; then
    tar -xzf "$tmp/download" -C "$tmp"
    cp -r "$tmp/$subdir/." "$DEST/$name/"
  else
    cp "$tmp/download" "$DEST/$name/$(basename "$url")"
  fi
  echo "$sha" >"$DEST/$name/.sha256"
  rm -rf "$tmp"
done
if ((${#ONLY[@]})); then echo "third-party sources ready: ${ONLY[*]} in bench/$DEST";
else echo "third-party sources ready in bench/$DEST"; fi
