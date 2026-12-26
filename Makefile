# SPDX-License-Identifier: MIT OR X11
#
# Xsdl - build, test, install and package.
#
#   make deps       install the packages that the build needs
#   make            build Xsdl for this computer
#   make test       run the tests
#   make install    install the program and its manual page in PREFIX
#   make dist       make a package of the program for this computer
#   make app        macOS: make the application (Xsdl.app)
#   make dmg        macOS: make the disk image with the application
#   make linux      make a Linux package with Docker (ARCH=amd64 or arm64)
#   make windows    make the Windows packages with Docker (x86 and ARM64)
#   make release    make all the packages and their checksums
#   make clean      remove the build for this computer
#   make distclean  remove all builds and packages
#
# Xsdl is one of the X servers of XLibre: its source is in hw/kdrive/sdl.
# This file runs meson and ninja with the options for Xsdl. The packages
# are in build/dist.
#
# macOS: without the file .env, the application has a signature for this
# computer only. For a disk image that all computers accept, copy
# .env.example to .env and put your Developer ID in it: "make dmg" then
# signs with it, and Apple notarizes the disk image.
#
# Options, for example "make GLX=false":
#   PREFIX=DIR      where "make install" puts Xsdl (default /usr/local)
#   GLX=false       no OpenGL for the programs
#   DIALOG=false    no connection dialog
#   MCP=false       no MCP server for AI agents

# DEV_ID and NOTARY_PROFILE for the macOS disk image. Not in git.
-include .env

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
MANDIR  ?= $(PREFIX)/share/man/man1
GLX     ?= true
DIALOG  ?= true
MCP     ?= true
MESON   ?= meson
NINJA   ?= ninja

ifeq ($(shell uname -s),Darwin)
OS      := macos
else
OS      := $(shell uname -s | tr '[:upper:]' '[:lower:]')
endif
ARCH    := $(shell uname -m)
VERSION := $(shell sed -n "s/^xsdl_version = '\(.*\)'/\1/p" hw/kdrive/sdl/meson.build)

# the build for this computer, the libraries that Xsdl builds for itself,
# and the packages
BUILD   ?= build/$(OS)
DEPS    ?= build/deps
DIST    ?= build/dist

SDLDIR  := hw/kdrive/sdl
XSDL    := $(BUILD)/$(SDLDIR)/Xsdl
PKG     := Xsdl-$(VERSION)-$(OS)-$(ARCH)
APP     := $(DIST)/Xsdl.app
DMG     := $(DIST)/$(PKG).dmg
DMGDIR  := $(DIST)/dmg
ICON    := $(BUILD)/AppIcon.icns
PKGCONF := $(abspath $(DEPS))/lib/pkgconfig

# the "clean" targets and the packages remove these directories
ifeq ($(strip $(DIST)),)
$(error DIST is empty)
endif
ifeq ($(strip $(BUILD)),)
$(error BUILD is empty)
endif

# The font library with font server support: the one of the system
# usually has none (see libxfont2-fc.sh).
PRIVATE := $(PKGCONF)/xfont2.pc

# Only Xsdl, not the other X servers. No parts that need the hardware of
# a computer (DRI, udev ...): Xsdl draws through SDL.
MESON_ARGS := -Dbuildtype=release -Dpkg_config_path=$(PKGCONF) \
    -Dxsdl=true -Dxsdl_dialog=$(DIALOG) -Dxsdl_mcp=$(MCP) \
    -Dxorg=false -Dxnest=false -Dxvfb=false -Dxfake=false -Dxephyr=false \
    -Dxquartz=false -Dxwin=false \
    -Dglx=$(GLX) -Dglx_dri=false -Dglamor=false \
    -Ddri1=false -Ddri2=false -Ddri3=false \
    -Dudev=false -Dudev_kms=false -Dhal=false -Dsystemd_logind=false \
    -Dint10=false -Dpciaccess=false -Dxcsecurity=true \
    -Dtests=false -Ddocs=false -Ddevel-docs=false -Dlisten_tcp=true

ifeq ($(OS),macos)
# macOS has no X fonts: use the fonts of XQuartz, if it is installed.
# Without them Xsdl has its built-in fonts and the font servers.
FONTS      ?= /opt/X11/share/fonts
MESON_ARGS += -Ddefault_font_path=$(FONTS)/misc,$(FONTS)/TTF,$(FONTS)/OTF,$(FONTS)/Type1,$(FONTS)/100dpi,$(FONTS)/75dpi,$(FONTS)/cyrillic
ifeq ($(GLX),true)
# OpenGL of macOS is a framework: GLX needs the header files of Mesa
PRIVATE    += $(PKGCONF)/gl.pc
endif
endif

.PHONY: all test install uninstall deps dist app dmg linux windows release \
    clean distclean help FORCE

all: $(BUILD)/build.ninja
	$(NINJA) -C $(BUILD)

help:
	@sed -n '3,32p' Makefile | sed 's/^# \{0,1\}//'

deps:
	sh $(SDLDIR)/dist/deps.sh

