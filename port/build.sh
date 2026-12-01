#!/bin/bash
# build.sh - the install step: builds VegasLink from the player's own game
# files. Everything taken from the game is generated here, on their machine;
# the repository and anything distributed contain none of it.
#
#   port/build.sh GAME_DIR XENONRECOMP_DIR [OUT_DIR]
#
# GAME_DIR: the launcher's output (with default.xex). XENONRECOMP_DIR: a
# XenonRecomp checkout with re/decomp/xenonrecomp/*.patch applied and built
# (XenonAnalyse, XenonRecomp). OUT_DIR (default port/out): the generated code
# and the VegasLink executable. CXX picks the compiler (default clang++);
# TARGET=windows cross-compiles with llvm-mingw (MINGW=/path/to/llvm-mingw).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$HERE")"
GAME="$(cd "$1" && pwd)"
XR="$(cd "$2" && pwd)"
OUT="$(mkdir -p "${3:-$HERE/out}" && cd "${3:-$HERE/out}" && pwd)"
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
OPT=${OPT:--O2}

echo "== 1. analyse the executable (jump tables)"
mkdir -p "$OUT/gen"
# A title update (default.xexp in the game folder, from the console's TU package: tools/stfs/stfs_extract.py) is
# applied first, and the function list carried over to its relinked executable (port/tools/tu_map.py).
if [ -f "$GAME/default.xexp" ]; then
  echo "   (with the title update: default.xexp)"
  mkdir -p "$OUT/tools"
  M="$XR/thirdparty/libmspack/libmspack/mspack"
  if [ ! -x "$OUT/tools/xex_tool" ] || [ "$HERE/tools/xex_tool.cpp" -nt "$OUT/tools/xex_tool" ]; then
    ${HOST_CC:-clang} -c -O1 -w -I"$M" "$M/lzxd.c" -o "$OUT/tools/lzxd.o"
    ${HOST_CC:-clang} -c -O1 -w "$XR/thirdparty/tiny-AES-c/aes.c" -o "$OUT/tools/aes.o"
    ${HOST_CXX:-clang++} -std=c++20 -O1 -w -I"$XR/XenonUtils" -I"$M" -I"$XR/thirdparty/tiny-AES-c" \
      -I"$XR/thirdparty/TinySHA1" -I"$XR/thirdparty/simde" -o "$OUT/tools/xex_tool" "$HERE/tools/xex_tool.cpp" \
      "$XR/XenonUtils/xex_patcher.cpp" "$XR/XenonUtils/xex.cpp" "$XR/XenonUtils/image.cpp" \
      "$XR/XenonUtils/memory_mapped_file.cpp" "$OUT/tools/lzxd.o" "$OUT/tools/aes.o"
  fi
  if [ ! -s "$OUT/gen/functions.tu.txt" ] || [ "$GAME/default.xexp" -nt "$OUT/gen/functions.tu.txt" ]; then
    rm -f "$OUT/gen/default.xex" "$OUT/gen/switch_tables.toml"
    "$OUT/tools/xex_tool" apply "$GAME/default.xex" "$GAME/default.xexp" "$OUT/gen/default.xex"
    "$XR/build/XenonAnalyse/XenonAnalyse" "$OUT/gen/default.xex" "$OUT/gen/switch_tables.toml" > "$OUT/gen/analyse.log"
    "$OUT/tools/xex_tool" image "$GAME/default.xex" "$OUT/gen/base.img"
    "$OUT/tools/xex_tool" image "$OUT/gen/default.xex" "$OUT/gen/tu.img"
    python3 -I "$HERE/tools/tu_map.py" "$OUT/gen/base.img" "$OUT/gen/tu.img" "$ROOT/re/decomp/data/functions.tsv" \
      "$ROOT/re/decomp/data/extra_entries.tsv" "$ROOT/re/decomp/xenonrecomp/R6V.toml" "$OUT/gen/functions.tu.txt" \
      "$OUT/gen/R6V.tu.toml" "$OUT/gen/tu_map.log" "$OUT/gen/switch_tables.toml"
    rm -f "$OUT/gen/base.img" "$OUT/gen/tu.img"
  fi
else
  rm -f "$OUT/gen/functions.tu.txt" "$OUT/gen/R6V.tu.toml"
  [ -L "$OUT/gen/default.xex" ] || rm -f "$OUT/gen/default.xex" "$OUT/gen/switch_tables.toml"
  ln -sf "$GAME/default.xex" "$OUT/gen/default.xex"
fi
if [ ! -s "$OUT/gen/switch_tables.toml" ]; then
  "$XR/build/XenonAnalyse/XenonAnalyse" "$OUT/gen/default.xex" "$OUT/gen/switch_tables.toml" > "$OUT/gen/analyse.log"
