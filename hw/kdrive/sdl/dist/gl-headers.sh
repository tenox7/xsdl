#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - OpenGL headers and a pkg-config file for the GLX build on macOS.
# Usage: gl-headers.sh PREFIX
#
# The GLX code of the X server needs <GL/gl.h> and <GL/glext.h> in the
# form of Mesa, and "gl" in pkg-config. macOS has OpenGL as a framework
# with different header names. This script gets the three header files of
# Mesa and writes PREFIX/lib/pkgconfig/gl.pc, which links the framework.
# Linux has all of this in its packages (libgl-dev).
# Then configure the X server with
#     -Dglx=true -Dpkg_config_path=PREFIX/lib/pkgconfig
set -e

PREFIX=$1
[ -n "$PREFIX" ] || { echo "usage: $0 PREFIX"; exit 1; }
TAG=mesa-25.0.7
URL=https://gitlab.freedesktop.org/mesa/mesa/-/raw/$TAG/include

mkdir -p "$PREFIX/include/GL" "$PREFIX/include/KHR" "$PREFIX/lib/pkgconfig"
for f in GL/gl.h GL/glext.h KHR/khrplatform.h; do
    curl -sSfL -o "$PREFIX/include/$f" "$URL/$f"
done

cat > "$PREFIX/lib/pkgconfig/gl.pc" <<PC
prefix=$PREFIX
includedir=\${prefix}/include

Name: gl
Description: OpenGL of macOS (framework) with the header files of Mesa
Version: 2.1
Cflags: -I\${includedir} -DGL_SILENCE_DEPRECATION
Libs: -framework OpenGL
PC
echo "OpenGL headers and gl.pc are in $PREFIX"
