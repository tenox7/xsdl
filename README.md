# Xsdl

Xsdl is an X server in a window, for macOS, Linux and Windows.
It shows the login screen or the programs of a remote UNIX computer.

![An OpenGL program of HP-UX in Xsdl. The graphics card of the Mac draws it](hw/kdrive/sdl/doc/hpux-opengl.png)
![The connection dialog](hw/kdrive/sdl/doc/dialog.png)

This repository is the [XLibre](https://github.com/X11Libre/xserver) X server with Xsdl added.
The source of Xsdl is in [hw/kdrive/sdl](hw/kdrive/sdl). It draws with [SDL3](https://libsdl.org).

## Features

| Feature | Notes |
|---|---|
| XDMCP | Query, indirect and broadcast. The login screen comes back when a session ends |
| 8 bit colour | A real PseudoColor screen with a colormap. Also depth 1, 15, 16 and 24 |
| Sharp pixels | One X pixel is one pixel of the window. `-zoom N` makes it N pixels |
| Old computers | Big-endian programs. Fonts from the font server of the remote computer |
| OpenGL | GLX of remote programs, drawn by the local graphics card. Also on 8 bit screens. Not on Windows |
| Extensions | 24 X extensions: RENDER, SHAPE, XKB, RANDR, XVideo, DPMS and more. The list is in the manual page |
| Copy and paste | Text between the X programs and your computer |
| Dialog | Start Xsdl with no arguments and fill in the computer name |
| MCP server | An AI agent uses the X screen: pictures, text, keys, mouse. Not on Windows |

## Packages

| System | Package |
|---|---|
| macOS 26 or later, Apple silicon | `Xsdl-*-macos-arm64.dmg`. Move Xsdl to Applications |
| Windows on x86, 32 and 64 bit | `Xsdl-*-win32.zip`. No installation |
| Windows on ARM (ARM64) | `Xsdl-*-winarm64.zip`. No installation |
| Linux, x86_64 and arm64 | `Xsdl-*-linux-*.tar.gz`, for Debian 13. Other systems: build it |

## Quick start

1. Get the package for your system from [Releases](https://github.com/tenox7/xsdl/releases).
2. Start Xsdl and fill in the dialog.

Or give the computer on the command line: `Xsdl -geometry 1280x1024x8 -ac -query HOST`.
All options are in the manual page: [Xsdl.man](hw/kdrive/sdl/man/Xsdl.man).

For an AI agent: `claude mcp add xsdl -- PATH/Xsdl -mcp`.
On macOS the program is `/Applications/Xsdl.app/Contents/MacOS/Xsdl`.

## Build

```
make deps
make
make test
sudo make install
```

`make deps` installs the libraries with Homebrew (macOS) or apt-get (Debian, Ubuntu).
`make dmg`, `make linux` and `make windows` make the packages. Linux and Windows use Docker.
`make help` shows all targets and options.

## License

MIT OR X11 for Xsdl. The X server has the licenses in [COPYING](COPYING).