fi
# (the jump tables XenonAnalyse misses - those without a bounds check: port/tools/extra_switches.py)
if [ -s "$OUT/gen/functions.tu.txt" ] && ! grep -q "extra_switches.py" "$OUT/gen/switch_tables.toml"; then
  "$OUT/tools/xex_tool" image "$OUT/gen/default.xex" "$OUT/gen/tu.img"
  python3 -I "$HERE/tools/extra_switches.py" "$OUT/gen/tu.img" 82000000 "$OUT/gen/functions.tu.txt" \
    "$OUT/gen/switch_tables.toml"
  rm -f "$OUT/gen/tu.img"
fi

echo "== 2. recompile it to C++"
python3 -I - "$ROOT" "$OUT/gen" <<'EOF'
import os, re, sys
root, gen = sys.argv[1], sys.argv[2]
tu = os.path.exists(f"{gen}/R6V.tu.toml")
cfg = open(f"{gen}/R6V.tu.toml" if tu else f"{root}/re/decomp/xenonrecomp/R6V.toml").read()
cfg = re.sub(r'file_path = "[^"]*"', 'file_path = "default.xex"', cfg, count=1)
cfg = re.sub(r'out_directory_path = "[^"]*"', 'out_directory_path = "ppc"', cfg)
cfg = re.sub(r'switch_table_file_path = "[^"]*"', 'switch_table_file_path = "switch_tables.toml"', cfg)
open(f"{gen}/R6V.toml", "w").write(cfg)
with open(f"{gen}/functions.txt", "w") as f:                 # (function starts and sizes: addresses only)
    seen = set()
    if tu:                                                    # (carried over to the title update: tu_map.py)
        f.write(open(f"{gen}/functions.tu.txt").read())
        sys.exit(0)
    # the function list, then the entries it lacks (shared tails, thunks, small
    # functions reached through pointers: re/decomp/data/extra_entries.tsv)
    for name in ("functions.tsv", "extra_entries.tsv"):
        for l in open(f"{root}/re/decomp/data/{name}"):
            if l.startswith("0x"):
                p = l.split("\t")
                a = int(p[0], 16)
                if a not in seen:
                    seen.add(a)
                    f.write(f"{a:x} {int(p[1], 16):x}\n")
