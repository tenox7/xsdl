# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - image for the Windows cross build (MinGW-w64).
# The dependency list follows .github/scripts/mingw32 of XLibre.
FROM debian:trixie-slim

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        autoconf automake autopoint bison build-essential ca-certificates \
        cmake curl flex gettext git libtool meson ninja-build pkg-config \
        python3 xz-utils \
        python3-xcbgen xcb-proto xfonts-utils xtrans-dev xutils-dev zip \
        mingw-w64 mingw-w64-tools libz-mingw-w64-dev \
        xfonts-base xkb-data \
    && rm -rf /var/lib/apt/lists/*

# build context: the directory above (docker build -f win32/Dockerfile .)
COPY libxfont2-fc.sh /libxfont2-fc.sh
COPY win32/prereqs.sh /prereqs.sh
# one layer for each target, so a change of one does not build the other again
RUN /prereqs.sh i686-w64-mingw32 libs
RUN /prereqs.sh i686-w64-mingw32 xkbcomp
RUN /prereqs.sh i686-w64-mingw32 sdl
# 64-bit Windows (x86_64-w64-mingw32) is not here: the old X libraries of
# the list do not compile for it (a long is smaller than a pointer there).
# The 32-bit program runs on 64-bit Windows.
