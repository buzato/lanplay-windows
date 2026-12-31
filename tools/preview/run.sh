#!/bin/bash
# Draws LANPlay's screens with sample data on the Mac (needs Homebrew's sdl3 and scripts/build-deps.sh):
#   tools/preview/run.sh <covers folder> <output folder> [width height]
set -euo pipefail
cd "$(dirname "$0")/../.."
IMGUI=deps/src/imgui-1.93.1 OUT=build/preview
mkdir -p "$OUT" "$2"
FLAGS="-std=c++20 -O1 -g -Wall -I$IMGUI -I$IMGUI/backends $(pkg-config --cflags sdl3)"
pids=()
for f in src/ui.cpp src/screens.cpp tools/preview/preview.cpp $IMGUI/imgui.cpp $IMGUI/imgui_draw.cpp $IMGUI/imgui_tables.cpp \
         $IMGUI/imgui_widgets.cpp $IMGUI/backends/imgui_impl_sdlrenderer3.cpp; do
  o="$OUT/$(basename "$f" .cpp).o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ src/ui.hpp -nt "$o" ] || [ src/screens.hpp -nt "$o" ]; then clang++ $FLAGS -c "$f" -o "$o" & pids+=($!); fi
done
for p in "${pids[@]+"${pids[@]}"}"; do wait "$p"; done
clang++ "$OUT"/*.o -o "$OUT/preview" $(pkg-config --libs sdl3)
status=0
"$OUT/preview" "$@" || status=$?
for f in "$2"/*.bmp; do sips -s format png "$f" --out "${f%.bmp}.png" >/dev/null & done; wait
rm -f "$2"/*.bmp
exit $status
