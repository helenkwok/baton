#!/bin/bash
# Build OpenUSD core (no Python, no imaging) for QNX SDP 8.0 on a Linux host.
#
#   build.sh <OpenUSD source, v26.11.1> <aarch64|x86_64> [install prefix]
#
# Needs: QNX SDP 8.0 (sourced from ~/qnx800/qnxsdp-env.sh), CMake >= 3.27 on PATH, and oneTBB from qnx-ports
# installed into the SDP (build-files/ports/oneTBB: make -C build-files/ports/oneTBB install). Applies
# openusd-26.11.1-qnx.patch to the source tree if it is not applied yet.
#
# At run time ship lib/ (with lib/usd/**/plugInfo.json) and libtbb.so.12, but NOT libtbbmalloc: with it present
# every program hangs at load (qnx-ports/build-files#344), and TBB falls back to malloc without it.
#
# RPATH=<dir on the target>: every USD library and plugin gets this absolute rpath. USD's libraries have none of
# their own (they find each other next to the program), and QNX's loader looks for a library's dependencies only
# with that library's rpath (not the program's), and ignores $ORIGIN for a process SLM starts as another user.
# The gateway's usdd uses RPATH=/data/usdd/lib.
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
SRC=$(cd "${1:?usage: build.sh <OpenUSD source> <aarch64|x86_64> [prefix]}" && pwd)
CPU=${2:?cpu: aarch64 or x86_64}
case $CPU in aarch64) EXT=le; DIR=aarch64le;; x86_64) EXT=; DIR=x86_64;; *) echo "cpu: aarch64 or x86_64" >&2; exit 2;; esac
HERE=$(cd "$(dirname "$0")" && pwd)
PREFIX=${3:-$PWD/openusd-install-$DIR}
BUILD=$PWD/openusd-build-$DIR
. ~/qnx800/qnxsdp-env.sh >/dev/null

if git -C "$SRC" apply --check "$HERE/openusd-26.11.1-qnx.patch" 2>/dev/null; then
    git -C "$SRC" apply "$HERE/openusd-26.11.1-qnx.patch"
elif ! git -C "$SRC" apply --reverse --check "$HERE/openusd-26.11.1-qnx.patch" 2>/dev/null; then
    echo "openusd-26.11.1-qnx.patch neither applies nor is applied: is $SRC OpenUSD v26.11.1?" >&2
    exit 1
fi

# -Wl,-E: executables export their symbols. QNX's libc++ compares type_info by address, so a type defined in
# both a program and a plugin it loads must resolve to one copy; stack traces also need the names.
cmake -S "$SRC" -B "$BUILD" -G "Unix Makefiles" \
  -DCMAKE_TOOLCHAIN_FILE="$HERE/qnx.nto.toolchain.cmake" -DCPU="$CPU" -DEXT="$EXT" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_EXE_LINKER_FLAGS=-Wl,-E \
  -DCMAKE_SHARED_LINKER_FLAGS="${RPATH:+-Wl,-rpath,$RPATH}" -DCMAKE_MODULE_LINKER_FLAGS="${RPATH:+-Wl,-rpath,$RPATH}" \
  -DTBB_DIR="$QNX_TARGET/$DIR/usr/local/lib/cmake/TBB" \
  -DPXR_ENABLE_PYTHON_SUPPORT=OFF -DPXR_BUILD_IMAGING=OFF -DPXR_BUILD_USD_IMAGING=OFF -DPXR_BUILD_USDVIEW=OFF \
  -DPXR_ENABLE_GL_SUPPORT=OFF -DPXR_BUILD_EXEC=OFF -DPXR_BUILD_EXAMPLES=OFF -DPXR_BUILD_TUTORIALS=OFF \
  -DPXR_BUILD_HTML_DOCUMENTATION=OFF -DPXR_BUILD_TESTS=ON -DPXR_BUILD_USD_TOOLS=ON -DPXR_BUILD_USD_VALIDATION=ON \
  -DPXR_ENABLE_PRECOMPILED_HEADERS=OFF
make -C "$BUILD" -j"${JLEVEL:-8}"
make -C "$BUILD" install
echo "installed in $PREFIX"