EOF
recompile() {   # into ppc/, replacing only the files whose content changed (so the compile below stays incremental)
  rm -rf "$OUT/gen/ppc.new" && mkdir -p "$OUT/gen/ppc.new" "$OUT/gen/ppc"
  sed -i 's#^out_directory_path = .*#out_directory_path = "ppc.new"#' "$OUT/gen/R6V.toml"
  (cd "$OUT/gen" && XENON_ONLY_FUNCS=functions.txt "$XR/build/XenonRecomp/XenonRecomp" R6V.toml "$XR/XenonUtils/ppc_context.h" > recomp.log)
  # mftb reads the 360's 50 MHz time base (game/runtime/guest_runtime.cpp), not the host's cycle counter
  for f in "$OUT"/gen/ppc.new/ppc_recomp.*.cpp; do
    if grep -q "__rdtsc()" "$f"; then
      sed -i 's/__rdtsc()/GuestTimeBase()/g; 1i #include <stdint.h>\nuint64_t GuestTimeBase();' "$f"
    fi
  done
  for f in "$OUT"/gen/ppc.new/*; do
    cmp -s "$f" "$OUT/gen/ppc/$(basename "$f")" || cp "$f" "$OUT/gen/ppc/"
  done
  for f in "$OUT"/gen/ppc/*; do [ -e "$OUT/gen/ppc.new/$(basename "$f")" ] || rm -f "$f"; done
  rm -rf "$OUT/gen/ppc.new"
}
recompile
# a branch into the middle of another function (a shared tail) has no function
# to call: give each such target an entry of its own, and recompile again
for pass in 1 2 3; do
  python3 -I - "$OUT/gen" <<'EOF2' || break
import os, re, sys, bisect
gen = sys.argv[1]
funcs = {}
for l in open(f"{gen}/functions.txt"):
    a, s = l.split()
    funcs[int(a, 16)] = int(s, 16)
starts = sorted(funcs)
new = {}
for fn in os.listdir(f"{gen}/ppc"):
    if fn.startswith("ppc_recomp.") and fn.endswith(".cpp"):
        for m in re.finditer(r"// ERROR ([0-9A-F]+)", open(f"{gen}/ppc/{fn}").read()):
            t = int(m.group(1), 16)
            if t in funcs:
                continue
            i = bisect.bisect_right(starts, t) - 1
            if i >= 0 and t < starts[i] + funcs[starts[i]]:
                new[t] = starts[i] + funcs[starts[i]] - t
            elif i + 1 < len(starts):
                new[t] = starts[i + 1] - t
if not new:
    sys.exit(1)
with open(f"{gen}/functions.txt", "a") as f:
    for t, n in sorted(new.items()):
        f.write(f"{t:x} {n:x}\n")
print(f"  {len(new)} branch targets inside functions get entries of their own")
EOF2
  recompile
done
if grep -q "Unrecognized instruction" "$OUT/gen/recomp.log"; then
  echo "warning: the recompiler left out instructions (see $OUT/gen/recomp.log)"
fi
python3 -I "$HERE/tools/gen_imports.py" "$OUT/gen/ppc" "$HERE/runtime" "$OUT/gen/imports_stubs.cpp"

echo "== 3. compile"
if [ "${TARGET:-}" = windows ]; then
  CXX="${MINGW:+$MINGW/bin/}x86_64-w64-mingw32-clang++"; CC="${MINGW:+$MINGW/bin/}x86_64-w64-mingw32-clang"
  EXE="$OUT/VegasLink.exe"; LDFLAGS="-static -mwindows -lxinput1_4 -ld3d11 -ldxgi -lgdi32 -luser32 -lwinmm -lsynchronization -lws2_32 -lole32 -lcomctl32 -lcomdlg32 -lshell32 -lwinhttp -luuid"
  # (XenonUtils includes <Windows.h>: MinGW's header is windows.h, and a cross build's file system minds the case)
  mkdir -p "$OUT/winshim"; echo "#include <windows.h>" > "$OUT/winshim/Windows.h"; WININC=(-I"$OUT/winshim" -I"$HERE/third_party/ffmpeg/include")   # (FFmpeg: loaded at run time, the XMA decoder)
else
  CXX=${CXX:-clang++}; CC=${CC:-clang}; EXE="$OUT/VegasLink"; LDFLAGS="-lpthread"; WININC=()
fi
INC=(-I"$OUT/gen/ppc" -I"$XR/XenonUtils" -I"$XR/thirdparty/simde" -I"$HERE/runtime" -I"$ROOT/game/include"
     -I"$XR/thirdparty/libmspack/libmspack/mspack" -I"$XR/thirdparty/tiny-AES-c" -I"$XR/thirdparty/TinySHA1"
     -I"$XR/thirdparty/disasm" "${WININC[@]}" -I"$OUT/winshim")
# MARCH: the CPU baseline. x86-64-v3 (AVX2, BMI2, MOVBE: Intel 2013+, AMD 2015+) by default - every guest
# memory access swaps its bytes, which MOVBE folds into the load or store. -ffp-contract=off keeps a
# multiply and an add two roundings, as the 360 computes them (FMA would fuse them). MARCH=x86-64-v2 for
# older CPUs.
MARCH=${MARCH:-x86-64-v3}
# what the setup window reports and the updater compares: VEGAS_RELEASE (a release's tag; "dev" otherwise -
# a developer's build, never replaced by a release) and which CPU build this is
mkdir -p "$OUT/winshim"
VH="$OUT/winshim/vegaslink_version.h"
printf '#pragma once\n#define VEGAS_VERSION "%s"\n#define VEGAS_FLAVOR "%s"\n' "${VEGAS_RELEASE:-dev}" "$([ "$MARCH" = x86-64-v3 ] && echo v3 || echo compat)" > "$VH.new"
cmp -s "$VH.new" "$VH" || { mv "$VH.new" "$VH"; rm -f "$OUT"/obj/*launcher_cpp.o; }; rm -f "$VH.new"
FLAGS=(-std=c++20 $OPT -fno-strict-aliasing -ffp-contract=off -march=$MARCH -w -DNOMINMAX -DPPC_MSR_HOOK -include "$HERE/runtime/indirect_call.h")
mkdir -p "$OUT/obj"
SRCS=("$OUT"/gen/ppc/ppc_recomp.*.cpp "$OUT/gen/ppc/ppc_func_mapping.cpp" "$OUT/gen/imports_stubs.cpp"
      "$HERE"/runtime/*.cpp "$HERE"/gpu/*.cpp "$ROOT/game/runtime/guest_runtime.cpp" "$XR/XenonUtils/xex.cpp" "$XR/XenonUtils/image.cpp" "$XR/XenonUtils/xex_patcher.cpp"
      "$XR/XenonUtils/xdbf_wrapper.cpp" "$XR/XenonUtils/memory_mapped_file.cpp")
CSRCS=("$XR/thirdparty/libmspack/libmspack/mspack/lzxd.c" "$XR/thirdparty/tiny-AES-c/aes.c")
if [ "${TARGET:-}" = windows ]; then
  # libmspack's LZX decoder (LGPL-2.1: reads the executable's compressed image) as a DLL of its own beside
  # VegasLink.exe, so a player can replace it with their own build - not linked into the exe
  CSRCS=("$XR/thirdparty/tiny-AES-c/aes.c")
  MS="$XR/thirdparty/libmspack/libmspack/mspack"
  if [ ! -f "$OUT/mspack-lzx.dll" ] || [ "$MS/lzxd.c" -nt "$OUT/mspack-lzx.dll" ]; then
    "$CC" -O2 -w -shared -I"$MS" "$MS/lzxd.c" -o "$OUT/mspack-lzx.dll" -Wl,--out-implib,"$OUT/libmspack-lzx.dll.a"
  fi
  LDFLAGS="$LDFLAGS $OUT/libmspack-lzx.dll.a"
fi
# DECOMP=1: the decomp's verified functions in place of their recompiled
# versions (port/tools/gen_overrides.py), compiled with the flags they were
# verified with; which ones run is chosen at start (port/native/decomp_switch.cpp)
DSRCS=()
if [ "${DECOMP:-0}" = 1 ] && [ -f "$GAME/default.xexp" ]; then
  echo "DECOMP=1: the decomp is of the base game, not the title update (move default.xexp away)" >&2; exit 1
fi
if [ "${DECOMP:-0}" = 1 ] && [ ! -d "$ROOT/game/src" ]; then
  echo "DECOMP=1: the decomp isn't in this repository" >&2; exit 1
fi
if [ "${DECOMP:-0}" = 1 ]; then
  echo "== the decomp"
  python3 "$HERE/tools/gen_overrides.py" "$OUT/gen/overrides" > "$OUT/gen/overrides.log"
  tail -1 "$OUT/gen/overrides.log"
  while IFS= read -r f; do DSRCS+=("$f"); done < <(find "$ROOT/game/src" -name "*.cpp" -not -path "*/pending/*" | sort)
  DSRCS+=("$OUT"/gen/overrides/overrides_*.cpp "$HERE/native/decomp_switch.cpp")   # (overrides_table.cpp among them)
fi
DFLAGS=(-std=c++20 -O1 -fwrapv -ffp-contract=off -fno-strict-aliasing -march=$MARCH -w -DNOMINMAX -DVEGAS_DECOMP_SWITCH -DPPC_MSR_HOOK)
stale() {     # obj src: whether the object is older than its source or any header it included (obj.d)
  local obj="$1" src="$2" dep
  [ -f "$obj" ] && [ ! "$src" -nt "$obj" ] || return 0
  if [ ! -f "$obj.d" ]; then
    case "$src" in */gen/*) return 1 ;; *) return 0 ;; esac   # (ours, compiled before headers were tracked: once more)
  fi
  for dep in $(sed -e 's/^[^:]*://' -e 's/\\$//' "$obj.d"); do [ "$dep" -nt "$obj" ] && return 0; done
  return 1
}
compile() {   # src -> obj (skipped when up to date)
  local src="$1" obj="$OUT/obj/$(echo "$1" | sed 's#[/.]#_#g').o"
  if stale "$obj" "$src"; then
    local dep=(-MMD -MF "$obj.d.tmp")
    case "$src" in *.c) $CC $OPT -w -I"$XR/thirdparty/libmspack/libmspack/mspack" "${dep[@]}" -c "$src" -o "$obj.tmp" ;;
                   */game/src/*|*/overrides/*|*/native/*) $CXX $DFLAGS_S $INC_S "${dep[@]}" -c "$src" -o "$obj.tmp" ;;
                   *) $CXX $FLAGS_S $INC_S "${dep[@]}" -c "$src" -o "$obj.tmp" ;; esac || { echo "failed: $src" >&2; return 1; }
    mv "$obj.tmp" "$obj"; mv "$obj.d.tmp" "$obj.d"
  fi
}
export -f stale compile; export OUT CXX CC OPT XR; export FLAGS_S="${FLAGS[*]}" INC_S="${INC[*]}" DFLAGS_S="${DFLAGS[*]}"
# (JOBS at a time; each object is kept, so a build that stops goes on where it was)
printf "%s\n" "${SRCS[@]}" "${CSRCS[@]}" "${DSRCS[@]}" | xargs -P "$JOBS" -I{} bash -c 'compile "$@"' _ {}
OBJS=()
if [ "${TARGET:-}" = windows ]; then   # (the manifest: Windows' current look for the setup window)
  "${MINGW:+$MINGW/bin/}x86_64-w64-mingw32-windres" -I"$HERE/runtime" "$HERE/runtime/vegaslink.rc" -O coff -o "$OUT/obj/vegaslink_rc.o"
  OBJS+=("$OUT/obj/vegaslink_rc.o")
fi
for s in "${SRCS[@]}" "${CSRCS[@]}" "${DSRCS[@]}"; do OBJS+=("$OUT/obj/$(echo "$s" | sed 's#[/.]#_#g').o"); done
echo
"$CXX" "${OBJS[@]}" $LDFLAGS -o "$EXE"
echo "built $EXE"
