#!/bin/bash
# build_ffmpeg.sh SRC OUT MINGW - builds FFmpeg's avcodec and avutil DLLs for Windows with only the XMA
# decoders (VegasLink's audio: port/runtime/audio.cpp loads them at run time). SRC: an FFmpeg 7.1 checkout.
set -euo pipefail
SRC="$1"; OUT="$2"; MINGW="${3:?the path to llvm-mingw}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
# VegasLink's change to FFmpeg (LGPL: the patch is its source): a single XMA stream's samples aren't held back
for p in "$HERE"/third_party/ffmpeg/patches/*.patch; do
  patch -d "$SRC" -p1 -N --dry-run -s < "$p" >/dev/null 2>&1 && patch -d "$SRC" -p1 -N -s < "$p"
done
mkdir -p "$OUT/build" && cd "$OUT/build"
PATH="$MINGW/bin:$PATH" "$SRC/configure" --prefix="$OUT" --target-os=mingw32 --arch=x86_64 \
  --cross-prefix=x86_64-w64-mingw32- --cc=x86_64-w64-mingw32-clang --enable-shared --disable-static \
  --disable-everything --enable-decoder=xma1,xma2,wmapro --disable-programs --disable-doc --disable-avformat \
  --disable-swscale --disable-swresample --disable-avfilter --disable-avdevice --disable-network --disable-debug
PATH="$MINGW/bin:$PATH" make -j"$(nproc)"
PATH="$MINGW/bin:$PATH" make install
echo "DLLs: $OUT/bin/avcodec-61.dll $OUT/bin/avutil-59.dll"
