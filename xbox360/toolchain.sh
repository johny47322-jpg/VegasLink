#!/bin/bash
# Builds xenosworks/xsdk's PowerPC toolchain (binutils, GCC 15.3, newlib, with xsdk's patches for the console's
# calling convention) from git mirrors on GitHub, for where ftp.gnu.org and sourceware.org can't be reached.
# xsdk's own tools/toolchain/build.sh does the same from the release tarballs. Linux or WSL; about an hour on 2 cores.
#
#   xbox360/toolchain.sh [WORK_DIR]     -> WORK_DIR/xsdk-gcc/bin/powerpc-xsdk-elf-gcc, WORK_DIR/xsdk (built)
# Needs: git, gcc/g++, make, bison, m4, autoconf, automake, libtool, python3, curl.
set -euo pipefail
W="$(mkdir -p "${1:-$HOME/xsdk-work}" && cd "${1:-$HOME/xsdk-work}" && pwd)"
S=$W/src
XSDK_COMMIT=9e6de98f6b5d737bce0fecd2864edae94bdd2637
mkdir -p "$S" "$W/logs"
cd "$S"
clone() { [ -d "$2" ] || git clone -q --depth 1 ${3:+-b "$3"} "https://github.com/$1" "$2"; }
[ -d xsdk ] || { git clone -q https://github.com/xenosworks/xsdk xsdk && git -C xsdk checkout -q $XSDK_COMMIT; }
clone espressif/binutils-gdb binutils binutils-2_47
clone gcc-mirror/gcc gcc releases/gcc-15.3.0
clone alisw/GMP gmp v6.2.1
clone BrianGladman/mpfr mpfr
clone BrianGladman/mpc mpc
clone mirror/newlib-cygwin newlib
P=$S/xsdk/tools/toolchain
for t in binutils gcc newlib; do
  [ -f $t/.xsdk-patched ] || { git -C $t apply "$P/$t-xsdk.patch" && touch $t/.xsdk-patched; }
done
for t in mpfr mpc; do [ -f $t/configure ] || (cd $t && autoreconf -fi >/dev/null); done
ln -sfn ../gmp gcc/gmp; ln -sfn ../mpfr gcc/mpfr; ln -sfn ../mpc gcc/mpc
# (no flex? build one: ld's scanner needs it in a git tree)
if ! command -v flex >/dev/null; then
  [ -x "$W/tools/bin/flex" ] || {
    curl -sSL -o flex.tar.gz https://github.com/westes/flex/releases/download/v2.6.4/flex-2.6.4.tar.gz
    tar xf flex.tar.gz && (cd flex-2.6.4 && ./configure -q --prefix="$W/tools" && make -j2 && make install) >/dev/null; }
  export PATH="$W/tools/bin:$PATH"
fi

TARGET=powerpc-xsdk-elf
PREFIX=$W/xsdk-gcc
JOBS=${JOBS:-$(nproc)}
export PATH="$PREFIX/bin:$PATH" MAKEINFO=true
SPECS=(-D__XSDK__ -D__DYNAMIC_REENT__ -mpowerpc64 -ffixed-cr2 -ffixed-cr3 -ffixed-cr4 -ffixed-cr5 -ffixed-cr6
  -ffixed-cr7 '%{!ftree-vectorize:-fno-tree-vectorize}' -fno-optimize-sibling-calls -fno-reorder-blocks-and-partition
  -fno-gcse)
COMMON=(--target=$TARGET --prefix="$PREFIX" --disable-nls --disable-multilib)
GCC_COMMON=("${COMMON[@]}" --with-cpu=cell --with-newlib --disable-shared --disable-tls --with-specs="${SPECS[*]}"
  --enable-initfini-array --disable-libssp --disable-libquadmath --disable-libgomp --disable-libitm
  --disable-libsanitizer --disable-libvtv)
stage() { local name=$1 src=$2 t=$3 i=$4; shift 5; local b=$W/build/$name
  [ -f "$b.done" ] && return; echo "== $name $(date +%T)"; mkdir -p "$b"; cd "$b"
  "$src/configure" "$@" >"$W/logs/$name-configure.log" 2>&1
  # (mpc's header is made by its configure, but GCC looks for it in the source tree)
  [ "$name" != gcc-stage1 ] || { make -j"$JOBS" configure-mpc >/dev/null 2>&1; cp mpc/src/mpc.h "$S/mpc/src/"; }
  make -j"$JOBS" $t >"$W/logs/$name-make.log" 2>&1
  make $i >"$W/logs/$name-install.log" 2>&1
  touch "$b.done"; }
stage binutils "$S/binutils" all install -- "${COMMON[@]}" --disable-werror --disable-gdb --disable-gdbserver \
  --disable-sim --disable-gprofng --disable-readline --disable-libdecnumber --disable-gold --without-zstd
stage gcc-stage1 "$S/gcc" "all-gcc all-target-libgcc" "install-gcc install-target-libgcc" -- "${GCC_COMMON[@]}" \
  --enable-languages=c --without-headers --disable-threads --disable-libatomic
stage newlib "$S/newlib" all-target-newlib install-target-newlib -- "${COMMON[@]}" --enable-newlib-io-long-long \
  --enable-newlib-io-long-double --enable-newlib-io-c99-formats --enable-newlib-retargetable-locking \
  --disable-newlib-supplied-syscalls
stage gcc "$S/gcc" all install -- "${GCC_COMMON[@]}" --enable-languages=c,c++ --enable-threads=posix
echo "== xsdk's plugin runtime"
make -C "$S/xsdk" TOOLCHAIN="$PREFIX/bin/$TARGET-" build/libxsdk_plugin.a >"$W/logs/xsdk.log" 2>&1
echo "toolchain: $PREFIX/bin/$TARGET-gcc   xsdk: $S/xsdk"
