# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - image for the Linux build and for tests (Debian 13).
# Build it from the directory above: docker build -f linux/Dockerfile .
FROM debian:trixie-slim
# the packages for the build, then the X programs for tests by hand
COPY deps.sh /deps.sh
RUN /deps.sh \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    git x11-utils x11-xserver-utils x11-apps xterm twm \
    iproute2 procps mesa-utils libgl1-mesa-dri \
 && rm -rf /var/lib/apt/lists/*
# the font library with font server support: Debian's has none
COPY libxfont2-fc.sh /libxfont2-fc.sh
RUN /libxfont2-fc.sh /opt/xsdl
WORKDIR /build
