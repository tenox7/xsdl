#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - build the font library (libXfont2) with font server support.
# Usage: libxfont2-fc.sh PREFIX [HOST]
#   HOST: for a cross build (i686-w64-mingw32); PREFIX is then the sysroot
#   XFONT2_TARBALL=FILE in the environment: use this release file, do not
#   download it
#
# Xsdl uses the font server of the remote computer (sdlfonts.c). The
# libXfont2 of Debian and of Homebrew has no font server support, so the
# Linux and macOS builds use this one. It is static: Xsdl needs no extra
# file. Then configure the X server with
#     -Dpkg_config_path=PREFIX/lib/pkgconfig
set -e

PREFIX=$1
HOST=$2
[ -n "$PREFIX" ] || { echo "usage: $0 PREFIX [HOST]"; exit 1; }
VERSION=2.0.7
SHA256=8b7b82fdeba48769b69433e8e3fbb984a5f6bf368b0d5f47abeec49de3e58efb
URL=https://www.x.org/releases/individual/lib/libXfont2-$VERSION.tar.xz

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
# the release file has a ready configure script: no autotools necessary
if [ -n "$XFONT2_TARBALL" ]; then
    cp "$XFONT2_TARBALL" "libXfont2-$VERSION.tar.xz"
else
    curl -sSfLO "$URL"
fi
if command -v sha256sum >/dev/null 2>&1; then
    sum=$(sha256sum "libXfont2-$VERSION.tar.xz" | cut -d' ' -f1)
else
    sum=$(shasum -a 256 "libXfont2-$VERSION.tar.xz" | cut -d' ' -f1)
fi
[ "$sum" = "$SHA256" ] || { echo "libXfont2: wrong checksum $sum"; exit 1; }
tar xf "libXfont2-$VERSION.tar.xz"
cd "libXfont2-$VERSION"
if [ -n "$HOST" ]; then
    # the files of a sysroot have no prefix: pkg-config adds the sysroot
    ./configure --host="$HOST" --prefix= --with-sysroot="$PREFIX" \
        --enable-fc --disable-shared --enable-static --disable-devel-docs \
        >/dev/null
    make -j4 >/dev/null
    make install DESTDIR="$PREFIX" >/dev/null
else
    ./configure --prefix="$PREFIX" --enable-fc --disable-shared \
        --enable-static --with-pic --disable-devel-docs >/dev/null
    make -j4 >/dev/null
    make install >/dev/null
fi

# A static library: a program that links it needs its libraries too.
pc=$PREFIX/lib/pkgconfig/xfont2.pc
req=$(sed -n 's/^Requires.private: *//p' "$pc")
libs=$(sed -n 's/^Libs.private: *//p' "$pc")
sed -e "s|^Requires: \(.*\)|Requires: \1 $req|" \
    -e "s|^Libs: \(.*\)|Libs: \1 $libs|" \
    -e '/^Requires.private:/d' -e '/^Libs.private:/d' "$pc" > "$pc.new"
mv "$pc.new" "$pc"
echo "libXfont2 $VERSION with font server support is in $PREFIX"
