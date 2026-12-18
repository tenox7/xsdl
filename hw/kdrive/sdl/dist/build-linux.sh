#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - build for Linux with Docker (Debian 13).
# Usage: build-linux.sh [ARCH] [OUTPUT_DIR]
#
# ARCH is arm64 or amd64. The default is the architecture of this computer.
# A build for the other architecture uses emulation and is slow.
#
# The result is OUTPUT_DIR/Xsdl-VERSION-linux-MACHINE.tar.gz. The program
# uses the shared libraries of Debian 13 (libSDL3, pixman, libGL ...). For a
# different system, build on that system: "make" at the top of the source.
set -e

case $(uname -m) in
    x86_64 | amd64) HOSTARCH=amd64 ;;
    *) HOSTARCH=arm64 ;;
esac
ARCH=${1:-$HOSTARCH}
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../../../.." && pwd)
OUT=${2:-$SRC/build/dist}
# change the tag when linux/Dockerfile or the scripts that it uses change
IMAGE=xsdl-linuxbuild-$ARCH:3

docker image inspect $IMAGE >/dev/null 2>&1 ||
    docker build --platform linux/$ARCH -t $IMAGE \
        -f "$HERE/linux/Dockerfile" "$HERE"
mkdir -p "$OUT"
# the same Makefile as a build on the computer itself. The source is
# read-only: the build, the libraries and the result are in other places.
docker run --rm --platform linux/$ARCH -v "$SRC":/src:ro \
    -v xsdl-linux-build-$ARCH:/build -v "$OUT":/out \
    $IMAGE make -C /src BUILD=/build DEPS=/opt/xsdl DIST=/out dist
