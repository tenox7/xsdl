#!/bin/bash
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - cross-build the libraries that the Windows build needs.
# Usage: prereqs.sh HOST PART
#   HOST: i686-w64-mingw32 or x86_64-w64-mingw32
#   PART: libs, xkbcomp or sdl (in this sequence)
#
# All libraries are static, so that Xsdl.exe needs no DLL.
# The list and the versions follow .github/scripts/mingw32 of XLibre.
set -e

HOST=$1
PART=$2
[ -n "$HOST" ] && [ -n "$PART" ] || { echo "usage: $0 HOST PART"; exit 1; }
SYSROOT=/usr/$HOST
FDO=https://github.com/X11Libre/mirror.fdo
WORK=$(mktemp -d)
cd "$WORK"

# Debian's cross pkg-config does not know the MinGW targets
cat > /usr/local/bin/$HOST-pkg-config <<WRAP
#!/bin/sh
PKG_CONFIG_SYSROOT_DIR=$SYSROOT PKG_CONFIG_LIBDIR=$SYSROOT/lib/pkgconfig:$SYSROOT/share/pkgconfig exec pkg-config "\$@"
WRAP
chmod +x /usr/local/bin/$HOST-pkg-config

# a configure test that cannot run in a cross build
export xorg_cv_malloc0_returns_null=yes
# the old releases have code that a new GCC refuses; on 64-bit Windows a
# long is smaller than a pointer, and libX11 has casts between the two
export CFLAGS="-O2 -fcommon -Wno-error=implicit-function-declaration -Wno-error=incompatible-pointer-types -Wno-error=int-conversion -Wno-error=pointer-to-int-cast -Wno-error=int-to-pointer-cast"

clone() {
    for try in 1 2 3 4 5; do
        git clone -q --depth 1 --branch "$2" -c advice.detachedHead=false "$1" "$3" && return 0
        rm -rf "$3"
        sleep 5
    done
    echo "FAILED: clone $1 $2"
    exit 1
}

# build URL TAG [configure options]
build() {
    local url=$1 tag=$2 name
    shift 2
    name=$(basename "$url" .git)
    clone "$url" "$tag" "$name"
    (
        cd "$name"
        NOCONFIGURE=1 ./autogen.sh
        ./configure --host=$HOST --prefix= --with-sysroot=$SYSROOT \
            --disable-shared --enable-static "$@"
        make -j"$(nproc)"
        make install DESTDIR=$SYSROOT
    )
    rm -rf "$name"
}

if [ "$PART" = libs ]; then

build $FDO.pixman        pixman-0.38.4
build $FDO.pthread-stubs 0.4
# the pkg-config files must be in the sysroot, not in /usr/share
build $FDO.xorgproto     xorgproto-2026.1 --datadir=/lib
build $FDO.libXau        libXau-1.0.9
build $FDO.xcbproto      xcb-proto-1.17.0
build $FDO.libxcb        libxcb-1.17.0
build $FDO.libxtrans     xtrans-1.6.0
build $FDO.libX11        libX11-1.6.9 --with-keysymdefdir=$SYSROOT/include/X11
build $FDO.libxkbfile    libxkbfile-1.1.0
# freetype needs --build to know that this is a cross build
build $FDO.freetype      VER-2-10-1 --build="$(cc -dumpmachine)" --with-png=no \
    --with-harfbuzz=no --with-bzip2=no --with-brotli=no
build $FDO.font-util     font-util-1.3.2
build $FDO.libfontenc    libfontenc-1.1.4
build $FDO.libXdmcp      libXdmcp-1.1.3
# libXfont2 2.0.3 of the XLibre list does not read the answers of a font
# server on Windows. This is the version of the other Xsdl builds.
PKG_CONFIG=/usr/local/bin/$HOST-pkg-config /libxfont2-fc.sh $SYSROOT $HOST

elif [ "$PART" = xkbcomp ]; then

# xkbcomp.exe: the X server starts it to compile the keyboard map.
# NOGDI: wingdi.h has a macro ERROR, and xkbcomp has one too.
# --static: the libraries are static, so their own libraries are necessary.
build https://gitlab.freedesktop.org/xorg/app/xkbcomp.git xkbcomp-1.4.7 \
    LDFLAGS=-static CPPFLAGS=-DNOGDI LIBS=-lws2_32 \
    PKG_CONFIG="/usr/local/bin/$HOST-pkg-config --static"

elif [ "$PART" = sdl ]; then

# SDL3, static
case $HOST in
x86_64-*) toolchain=cmake-toolchain-mingw64-x86_64.cmake ;;
*)        toolchain=cmake-toolchain-mingw64-i686.cmake ;;
esac
clone https://github.com/libsdl-org/SDL.git release-3.4.22 SDL
env -u CFLAGS cmake -S SDL -B SDL/build -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$WORK/SDL/build-scripts/$toolchain" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$SYSROOT \
    -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF \
    -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF
ninja -C SDL/build install
# pkg-config adds the sysroot itself
sed -i "s#^prefix=.*#prefix=#" $SYSROOT/lib/pkgconfig/sdl3.pc
rm -rf SDL

fi

cd /
rm -rf "$WORK"
