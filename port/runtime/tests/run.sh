#!/bin/bash
# run.sh PPC_DIR SIMDE_DIR - builds and runs runtime_test.cpp (Linux; the
# runtime's threads, synchronization and files, without the game).
# PPC_DIR: a XenonRecomp output directory (only its headers are used);
# SIMDE_DIR: XenonRecomp's thirdparty/simde.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
RT="$(dirname "$HERE")"
OUT="${TMPDIR:-/tmp}/vegaslink_runtime_test"
${CXX:-clang++} -std=c++20 -O1 -g -pthread -I "$1" -I "$2" -I "$RT" \
  "$HERE/runtime_test.cpp" "$RT/objects.cpp" "$RT/files.cpp" "$RT/rtl.cpp" "$RT/xam.cpp" "$RT/xam_content.cpp" "$RT/net.cpp" "$RT/gpu.cpp" "$RT/audio.cpp" "$RT/kernel.cpp" "$RT/memory.cpp" "$RT/host.cpp" "$RT"/../gpu/{soft,present,d3d11,xenos_shader,xenos_interp,xenos_texture}.cpp \
  -o "$OUT"
"$OUT"
# the player's name and XUID (player.h)
${CXX:-clang++} -std=c++17 -O1 "$HERE/player_test.cpp" -o "$OUT.player"
"$OUT.player"
