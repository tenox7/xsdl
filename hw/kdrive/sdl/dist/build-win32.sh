#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - build for Windows with Docker and MinGW-w64.
# Usage: build-win32.sh [i686|aarch64] [OUTPUT_DIR]
#
# i686: the 32-bit program runs on each Windows, 32-bit or 64-bit (on ARM
# with the x86 emulation of Windows). The image has no libraries for
# x86_64: see win32/Dockerfile.
# aarch64: for Windows on ARM (Windows 11 ARM64), with llvm-mingw.
#
# The result is OUTPUT_DIR/Xsdl-VERSION-win32 (or -winarm64) and a .zip of
# it: Xsdl.exe, xkbcomp.exe, the keyboard data and the basic fonts.
set -e

ARCH=${1:-i686}
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../../../.." && pwd)
OUT=${2:-$SRC/build/dist}
# change the tags when a Dockerfile or the scripts that it uses change
case $ARCH in
aarch64) IMAGE=xsdl-winarm64build:1; DOCKERFILE=win32/Dockerfile.arm64 ;;
*)       IMAGE=xsdl-win32build:3;    DOCKERFILE=win32/Dockerfile ;;
esac

docker image inspect $IMAGE >/dev/null 2>&1 ||
    docker build -t $IMAGE -f "$HERE/$DOCKERFILE" "$HERE"
mkdir -p "$OUT"
docker run --rm -v "$SRC":/src:ro -v xsdl-win32-build-$ARCH:/build \
    -v "$OUT":/out $IMAGE /src/hw/kdrive/sdl/dist/win32/build.sh $ARCH
