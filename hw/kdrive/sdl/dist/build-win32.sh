#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - build for Windows with Docker and MinGW-w64.
# Usage: build-win32.sh [i686] [OUTPUT_DIR]
#
# The 32-bit program runs on each Windows, 32-bit or 64-bit. The image has
# no libraries for x86_64: see win32/Dockerfile.
#
# The result is OUTPUT_DIR/Xsdl-VERSION-win32 and a .zip of it: Xsdl.exe,
# xkbcomp.exe, the keyboard data and the basic fonts.
set -e

ARCH=${1:-i686}
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../../../.." && pwd)
OUT=${2:-$SRC/build/dist}
# change the tag when win32/Dockerfile or the scripts that it uses change
IMAGE=xsdl-win32build:2

docker image inspect $IMAGE >/dev/null 2>&1 ||
    docker build -t $IMAGE -f "$HERE/win32/Dockerfile" "$HERE"
mkdir -p "$OUT"
docker run --rm -v "$SRC":/src:ro -v xsdl-win32-build-$ARCH:/build \
    -v "$OUT":/out $IMAGE /src/hw/kdrive/sdl/dist/win32/build.sh $ARCH
