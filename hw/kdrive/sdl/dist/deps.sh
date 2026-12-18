#!/bin/sh
# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - install the packages that the build needs.
# Usage: deps.sh [-n]
#   -n: show the command only
#
# macOS: Homebrew. Debian and Ubuntu: apt-get, with sudo if you are not
# root. On a different system, install the same libraries with its tools.
# The Makefile at the top calls this script ("make deps"), and the image
# for the Linux build does too.
set -e

BREW="meson ninja pkgconf sdl3 pixman freetype xorgproto xtrans libxau
    libxdmcp libxkbfile libfontenc libxcvt font-util xkbcomp
    xkeyboard-config"

# the last line is for the time that Xsdl runs: keyboard data and fonts
APT="build-essential meson ninja-build pkg-config ca-certificates python3
    curl xz-utils
    xorg-sgml-doctools x11proto-dev xtrans-dev xutils-dev
    libpixman-1-dev libxfont-dev libxkbfile-dev libxcvt-dev libxau-dev
    libxdmcp-dev libmd-dev libbsd-dev libtirpc-dev libfontenc-dev
    libfreetype-dev zlib1g-dev
    libsdl3-dev libepoxy-dev libgl-dev libegl-dev libgbm-dev libdrm-dev
    libxshmfence-dev libudev-dev libdbus-1-dev libselinux1-dev
    libaudit-dev libunwind-dev libxcb1-dev libx11-dev libxext-dev
    x11-xkb-utils xkb-data xfonts-base xfonts-utils"

run() {
    echo "$@"
    [ "$SHOW" = 1 ] || "$@"
}

SHOW=0
[ "$1" = -n ] && SHOW=1

case $(uname -s) in
Darwin)
    command -v brew >/dev/null 2>&1 ||
        { echo "deps.sh: install Homebrew first: https://brew.sh"; exit 1; }
    # shellcheck disable=SC2086
    run brew install $BREW
    ;;
Linux)
    command -v apt-get >/dev/null 2>&1 || {
        echo "deps.sh: this system has no apt-get. Install these Debian"
        echo "packages, with the names that your system has for them:"
        echo $APT
        exit 1
    }
    SUDO=
    [ "$(id -u)" = 0 ] || SUDO=sudo
    run $SUDO apt-get update
    # shellcheck disable=SC2086
    run $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y \
        --no-install-recommends $APT
    ;;
*)
    echo "deps.sh: no package list for $(uname -s). Install meson, ninja,"
    echo "pkg-config, SDL3, pixman, FreeType and the X libraries: xorgproto,"
    echo "xtrans, libXau, libXdmcp, libxkbfile, libfontenc, libxcvt,"
    echo "font-util, xkbcomp and xkeyboard-config."
    exit 1
    ;;
esac
