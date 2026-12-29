#!/bin/bash
# Usage: ./build.sh [output-dir] [extra compiler flags, e.g. -fsanitize=thread]
set -euo pipefail
cd "$(dirname "$0")"
OUT="${1:-build}"; mkdir -p "$OUT"; FLAGS=("${@:2}")
K=../../Sources/CDunneAudioKit; C="$K/DunneCore/Common"; S="$K/DunneCore/Sampler"
sed -n '/^namespace {/,/^uint32_t akSampleStreamUnderrunCount/p' "$K/SamplerDSP.mm" | sed '$d' \
  | grep -v 'printf("\[SampleCache\]' > "$OUT/loaders_extracted.inc"
I=(-I"$OUT" -I"$K/include" -I"$C" -I"$S")
for f in "$S"/Wavpack/*.c; do clang -O2 -g -w ${FLAGS[@]+"${FLAGS[@]}"} "${I[@]}" -c "$f" -o "$OUT/$(basename "$f" .c).o"; done
clang++ -std=c++14 -O2 -g -Wall -Wno-import-preprocessor-directive-pedantic ${FLAGS[@]+"${FLAGS[@]}"} "${I[@]}" \
  main.cpp "$S"/*.cpp "$C"/*.cpp "$OUT"/*.o -o "$OUT/stream-test"
echo "built $OUT/stream-test"
