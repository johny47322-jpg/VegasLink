#!/bin/bash
# make_release.sh VERSION OUT [--publish OWNER/REPO]
#
# Builds a VegasLink release for the public releases repository: both CPU builds stamped with VERSION
# (the updater compares it), each zipped with the FFmpeg DLLs, their license and source notice, and a
# manifest.json of SHA-256s the updater checks every download against. No game files go in: the builds
# are made from the developer's own copy of the game (GAME), and players install theirs with VegasLink's
# setup window.
#
#   GAME=/path/to/game MINGW=/path/to/llvm-mingw XR=/path/to/XenonRecomp \
#   FFMPEG=/path/to/ffmpeg-out (bin/avcodec-61.dll, bin/avutil-59.dll) FFSRC=/path/to/ffmpeg-7.1 \
#   port/tools/make_release.sh v0.1.0 dist [--publish johny47322-jpg/VegasLink]
set -euo pipefail
VERSION="$1"; OUT="$(mkdir -p "$2" && cd "$2" && pwd)"; PUBLISH="${4:-}"
[ "${3:-}" = "--publish" ] || PUBLISH=""
HERE="$(cd "$(dirname "$0")/.." && pwd)"; ROOT="$(cd "$HERE/.." && pwd)"
: "${GAME:?the developer game folder with default.xex and default.xexp}" "${MINGW:?llvm-mingw}" "${XR:?XenonRecomp}" "${FFMPEG:?FFmpeg's Windows build}" "${FFSRC:?FFmpeg's source}"
case "$VERSION" in dev|"") echo "a release needs a version (not dev)" >&2; exit 1 ;; esac
BUILD_V3="${BUILD_V3:-$HOME/native-win-v3}" BUILD_COMPAT="${BUILD_COMPAT:-$HOME/native-win-tu}"

echo "== building $VERSION"
VEGAS_RELEASE="$VERSION" TARGET=windows MINGW="$MINGW" "$HERE/build.sh" "$GAME" "$XR" "$BUILD_V3" > "$OUT/build-v3.log" 2>&1
VEGAS_RELEASE="$VERSION" MARCH=x86-64-v2 TARGET=windows MINGW="$MINGW" "$HERE/build.sh" "$GAME" "$XR" "$BUILD_COMPAT" > "$OUT/build-compat.log" 2>&1

sha() { sha256sum "$1" | cut -d' ' -f1; }
# (the zip: VegasLink.exe and its DLLs, and the notices in licenses\ - nothing else in the player's folder)
stage="$OUT/stage"; rm -rf "$stage"; mkdir -p "$stage/licenses"
cat > "$stage/licenses/NOTICE.txt" <<EOF
VegasLink $VERSION

VegasLink runs Tom Clancy's Rainbow Six Vegas (Xbox 360) on Windows. It contains no game files:
start VegasLink.exe and its setup installs them from your own copy of the game (your disc image and
the game's title update). VegasLink is a fan project, not affiliated with or endorsed by Ubisoft or
Microsoft; Rainbow Six and Xbox are trademarks of their owners.

avcodec-61.dll and avutil-59.dll are FFmpeg 7.1 (https://ffmpeg.org), licensed under the GNU Lesser
General Public License 2.1 (COPYING.LGPLv2.1), built with ffmpeg-xma-single-stream-no-hold.patch
applied (ffmpeg-build.sh is the recipe). FFmpeg's source: https://ffmpeg.org/releases/ffmpeg-7.1.tar.xz.
They are separate files so you can replace them with your own build.

mspack-lzx.dll is the LZX decompressor of libmspack 0.11alpha (https://www.cabextract.org.uk/libmspack/,
source as used: https://github.com/kyz/libmspack/tree/305907723a4e7ab2018e58040059ffb5e77db837), licensed
under the GNU Lesser General Public License 2.1 (COPYING.LGPLv2.1), built unmodified from its lzxd.c. It is
a separate file so you can replace it with your own build.

See THIRD-PARTY-NOTICES.md for the other open-source code compiled into VegasLink.exe.
EOF
cp "$FFSRC/COPYING.LGPLv2.1" "$stage/licenses/"
cp "$HERE/third_party/ffmpeg/patches/xma-single-stream-no-hold.patch" "$stage/licenses/ffmpeg-xma-single-stream-no-hold.patch"
cp "$HERE/tools/build_ffmpeg.sh" "$stage/licenses/ffmpeg-build.sh"
cp "$FFMPEG/bin/avcodec-61.dll" "$FFMPEG/bin/avutil-59.dll" "$stage/"
cp "$ROOT/THIRD-PARTY-NOTICES.md" "$stage/licenses/" 2>/dev/null || cp "$ROOT/public/THIRD-PARTY-NOTICES.md" "$stage/licenses/"

json_builds=""
for flavor in v3 compat; do
  dir="$OUT/$flavor"; rm -rf "$dir"; mkdir -p "$dir"
  cp -r "$stage"/* "$dir/"
  if [ $flavor = v3 ]; then b="$BUILD_V3"; zipname=VegasLink.zip; else b="$BUILD_COMPAT"; zipname=VegasLink-compat.zip; fi
  cp "$b/VegasLink.exe" "$b/mspack-lzx.dll" "$dir/"
  grep -aq "$VERSION" "$dir/VegasLink.exe" || { echo "$flavor build isn't stamped $VERSION" >&2; exit 1; }
  rm -f "$OUT/$zipname"; (cd "$dir" && zip -q -X -9 -r "$OUT/$zipname" VegasLink.exe avcodec-61.dll avutil-59.dll mspack-lzx.dll licenses)
  files=""
  for f in VegasLink.exe avcodec-61.dll avutil-59.dll mspack-lzx.dll; do files+="${files:+, }\"$f\": \"$(sha "$dir/$f")\""; done
  json_builds+="${json_builds:+,
    }\"$flavor\": {\"asset\": \"$zipname\", \"sha256\": \"$(sha "$OUT/$zipname")\", \"files\": {$files}}"
done
cat > "$OUT/manifest.json" <<EOF
{
  "version": "$VERSION",
  "builds": {
    $json_builds
  }
}
EOF
rm -rf "$stage" "$OUT/v3" "$OUT/compat"
# (a last look: nothing from the game in the packages)
for z in "$OUT"/VegasLink*.zip; do
  if unzip -l "$z" | grep -iqE "\.(xex|xexp|xxx|upk|iso)$|default\.xex"; then echo "$z holds a game file: stopping" >&2; exit 1; fi
done
ls -la "$OUT"
cat "$OUT/manifest.json"

if [ -n "$PUBLISH" ]; then
  echo "== publishing $VERSION to $PUBLISH"
  # (PRERELEASE=1: marked a pre-release - the updater still takes it)
  gh release create "$VERSION" --repo "$PUBLISH" --title "VegasLink $VERSION" --notes-file "${NOTES:-/dev/null}" \
    ${PRERELEASE:+--prerelease} \
    "$OUT/VegasLink.zip" "$OUT/VegasLink-compat.zip" "$OUT/manifest.json"
fi
