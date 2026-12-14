#!/usr/bin/env sh
# SPDX-License-Identifier: MIT
# Guard the Memory Lab against reintroducing fixed-size Raylib bitmap fonts.
set -eu

app=extras/memoman_lab.c
cmake=bench/raylib/CMakeLists.txt

grep -Fq '#include <pango/pangocairo.h>' "$app"
grep -Fq 'cairo_image_surface_create_for_data' "$app"
grep -Fq 'pango_cairo_show_layout' "$app"
grep -Fq 'pango_font_description_set_absolute_size' "$app"
grep -Fq 'PkgConfig::PANGOCAIRO' "$cmake"

if grep -Eq '(^|[^[:alnum:]_])(LoadFontEx|LoadFontFromMemory|DrawTextEx|DrawText)[[:space:]]*\(' "$app"; then
  echo "Memory Lab text must stay on the Pango/Cairo outline renderer." >&2
  exit 1
fi

echo "Memory Lab uses outline-based Pango/Cairo text rendering."
