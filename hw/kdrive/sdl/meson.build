# SPDX-License-Identifier: MIT OR X11

# The version of Xsdl. The Makefile at the top reads this line.
xsdl_version = '0.2.0'

srcs = [
    'sdl.c',
    'sdlclip.c',
    'sdlcursor.c',
    'sdlexec.c',
    'sdlfonts.c',
    'sdlhost.c',
    'sdlinit.c',
    'sdlinput.c',
    '../../stubs/ddxBeforeReset.c',
]

xsdl_c_args = [
    '-DXSDL_VERSION="@0@"'.format(xsdl_version),
    '-DXSDL_XSERVER_VERSION="@0@"'.format(meson.project_version()),
]

xsdl_dep = [
    common_dep,
    dependency('sdl3', version: '>= 3.2.0'),
]

# The connection dialog (option -Dxsdl_dialog=false: none). Its text is in
# a font of the operating system. The font library of the X server uses
# FreeType too. Without FreeType the dialog has the 8x8 font of SDL.
if get_option('xsdl_dialog')
    srcs += ['sdldialog.c', 'sdltext.c']
    xsdl_c_args += '-DXSDL_DIALOG'
    xsdl_freetype_dep = dependency('freetype2', required: false)
    if xsdl_freetype_dep.found()
        xsdl_dep += xsdl_freetype_dep
        xsdl_c_args += '-DXSDL_FREETYPE'
    endif
endif

# The MCP server for AI agents (option -Dxsdl_mcp=false: none). It uses
# Unix sockets and fork, so Windows has none.
build_xsdl_mcp = get_option('xsdl_mcp') and host_machine.system() != 'windows'
if build_xsdl_mcp
    srcs += [
        '../../xquartz/keysym2ucs.c',
        'mcphub.c',
        'mcpinput.c',
        'mcpjson.c',
        'mcplayout.c',
        'mcppng.c',
        'mcprecord.c',
        'mcpscreen.c',
        'mcpsrv.c',
        'mcptext.c',
        'mcptools.c',
    ]
    xsdl_c_args += '-DXSDL_MCP'
else
    srcs += 'mcpstub.c'
endif

# The XVideo extension: pictures in YUV formats, with a new size (option
# -Dxv=false: none).
if build_xv
    srcs += 'sdlvideo.c'
endif

# GLX: OpenGL from remote programs, drawn by the graphics card of this
# computer through SDL (option -Dglx=true). Not for Windows at this time.
if build_glx and host_machine.system() != 'windows'
    srcs += 'sdlglx.c'
    xsdl_c_args += '-DXSDL_GLX'
    xsdl_dep += dependency('gl', version: '>= 1.2')
endif

# macOS: sdlhost.c asks if a user is at the screen
if host_machine.system() == 'darwin'
    xsdl_dep += dependency('appleframeworks',
                           modules: ['CoreGraphics', 'CoreFoundation'])
endif

xsdl_server = executable(
    'Xsdl',
    srcs,
    include_directories: [
        inc,
        include_directories('../src'),
    ],
    dependencies: xsdl_dep,
    c_args: xsdl_c_args,
    # Windows: no console window when the user starts it with a double click
    win_subsystem: 'windows',
    link_with: [
        libxserver_main,
        kdrive,
        libxserver_fb,
        libxserver,
        libxserver_config,
        libxserver_xkeyboard_stubs,
        libxserver_xi_stubs,
        libxserver_glx,
        libglxvnd,
    ],
    install: true,
)

xsdl_man = configure_file(
    input: 'man/Xsdl.man',
    output: 'Xsdl.1',
    configuration: manpage_config,
)
install_man(xsdl_man)

# The tests start Xsdl without a window and speak the X protocol to it.
if host_machine.system() != 'windows'
    test('Xsdl',
        find_program('tests/xsdl-test.py'),
        args: [xsdl_server.full_path()],
        depends: xsdl_server,
        suite: 'xsdl',
        timeout: 300,
    )
endif
