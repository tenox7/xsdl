#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - make the macOS application.
# Usage: bundle.sh XSDL VERSION ICON APP [IDENTITY]
#   XSDL      the program from the build
#   VERSION   the version of Xsdl
#   ICON      the icon file (.icns) from gen_icon.swift
#   APP       the result, for example build/dist/Xsdl.app
#   IDENTITY  sign with this identity, for example
#             "Developer ID Application: NAME (TEAM)". The default is an
#             ad hoc signature: the application then runs on this computer
#             only.
#   FONTS=DIR in the environment: the X fonts (default: those of XQuartz)
#
# The application needs no Homebrew and no XQuartz. It has:
#   Contents/MacOS/Xsdl, xkbcomp     the programs
#   Contents/Frameworks/*.dylib      the libraries of Homebrew that they use
#   Contents/Resources/xkb           the keyboard data
#   Contents/Resources/fonts/misc    the basic X fonts
# Xsdl finds the data there: see sdlRelocatePaths() in sdlinit.c.
set -e

XSDL=$1
VERSION=$2
ICON=$3
APP=$4
IDENTITY=${5:--}
case $APP in
*.app) ;;
*) echo "usage: $0 XSDL VERSION ICON APP.app [IDENTITY]"; exit 1 ;;
esac
HERE=$(cd "$(dirname "$0")" && pwd)
FONTS=${FONTS:-/opt/X11/share/fonts}
BUNDLE_ID=com.github.tenox7.xsdl

XKBCOMP=$(command -v xkbcomp) ||
    { echo "bundle.sh: no xkbcomp (make deps)"; exit 1; }
XKB=$(pkg-config --variable=xkb_base xkeyboard-config)
[ -f "$XKB/rules/base" ] ||
    { echo "bundle.sh: no keyboard data (make deps)"; exit 1; }

rm -rf "$APP"
MACOS=$APP/Contents/MacOS
FW=$APP/Contents/Frameworks
RES=$APP/Contents/Resources
mkdir -p "$MACOS" "$FW" "$RES/fonts"

cp "$XSDL" "$MACOS/Xsdl"
cp -L "$XKBCOMP" "$MACOS/xkbcomp"
chmod 755 "$MACOS/Xsdl" "$MACOS/xkbcomp"
# smaller files. strip tells about the signature, which comes new below
strip "$MACOS/Xsdl" "$MACOS/xkbcomp" 2>/dev/null || true
cp "$ICON" "$RES/AppIcon.icns"
# -L: Homebrew has links to its Cellar
cp -RL "$XKB" "$RES/xkb"
rm -rf "$RES/xkb/compiled"
if [ -f "$FONTS/misc/fonts.dir" ]; then
    cp -RL "$FONTS/misc" "$RES/fonts/misc"
else
    echo "bundle.sh: no X fonts in $FONTS: the application has only the" \
         "two built-in fonts"
fi

# The libraries that are not a part of macOS: copy each one and change the
# reference to it. $1: the file to change, $2: the directory that the file
# came from, $3: how the file refers to the Frameworks directory.
relocate() {
    otool -L "$1" | tail -n +2 | awk '{ print $1 }' | while read -r ref; do
        case $ref in
        /usr/lib/* | /System/*) continue ;;
        @loader_path/* | @rpath/*) src=$2/${ref#@*/} ;;
        @*) continue ;;
        *) src=$ref ;;
        esac
        name=$(basename "$ref")
        # the first line of a library is its own name
        [ "$name" = "$(basename "$1")" ] && continue
        if [ ! -f "$FW/$name" ]; then
            [ -f "$src" ] || { echo "bundle.sh: no library $ref"; exit 1; }
            cp -L "$src" "$FW/$name"
            chmod 644 "$FW/$name"
            install_name_tool -id "@rpath/$name" "$FW/$name" 2>/dev/null
            relocate "$FW/$name" "$(dirname "$src")" @loader_path
        fi
        install_name_tool -change "$ref" "$3/$name" "$1" 2>/dev/null
    done
}
relocate "$MACOS/Xsdl" "$(dirname "$XSDL")" @executable_path/../Frameworks
relocate "$MACOS/xkbcomp" "$(dirname "$XKBCOMP")" @executable_path/../Frameworks

left=$(for f in "$MACOS"/* "$FW"/*; do otool -L "$f" | tail -n +2; done |
    awk '{ print $1 }' | grep -v '^/usr/lib/\|^/System/\|^@' || true)
[ -z "$left" ] || { echo "bundle.sh: libraries not in the application:";
    echo "$left"; exit 1; }

# the oldest macOS that the program and its libraries accept
minos=$(for f in "$MACOS"/* "$FW"/*; do
    vtool -show-build "$f" | awk '$1 == "minos" { print $2 }'
done | sort -t. -k1,1n -k2,2n | tail -1)
cp "$HERE/Info.plist" "$APP/Contents/Info.plist"
plutil -replace CFBundleShortVersionString -string "$VERSION" \
    "$APP/Contents/Info.plist"
plutil -replace CFBundleVersion -string "$VERSION" "$APP/Contents/Info.plist"
plutil -replace LSMinimumSystemVersion -string "$minos" \
    "$APP/Contents/Info.plist"

# Sign from the inside to the outside. A Developer ID signature needs the
# hardened runtime and a time stamp, or Apple does not notarize it.
if [ "$IDENTITY" = - ]; then
    opts=
else
    opts="--options runtime --timestamp"
fi
# shellcheck disable=SC2086
sign() {
    out=$(codesign --force $opts --sign "$IDENTITY" "$@" 2>&1) ||
        { echo "$out"; exit 1; }
}
for f in "$FW"/*.dylib; do
    sign "$f"
done
sign --identifier $BUNDLE_ID.xkbcomp "$MACOS/xkbcomp"
sign "$APP"
codesign --verify --deep --strict "$APP"
echo "$APP: version $VERSION, macOS $minos or later, $(uname -m)"
