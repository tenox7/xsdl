#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - the part of the Windows build that runs in the container.
set -e

ARCH=$1
HOST=$ARCH-w64-mingw32
SYSROOT=${SYSROOT:-/usr/$HOST}
VERSION=$(sed -n "s/^xsdl_version = '\(.*\)'/\1/p" \
    /src/hw/kdrive/sdl/meson.build)
case $ARCH in
x86_64) family=x86_64; name=Xsdl-$VERSION-win64 ;;
i686)   family=x86;    name=Xsdl-$VERSION-win32 ;;
aarch64) family=aarch64; name=Xsdl-$VERSION-winarm64 ;;
*)      echo "unknown architecture $ARCH"; exit 1 ;;
esac

cat > /build/cross.txt <<CROSS
[binaries]
c = '$HOST-gcc'
cpp = '$HOST-g++'
ar = '$HOST-ar'
strip = '$HOST-strip'
pkg-config = '/usr/local/bin/$HOST-pkg-config'
windres = '$HOST-windres'

[built-in options]
c_link_args = ['-static']

[properties]
root = '$SYSROOT'
sys_root = '$SYSROOT'

[host_machine]
system = 'windows'
cpu_family = '$family'
cpu = '$ARCH'
endian = 'little'
CROSS

if [ ! -f /build/build.ninja ]; then
    meson setup /build /src --cross-file /build/cross.txt \
        -Dbuildtype=release -Dprefer_static=true \
        -Dxorg=false -Dxnest=false -Dxvfb=false -Dxfake=false \
        -Dxephyr=false -Dxwin=false -Dxsdl=true -Dglx=false -Dglamor=false \
        -Dtests=false -Ddocs=false -Ddevel-docs=false -Dlisten_tcp=true \
        -Dudev=false -Dudev_kms=false -Dhal=false -Dsystemd_logind=false \
        -Ddri1=false -Ddri2=false -Ddri3=false -Dint10=false \
        -Dpciaccess=false -Dxcsecurity=true
fi
ninja -C /build

dest=/out/$name
rm -rf "$dest" "/out/$name.zip"
mkdir -p "$dest/fonts"
cp /build/hw/kdrive/sdl/Xsdl.exe "$dest/"
cp $SYSROOT/bin/xkbcomp.exe "$dest/"
cp /src/README.md /src/COPYING "$dest/"
$HOST-strip "$dest/Xsdl.exe" "$dest/xkbcomp.exe"
# data with no machine code: keyboard maps and the basic fonts
cp -rL /usr/share/X11/xkb "$dest/xkb"
cp -rL /usr/share/fonts/X11/misc "$dest/fonts/misc"
(cd /out && zip -q -r "$name.zip" "$name")
ls -l "$dest" "/out/$name.zip"