$(PKGCONF)/xfont2.pc:
	sh $(SDLDIR)/dist/libxfont2-fc.sh $(abspath $(DEPS))

$(PKGCONF)/gl.pc:
	sh $(SDLDIR)/dist/gl-headers.sh $(abspath $(DEPS))

# The options of the last configuration. If they change, for example with
# "make GLX=false", meson configures the build again.
$(BUILD)/xsdl-options: FORCE
	@mkdir -p $(BUILD)
	@echo '$(MESON_ARGS)' | cmp -s - $@ || echo '$(MESON_ARGS)' > $@

$(BUILD)/build.ninja: $(BUILD)/xsdl-options $(PRIVATE)
	$(MESON) setup $(BUILD) . $(MESON_ARGS) \
	    $(if $(wildcard $(BUILD)/build.ninja),--reconfigure)

test: all
	$(MESON) test -C $(BUILD) --suite xsdl --print-errorlogs

install: all
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(MANDIR)
	install -m 755 $(XSDL) $(DESTDIR)$(BINDIR)/Xsdl
	install -m 644 $(XSDL).1 $(DESTDIR)$(MANDIR)/Xsdl.1

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/Xsdl $(DESTDIR)$(MANDIR)/Xsdl.1

# The program uses the shared libraries of this computer (SDL3, pixman
# ...): the package is for computers with the same system.
dist: all
	rm -rf $(DIST)/$(PKG)
	mkdir -p $(DIST)/$(PKG)
	cp $(XSDL) $(XSDL).1 README.md COPYING $(DIST)/$(PKG)/
	strip $(DIST)/$(PKG)/Xsdl
ifeq ($(OS),macos)
	codesign --force --sign - $(DIST)/$(PKG)/Xsdl
endif
	tar -C $(DIST) -czf $(DIST)/$(PKG).tar.gz $(PKG)
	@ls -l $(DIST)/$(PKG).tar.gz

# macOS: the application has its libraries, xkbcomp, the keyboard data
# and the basic fonts in it: it needs no Homebrew (see bundle.sh).
$(ICON): $(SDLDIR)/dist/macos/gen_icon.swift
	@mkdir -p $(BUILD)
	swift $< $(BUILD)

app: all $(ICON)
	@sh $(SDLDIR)/dist/macos/bundle.sh $(XSDL) $(VERSION) $(ICON) $(APP) "$(DEV_ID)"

# The disk image: the application and a link to /Applications. With DEV_ID
# it has a Developer ID signature, and with NOTARY_PROFILE Apple notarizes
# it (the profile is from "xcrun notarytool store-credentials").
dmg: app
	@rm -rf $(DMGDIR) $(DMG)
	@mkdir -p $(DMGDIR)
	cp -R $(APP) $(DMGDIR)/
	ln -s /Applications $(DMGDIR)/Applications
	hdiutil create -volname Xsdl -srcfolder $(DMGDIR) -ov -format UDZO $(DMG)
	@rm -rf $(DMGDIR)
ifneq ($(DEV_ID),)
	@echo "sign $(DMG) with the Developer ID"
	@codesign --force --timestamp --sign "$(DEV_ID)" $(DMG)
ifneq ($(NOTARY_PROFILE),)
	@# hdiutil sometimes leaves a diskimages-helper with a lock on the disk
	@# image: notarytool then waits and does not stop
	@for p in `lsof -t $(DMG) 2>/dev/null`; do \
	    ps -o comm= -p $$p | grep -q diskimages-helper && kill -9 $$p; \
	done; true
	xcrun notarytool submit $(DMG) --keychain-profile "$(NOTARY_PROFILE)" --wait
	xcrun stapler staple $(DMG)
else
	@echo "NOTARY_PROFILE is not set: the disk image is not notarized"
endif
else
	@echo "DEV_ID is not set (see .env.example): the disk image is for this computer only"
endif
	@ls -l $(DMG)

linux:
	sh $(SDLDIR)/dist/build-linux.sh "$(filter amd64 arm64,$(ARCH))" $(abspath $(DIST))

windows:
	sh $(SDLDIR)/dist/build-win32.sh i686 $(abspath $(DIST))
	sh $(SDLDIR)/dist/build-win32.sh aarch64 $(abspath $(DIST))

# macOS: the disk image. Other systems: the package of the program.
release: $(if $(filter macos,$(OS)),dmg,dist)
	sh $(SDLDIR)/dist/build-linux.sh amd64 $(abspath $(DIST))
	sh $(SDLDIR)/dist/build-linux.sh arm64 $(abspath $(DIST))
	sh $(SDLDIR)/dist/build-win32.sh i686 $(abspath $(DIST))
	sh $(SDLDIR)/dist/build-win32.sh aarch64 $(abspath $(DIST))
	cd $(DIST) && shasum -a 256 Xsdl-$(VERSION)-*.* > SHA256SUMS
	@cat $(DIST)/SHA256SUMS

clean:
	rm -rf $(BUILD)

distclean:
	rm -rf build
