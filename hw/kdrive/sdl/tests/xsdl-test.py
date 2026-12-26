#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR X11
#
# Copyright © 2026 Antoni Sawicki
"""Tests for Xsdl. They need no window and no other X program.

usage: xsdl-test.py PATH-TO-Xsdl [TEST ...]

Each test starts Xsdl with -headless (the clipboard test: with the "dummy"
video driver of SDL) and speaks the X protocol (or the MCP protocol) to
it. Exit status: 0 = all tests passed, 1 = a test failed, 77 = the tests
cannot run here (meson shows this as "skipped").

On Windows the tests connect with TCP (127.0.0.1) to the displays from
XSDL_TEST_DISPLAY (default 20) up.
"""
import base64
import json
import os
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

TIMEOUT = 30
WINDOWS = sys.platform == 'win32'
# Windows: the display of the next server (there is no -displayfd)
next_display = [int(os.environ.get('XSDL_TEST_DISPLAY', '20'))]


class Skip(Exception):
    pass


class Server:
    """One Xsdl without a window. The server selects the display number.

    headless=False: Xsdl makes its window with the "dummy" video driver of
    SDL. No window shows, but the parts that -headless sets to off (the
    clipboard) are in use.
    """

    def __init__(self, xsdl, *args, headless=True):
        self.log = tempfile.TemporaryFile()
        env = dict(os.environ)
        if not headless:
            env.update(SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy',
                       SDL_VIDEO_DRIVER='dummy', SDL_AUDIO_DRIVER='dummy')
        if WINDOWS:
            self.start_tcp(xsdl, args, headless, env)
            return
        rfd, wfd = os.pipe()
        self.proc = subprocess.Popen(
            [xsdl, *(['-headless'] if headless else []), '-ac', '-nolisten',
             'tcp', '-displayfd', str(wfd), *args],
            pass_fds=[wfd], stdin=subprocess.DEVNULL, stdout=self.log,
            stderr=self.log, env=env)
        os.close(wfd)
        # the server writes the number and then the end of the line: read
        # all of it, or the second write of the server fails
        data = b''
        end = time.time() + TIMEOUT
        while not data.endswith(b'\n'):
            ready, _, _ = select.select([rfd], [], [],
                                        max(0, end - time.time()))
            part = os.read(rfd, 32) if ready else b''
            if not part:
                break
            data += part
        os.close(rfd)
        if not data.strip():
            self.not_started(headless)
        self.display = int(data)

    def start_tcp(self, xsdl, args, headless, env):
        """Windows: start the server on a free display number and wait
        until its TCP port answers."""
        while True:
            display = next_display[0]
            next_display[0] += 1
            with socket.socket() as probe:
                if probe.connect_ex(('127.0.0.1', 6000 + display)) != 0:
                    break
        self.proc = subprocess.Popen(
            [xsdl, *(['-headless'] if headless else []), '-ac', '-listen',
             'tcp', ':%d' % display, *args],
            stdin=subprocess.DEVNULL, stdout=self.log, stderr=self.log,
            env=env)
        end = time.time() + TIMEOUT
        while time.time() < end and self.proc.poll() is None:
            with socket.socket() as probe:
                if probe.connect_ex(('127.0.0.1', 6000 + display)) == 0:
                    self.display = display
                    return
            time.sleep(0.2)
        self.not_started(headless)

    def not_started(self, headless):
        text = self.output()
        self.stop()
        if 'xkbcomp' in text or 'XKB' in text:
            raise Skip('the X server cannot make a keymap (xkbcomp)')
        if not headless and 'SDL_Init' in text:
            raise Skip('SDL has no "dummy" video driver here')
        raise RuntimeError('Xsdl did not start:\n' + text)

    def output(self):
        self.log.seek(0)
        return self.log.read().decode(errors='replace')

    def __enter__(self):
        return self

    def __exit__(self, kind, error, trace):
        code = self.stop()
        if kind and kind is not Skip:
            # show why: the status and the last lines of the server
            lines = self.output().strip().split('\n')[-25:]
            sys.stderr.write('--- Xsdl, exit status %r:\n%s\n---\n' %
                             (code, '\n'.join(lines)))
        return False

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(TIMEOUT)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        return self.proc.returncode


class X:
    """A very small X client.

    order: '<' = little-endian, '>' = big-endian. All formats for
    struct in this class and in the tests have no byte order character:
    pack() and unpack() of this class add the order of the client.
    """

    def __init__(self, display, order='<', timeout=TIMEOUT):
        self.order = order
        self.events = []
        if WINDOWS:
            self.sock = socket.socket()
            self.sock.settimeout(timeout)
            self.sock.connect(('127.0.0.1', 6000 + display))
        else:
            self.sock = socket.socket(socket.AF_UNIX)
            self.sock.settimeout(timeout)
            self.sock.connect('/tmp/.X11-unix/X%d' % display)
        self.seq = 0
        self.sock.sendall(self.pack('BxHHHHxx', 0x6c if order == '<' else
                                    0x42, 11, 0, 0, 0))
        head = self.read(8)
        ok, _major, _minor, words = self.unpack('BxHHH', head)
        body = self.read(words * 4)
        if ok != 1:
            raise RuntimeError('the X server refused the connection: ' +
                               body[:head[1]].decode(errors='replace'))
        (_release, self.id_base, _id_mask, _motion, vendor_len, _max_req,
         _screens, formats) = self.unpack('IIIIHHBB', body, 0)
        self.vendor = body[32:32 + vendor_len].decode()
        pos = 32 + ((vendor_len + 3) & ~3) + formats * 8
        (self.root, self.colormap, _white, _black, _mask, self.width,
         self.height, self.width_mm, self.height_mm, _min_maps, _max_maps,
         self.root_visual, _bs, _su, self.root_depth, depths) = \
            self.unpack('IIIIIHHHHHHIBBBB', body, pos)
        pos += 40
        self.visuals = {}       # visual id -> (depth, class)
        for _ in range(depths):
            depth, count = self.unpack('BxHxxxx', body, pos)
            pos += 8
            for _ in range(count):
                vid, vclass = self.unpack('IB', body, pos)
                self.visuals[vid] = (depth, vclass)
                pos += 24
        self.next_id = self.id_base

    def pack(self, fmt, *values):
        return struct.pack(self.order + fmt, *values)

    def unpack(self, fmt, data, offset=0):
        return struct.unpack_from(self.order + fmt, data, offset)

    def read(self, count):
        data = b''
        while len(data) < count:
            part = self.sock.recv(count - len(data))
            if not part:
                raise RuntimeError('the X server closed the connection')
            data += part
        return data

    def new_id(self):
        self.next_id += 1
        return self.next_id

    def request(self, opcode, data_byte, body):
        """The bytes of one request. body: the bytes after the header."""
        body += b'\0' * (-len(body) % 4)
        self.seq = (self.seq + 1) & 0xffff
        return self.pack('BBH', opcode, data_byte, 1 + len(body) // 4) + body

    def send(self, opcode, data_byte, body):
        """Send one request. body: the bytes after the 4 byte header."""
        self.sock.sendall(self.request(opcode, data_byte, body))
        return self.seq

    def reply(self, seq):
        """The reply to the request seq. Events go to self.events."""
        while True:
            head = self.read(32)
            kind = head[0]
            if kind == 0:
                code, got = self.unpack('xBH', head)
                raise RuntimeError('X error %d for request %d' % (code, got))
            if kind == 1:
                extra = self.unpack('I', head, 4)[0]
                data = head + self.read(extra * 4)
                if self.unpack('H', head, 2)[0] == seq:
                    return data
            else:
                self.events.append(head)

    def event(self, kind, timeout=TIMEOUT):
        """Wait for the next event of this kind; other events are dropped."""
        end = time.time() + timeout
        while True:
            while self.events:
                head = self.events.pop(0)
                if head[0] & 0x7f == kind:
                    return head
            ready, _, _ = select.select([self.sock], [], [],
                                        max(0, end - time.time()))
            if not ready:
                raise RuntimeError('no event %d in %d s' % (kind, timeout))
            head = self.read(32)
            if head[0] == 0:
                code, got = self.unpack('xBH', head)
                raise RuntimeError('X error %d for request %d' % (code, got))
            if head[0] == 1:
                self.read(self.unpack('I', head, 4)[0] * 4)
            else:
                self.events.append(head)

    def atom(self, name):
        raw = name.encode()
        data = self.reply(self.send(16, 0, self.pack('Hxx', len(raw)) + raw))
        return self.unpack('I', data, 8)[0]

    def window(self, event_mask=0):
        """A new InputOnly window, not mapped."""
        wid = self.new_id()
        self.send(1, 0, self.pack('IIhhHHHHIII', wid, self.root, 0, 0, 1, 1,
                                  0, 2, 0, 0x800, event_mask))
        return wid

    def change_property(self, window, prop, kind, fmt, data, count):
        self.send(18, 0, self.pack('IIIBxxxI', window, prop, kind, fmt,
                                   count) + data)

    def get_property(self, window, prop, delete=False):
        """(type, format, data) of a property, all of it."""
        data = self.reply(self.send(20, 1 if delete else 0, self.pack(
            'IIIII', window, prop, 0, 0, 0x1fffffff)))
        kind, _after, count = self.unpack('III', data, 8)
        fmt = data[1]
        return kind, fmt, data[32:32 + count * (fmt // 8 if fmt else 0)]

    def sync(self):
        """Wait until the server did all requests (GetInputFocus)."""
        self.reply(self.send(43, 0, b''))

    def extension(self, name):
        """The major opcode of an extension, or 0."""
        raw = name.encode()
        data = self.reply(self.send(98, 0, self.pack('Hxx', len(raw)) +
                                    raw))
        present, opcode = self.unpack('BB', data, 8)
        return opcode if present else 0

    def children(self, window):
        """The number of child windows (QueryTree)."""
        data = self.reply(self.send(15, 0, self.pack('I', window)))
        return self.unpack('H', data, 16)[0]

    def geometry(self, drawable):
        data = self.reply(self.send(14, 0, self.pack('I', drawable)))
        return self.unpack('HH', data, 16)

    def fill(self, drawable, pixel, x, y, w, h):
        gc = self.new_id()
        # CreateGC with a foreground (value mask 4)
        self.send(55, 0, self.pack('IIII', gc, drawable, 4, pixel))
        self.send(70, 0, self.pack('IIhhHH', drawable, gc, x, y, w, h))
        self.send(60, 0, self.pack('I', gc))

    def image(self, drawable, x, y, w, h):
        """The pixels of a rectangle, as bytes (ZPixmap)."""
        data = self.reply(self.send(73, 2, self.pack(
            'IhhHHI', drawable, x, y, w, h, 0xffffffff)))
        return data[32:]

    def close(self):
        self.sock.close()


def check(condition, text):
    if not condition:
        raise AssertionError(text)


PSEUDO_COLOR, TRUE_COLOR = 3, 4


def test_depth8(xsdl):
    """The 8 bit mode is a real one: PseudoColor, one byte for each pixel."""
    with Server(xsdl, '-geometry', '320x240x8') as server:
        x = X(server.display)
        check((x.width, x.height) == (320, 240), 'size %dx%d' %
              (x.width, x.height))
        check(x.root_depth == 8, 'root depth %d' % x.root_depth)
        check(x.visuals[x.root_visual] == (8, PSEUDO_COLOR),
              'the default visual is not PseudoColor: %r' %
              (x.visuals[x.root_visual],))

        # a colour cell that the client can change: AllocColorCells,
        # StoreColors, QueryColors
        data = x.reply(x.send(86, 0, struct.pack('<IHH', x.colormap, 1, 0)))
        pixel = struct.unpack_from('<I', data, 32)[0]
        x.send(89, 0, struct.pack('<IIHHHBx', x.colormap, pixel, 0x1200,
                                  0x3400, 0x5600, 7))
        data = x.reply(x.send(91, 0, struct.pack('<II', x.colormap, pixel)))
        rgb = struct.unpack_from('<HHH', data, 32)
        check([c >> 8 for c in rgb] == [0x12, 0x34, 0x56],
              'the colour cell has %r' % (rgb,))

        # the framebuffer holds the pixel number, not a colour
        x.fill(x.root, pixel, 10, 10, 8, 8)
        got = x.image(x.root, 10, 10, 8, 8)
        check(got[:8] == bytes([pixel]) * 8, 'pixels %r' % got[:8])
        # old GTK 2 programs draw wrong text without RENDER
        check(x.extension('RENDER'), 'no RENDER at depth 8')
        x.close()


def test_depth24(xsdl):
    """Depth 24: TrueColor, and the extensions that programs expect."""
    with Server(xsdl, '-geometry', '640x480x24') as server:
        x = X(server.display)
        check(x.root_depth == 24, 'root depth %d' % x.root_depth)
        check(x.visuals[x.root_visual] == (24, TRUE_COLOR),
              'the default visual is not TrueColor')
        # xdm removes all children of the root window before the login
        # and cannot remove a window that the server made
        check(x.children(x.root) == 0, 'the root window has children')
        names = ['RANDR', 'RENDER', 'XFIXES', 'DAMAGE', 'Composite',
                 'XInputExtension', 'XKEYBOARD', 'SHAPE', 'SYNC', 'XTEST',
                 'BIG-REQUESTS', 'DOUBLE-BUFFER']
        if not WINDOWS:
            # Windows has no shared memory of System V
            names.append('MIT-SHM')
        for name in names:
            check(x.extension(name), 'no extension ' + name)
        x.fill(x.root, 0x123456, 0, 0, 4, 4)
        got = x.image(x.root, 0, 0, 4, 4)
        check(struct.unpack_from('<I', got)[0] & 0xffffff == 0x123456,
              'pixel %r' % got[:4])
        x.close()


def deep_window(x, rect, background, border_pixel, visual=None):
    """A mapped window with 24 bit colour and a border of 4 pixels, on a
    screen of any depth. rect: x, y, width, height. visual: a visual
    with 24 bit colour (default: the first)."""
    if visual is None:
        visual = [v for v, kind in sorted(x.visuals.items())
                  if kind == (24, TRUE_COLOR)][0]
    colormap = x.new_id()
    x.send(78, 0, x.pack('III', colormap, x.root, visual))
    wid = x.new_id()
    # background pixel, border pixel, override-redirect, colormap
    x.send(1, 24, x.pack('IIhhHHHHIIIIII', wid, x.root, *rect, 4, 1, visual,
                         0x2 | 0x8 | 0x200 | 0x2000, background,
                         border_pixel, 1, colormap))
    x.send(8, 0, x.pack('I', wid))
    return wid, colormap


def test_overlay(xsdl):
    """A screen with 256 colours has a second layer with 24 bit colour."""
    with Server(xsdl, '-geometry', '320x240x8', '-nooverlay') as server:
        x = X(server.display)
        check((24, TRUE_COLOR) not in x.visuals.values(),
              '-nooverlay: there is a visual with 24 bit colour')
        x.close()
    with Server(xsdl, '-geometry', '320x240x8') as server:
        x = X(server.display)
        check(x.visuals[x.root_visual] == (8, PSEUDO_COLOR),
              'the default visual is not PseudoColor')
        check((24, TRUE_COLOR) in x.visuals.values(),
              'no visual with 24 bit colour')

        def pixel(drawable, px, py):
            return struct.unpack_from('<I', x.image(drawable, px, py, 1,
                                                    1))[0] & 0xffffff

        x.fill(x.root, 7, 0, 0, 320, 240)
        wid, colormap = deep_window(x, (100, 60, 80, 50), 0x102030, 0xff8000)
        check(pixel(wid, 0, 0) == 0x102030, 'background %06x' %
              pixel(wid, 0, 0))
        x.fill(wid, 0x123456, 10, 10, 20, 20)
        check(pixel(wid, 15, 15) == 0x123456, 'pixel %06x' %
              pixel(wid, 15, 15))
        # the first layer has pixel numbers as before
        check(x.image(x.root, 5, 5, 1, 1)[:1] == b'\x07', 'root pixel')

        # a colormap of the second layer does not take the palette away
        # from the default colormap (InstallColormap,
        # ListInstalledColormaps)
        x.send(81, 0, x.pack('I', colormap))
        data = x.reply(x.send(83, 0, x.pack('I', x.root)))
        count = x.unpack('H', data, 8)[0]
        check(x.unpack('%dI' % count, data, 32) == (x.colormap,),
              'the default colormap is not the installed one')

        # the pixels go with the window, and the screen can change its size
        x.send(12, 0, x.pack('IHxxii', wid, 3, 200, 150))
        check(pixel(wid, 15, 15) == 0x123456, 'pixel after the move')
        randr = x.extension('RANDR')
        check(randr, 'no RANDR')
        x.reply(x.send(randr, 0, x.pack('II', 1, 3)))
        info = x.reply(x.send(randr, 5, x.pack('I', x.root)))
        when, config = x.unpack('II', info, 12)
        sizes = [x.unpack('HH', info, 32 + 8 * i)
                 for i in range(x.unpack('H', info, 20)[0])]
        x.reply(x.send(randr, 2, x.pack('IIIHHHxx', x.root, when, config,
                                        sizes.index((640, 480)), 1, 0)))
        check(x.geometry(x.root) == (640, 480), 'size after RandR')
        x.fill(wid, 0x654321, 0, 0, 80, 50)
        check(pixel(wid, 40, 25) == 0x654321, 'pixel after the resize')
        x.close()


def yuv_picture(kind, pitches, offsets, size):
    """A picture of 16x16 pixels: the left half is white, the right half
    is red (ITU-R BT.601). kind: the name of the format."""
    white, red = (235, 128, 128), (81, 90, 240)         # Y, U, V
    data = bytearray(size)
    for row in range(16):
        for col in range(16):
            luma, blue, red_part = white if col < 8 else red
            if kind in ('YV12', 'I420'):
                data[row * pitches[0] + col] = luma
                first, second = ((red_part, blue) if kind == 'YV12' else
                                 (blue, red_part))
                data[offsets[1] + (row // 2) * pitches[1] + col // 2] = first
                data[offsets[2] + (row // 2) * pitches[2] + col // 2] = second
            else:
                at = row * pitches[0] + (col // 2) * 4
                if kind == 'YUY2':
                    data[at + (col & 1) * 2] = luma
                    data[at + 1], data[at + 3] = blue, red_part
                else:
                    data[at + 1 + (col & 1) * 2] = luma
                    data[at], data[at + 2] = blue, red_part
    return bytes(data)


def video_checks(x, wid):
    """XVideo: put pictures in all formats into a window with 24 bit
    colour, four times the size, and read the pixels back."""
    video = x.extension('XVideo')
    check(video, 'no XVideo')
    data = x.reply(x.send(video, 1, x.pack('I', wid)))  # QueryAdaptors
    check(x.unpack('H', data, 8)[0] == 1, 'not one adaptor')
    port, name_size, ports = x.unpack('IHH', data, 32)
    check(data[44:44 + name_size] == b'Xsdl video' and ports >= 1,
          'adaptor %r' % data[44:44 + name_size])

    gc = x.new_id()
    x.send(55, 0, x.pack('III', gc, wid, 0))
    place = 0
    for kind in ('YV12', 'I420', 'YUY2', 'UYVY'):
        code = struct.unpack('<I', kind.encode())[0]
        # QueryImageAttributes
        data = x.reply(x.send(video, 17, x.pack('IIHH', port, code, 16,
                                                16)))
        planes, size, width, height = x.unpack('IIHH', data, 8)
        check((width, height) == (16, 16), '%s: size' % kind)
        pitches = x.unpack('%dI' % planes, data, 32)
        offsets = x.unpack('%dI' % planes, data, 32 + 4 * planes)
        # PutImage: all of the picture, to 64x64 pixels
        x.send(video, 18, x.pack('IIIIhhHHhhHHHH', port, wid, gc, code,
                                 0, 0, 16, 16, place, 4, 64, 64, 16, 16) +
               yuv_picture(kind, pitches, offsets, size))
        got = x.image(wid, place, 4, 64, 64)
        left = struct.unpack_from('<I', got, (32 * 64 + 12) * 4)[0]
        right = struct.unpack_from('<I', got, (32 * 64 + 52) * 4)[0]
        check(left & 0xf0f0f0 == 0xf0f0f0, '%s: white is %06x' %
              (kind, left & 0xffffff))
        check(right & 0xf0e0e0 == 0xf00000, '%s: red is %06x' %
              (kind, right & 0xffffff))
        place += 70
    # a part of the picture (the red half), and a request that is too short
    x.send(video, 18, x.pack('IIIIhhHHhhHHHH', port, wid, gc, code, 8, 0,
                             8, 16, 0, 80, 32, 32, 16, 16) +
           yuv_picture(kind, pitches, offsets, size))
    got = struct.unpack_from('<I', x.image(wid, 2, 96, 1, 1))[0]
    check(got & 0xf0e0e0 == 0xf00000, 'part: %06x' % (got & 0xffffff))
    seq = x.send(video, 18, x.pack('IIIIhhHHhhHHHH', port, wid, gc, code,
                                   0, 0, 16, 16, 0, 0, 64, 64, 4096, 4096) +
                 b'\0' * 64)
    try:
        x.sync()
        check(False, 'a short PutImage request gave no error')
    except RuntimeError as error:
        check('X error 16 for request %d' % seq in str(error), str(error))


def test_video(xsdl):
    """The XVideo extension draws pictures in YUV formats."""
    with Server(xsdl, '-geometry', '400x300x24') as server:
        x = X(server.display)
        wid = x.new_id()
        x.send(1, 0, x.pack('IIhhHHHHIIII', wid, x.root, 0, 0, 300, 200, 0,
                             1, 0, 0x2 | 0x200, 0, 1))
        x.send(8, 0, x.pack('I', wid))
        video_checks(x, wid)
        x.close()
    # 256 colours: the pictures go to the windows of the second layer
    with Server(xsdl, '-geometry', '400x300x8') as server:
        x = X(server.display)
        wid, _ = deep_window(x, (0, 0, 300, 200), 0, 0)
        video_checks(x, wid)
        x.close()


def glx_checks(x):
    """GLX: an OpenGL context draws in a window with two buffers, and the
    picture comes into the window at SwapBuffers."""
    glx = x.extension('GLX')
    if not glx:
        raise Skip('Xsdl has no OpenGL here')
    data = x.reply(x.send(glx, 7, x.pack('II', 1, 4)))     # QueryVersion
    check(x.unpack('II', data, 8) == (1, 4), 'GLX version')
    data = x.reply(x.send(glx, 14, x.pack('I', 0)))    # GetVisualConfigs
    count, props = x.unpack('II', data, 8)
    configs = [x.unpack('%dI' % props, data, 32 + i * props * 4)
               for i in range(count)]
    # the visual, RGBA, 8 bits of red, two buffers
    visual = [c[0] for c in configs if c[2] and c[3] == 8 and c[11]]
    check(visual, 'no visual with two buffers')
    check(x.visuals.get(visual[0]) == (24, TRUE_COLOR), 'the GLX visual')
    wid, _ = deep_window(x, (10, 10, 120, 100), 0, 0, visual[0])
    context = x.new_id()
    x.send(glx, 3, x.pack('IIIIBxxx', context, visual[0], 0, 0, 0))
    data = x.reply(x.send(glx, 5, x.pack('III', wid, context, 0)))
    tag = x.unpack('I', data, 8)[0]                     # MakeCurrent
    # Render: glClearColor, glClear, then a second colour in a rectangle
    # at the origin of OpenGL (bottom left): glEnable(GL_SCISSOR_TEST),
    # glScissor, glClearColor, glClear
    x.send(glx, 1, x.pack('I', tag) +
           x.pack('HHffff', 20, 130, 0.2, 0.4, 0.8, 1.0) +
           x.pack('HHI', 8, 127, 0x4000) +
           x.pack('HHI', 8, 139, 0x0c11) +
           x.pack('HHiiii', 20, 103, 0, 0, 40, 20) +
           x.pack('HHffff', 20, 130, 1.0, 0.6, 0.0, 1.0) +
           x.pack('HHI', 8, 127, 0x4000))
    check(struct.unpack_from('<I', x.image(wid, 60, 50, 1, 1))[0] &
          0xffffff == 0, 'the picture shows before SwapBuffers')
    x.send(glx, 11, x.pack('II', tag, wid))              # SwapBuffers

    def near(place, want):
        got = struct.unpack_from('<I', x.image(wid, *place, 1, 1))[0]
        return all(abs((got >> s & 255) - (want >> s & 255)) <= 2
                   for s in (0, 8, 16)), '%06x at %r' % (got & 0xffffff,
                                                         place)
    check(*near((60, 10), 0x3366cc))
    check(*near((60, 79), 0x3366cc))
    check(*near((20, 90), 0xff9900))
    check(*near((39, 80), 0xff9900))
    check(*near((40, 90), 0x3366cc))
    x.send(glx, 5, x.pack('III', 0, 0, tag))    # MakeCurrent: no context
    x.send(glx, 4, x.pack('I', context))                # DestroyContext
    x.sync()


def test_glx(xsdl):
    """OpenGL (GLX) also with no window, with the option +iglx."""
    with Server(xsdl, '-geometry', '400x300x24', '+iglx') as server:
        x = X(server.display)
        glx_checks(x)
        x.close()
    # 256 colours: OpenGL draws in the second layer
    with Server(xsdl, '-geometry', '400x300x8', '+iglx') as server:
        x = X(server.display)
        check(x.root_depth == 8, 'the depth of the root window')
        glx_checks(x)
        x.close()
    # not asked for: a server with no window has no GLX
    with Server(xsdl, '-geometry', '400x300x24') as server:
        x = X(server.display)
        check(not x.extension('GLX'), 'GLX without +iglx')
        x.close()


def test_depths(xsdl):
    """The other depths start and have the correct root depth."""
    for depth in (1, 15, 16):
        with Server(xsdl, '-geometry', '200x100', '-depth',
                    str(depth)) as server:
            x = X(server.display)
            check(x.root_depth == depth, 'depth %d gives root depth %d' %
                  (depth, x.root_depth))
            check((x.width, x.height) == (200, 100), 'size')
            x.close()


def test_resize(xsdl):
    """A client changes the size of the screen with RandR."""
    with Server(xsdl, '-geometry', '640x480x8') as server:
        x = X(server.display)
        randr = x.extension('RANDR')
        check(randr, 'no RANDR')
        x.reply(x.send(randr, 0, struct.pack('<II', 1, 1)))    # QueryVersion

        for _ in range(3):
            for want in ((800, 600), (1280, 1024), (320, 240), (640, 480)):
                # GetScreenInfo: the list of sizes
                data = x.reply(x.send(randr, 5, struct.pack('<I', x.root)))
                stamp, config_stamp, count = struct.unpack_from('<IIH', data,
                                                                12)
                sizes = [struct.unpack_from('<HH', data, 32 + 8 * i)
                         for i in range(count)]
                check(want in sizes, 'RandR does not offer %dx%d' % want)
                # SetScreenConfig
                data = x.reply(x.send(randr, 2, struct.pack(
                    '<IIIHHHxx', x.root, stamp, config_stamp,
                    sizes.index(want), 1, 0)))
                check(data[1] == 0, 'SetScreenConfig status %d' % data[1])
                check(x.geometry(x.root) == want,
                      'the root window is %r, not %r' %
                      (x.geometry(x.root), want))
                # the new framebuffer works, also in the last pixel
                x.fill(x.root, 9, want[0] - 4, want[1] - 4, 4, 4)
                got = x.image(x.root, want[0] - 4, want[1] - 4, 4, 4)
                check(got[:4] == b'\x09' * 4, 'pixels after the resize')
        x.close()
        # a new client sees the last size
        x = X(server.display)
        check((x.width, x.height) == (640, 480), 'size for a new client')
        x.close()


def test_many_clients(xsdl):
    """Clients come and go; the server stays and stops cleanly."""
    with Server(xsdl, '-geometry', '320x240x8') as server:
        clients = [X(server.display) for _ in range(20)]
        for i, x in enumerate(clients):
            x.fill(x.root, i, i * 4, 0, 4, 4)
            x.sync()
        for x in clients[::2]:
            x.close()
        for x in clients[1::2]:
            x.sync()
            x.close()
        x = X(server.display)
        x.sync()
        x.close()
        check(server.proc.poll() is None, 'the server stopped')
        code = server.stop()
        # Windows has no SIGTERM: the stop kills the server (status 1)
        check(code == 0 or WINDOWS, 'exit status %r at stop' % code)


def test_big_endian(xsdl):
    """A client with the other byte order: old UNIX computers have it."""
    with Server(xsdl, '-geometry', '320x240x24') as server:
        # Xsdl permits these clients by default
        x = X(server.display, order='>', timeout=5)
        check((x.width, x.height, x.root_depth) == (320, 240, 24),
              'the screen is %dx%d depth %d' % (x.width, x.height,
                                                x.root_depth))
        x.fill(x.root, 0x123456, 0, 0, 4, 4)
        got = x.image(x.root, 0, 0, 4, 4)
        check(got[1:4] == b'\x12\x34\x56' or got[:3] == b'\x56\x34\x12',
              'pixel %r' % got[:4])

        # RENDER SetPictureFilter and the next request in one write: the
        # server swapped bytes after the end of the first request
        render = x.extension('RENDER')
        check(render, 'no RENDER')
        x.reply(x.send(render, 0, x.pack('II', 0, 11)))     # QueryVersion
        data = x.reply(x.send(render, 1, b''))        # QueryPictFormats
        formats, screens = x.unpack('II', data, 8)
        pos = 32 + formats * 28
        check(screens >= 1, 'no screen in QueryPictFormats')
        depths = x.unpack('I', data, pos)[0]
        pos += 8
        pict_format = 0
        for _ in range(depths):
            count = x.unpack('xxH', data, pos)[0]
            pos += 8
            for _ in range(count):
                visual, fmt = x.unpack('II', data, pos)
                pos += 8
                if visual == x.root_visual:
                    pict_format = fmt
        check(pict_format, 'no picture format for the root visual')
        pixmap, picture = x.new_id(), x.new_id()
        x.send(53, 24, x.pack('IIHH', pixmap, x.root, 16, 16))
        x.send(render, 4, x.pack('IIII', picture, pixmap, pict_format, 0))
        x.sync()
        for name in (b'nearest', b'bilinear', b'fast', b'good', b'best'):
            both = x.request(render, 30, x.pack('IHxx', picture, len(name)) +
                             name)
            both += x.request(43, 0, b'')               # GetInputFocus
            x.sock.sendall(both)
            x.reply(x.seq)
        x.close()

    # the option sets this to off
    with Server(xsdl, '-geometry', '320x240x24',
                '-byteswappedclients') as server:
        try:
            X(server.display, order='>', timeout=5).close()
            refused = False
        except RuntimeError:
            refused = True
        check(refused, '-byteswappedclients did not refuse the client')
        X(server.display).close()


SELECTION_REQUEST, SELECTION_NOTIFY, PROPERTY_NOTIFY = 30, 31, 28
PROPERTY_CHANGE_MASK = 1 << 22


def serve_selection(x, text, utf8, targets, count=2):
    """Answer the conversion requests for a selection that x owns."""
    for _ in range(count):
        ev = x.event(SELECTION_REQUEST, 10)
        _time, _owner, requestor, selection, target, prop = \
            x.unpack('IIIIII', ev, 4)
        if target == targets:
            x.change_property(requestor, prop, 4, 32,
                              x.pack('II', targets, utf8), 2)
        elif target == utf8:
            x.change_property(requestor, prop, utf8, 8, text, len(text))
        else:
            prop = 0
        x.send(25, 0, x.pack('II', requestor, 0) + x.pack(
            'BxxxIIIII', SELECTION_NOTIFY, 0, requestor, selection, target,
            prop) + b'\0' * 8)
        x.sync()
        if target == utf8:
            return
    raise RuntimeError('the server did not ask for the text')


def paste(x, selection, target, incr):
    """Get the text of a selection, as a requestor does (ICCCM)."""
    window = x.window(PROPERTY_CHANGE_MASK)
    prop = x.atom('XSDL_TEST')
    x.send(24, 0, x.pack('IIIII', window, selection, target, prop, 0))
    ev = x.event(SELECTION_NOTIFY, 10)
    check(x.unpack('I', ev, 20)[0] == prop, 'the conversion was refused')
    kind, _fmt, data = x.get_property(window, prop, delete=True)
    if kind != incr:
        return data, False
    data = b''
    while True:                 # each part comes after the delete
        while True:
            ev = x.event(PROPERTY_NOTIFY, 10)
            if x.unpack('II', ev, 4) == (window, prop) and ev[16] == 0:
                break
        _kind, _fmt, part = x.get_property(window, prop, delete=True)
        if not part:
            return data, True
        data += part


def test_clipboard(xsdl):
    """Copy and paste: an X program to the host and back to an X program."""
    if sys.platform == 'win32':
        raise Skip('not for Windows')
    with Server(xsdl, '-geometry', '320x240x24', headless=False) as server:
        for text in ('Xsdl \u2713 clipboard'.encode(),
                     bytes(range(0x20, 0x7f)) * 2200):  # 209 kB: in parts
            a = X(server.display)
            clipboard, utf8, targets, incr = (
                a.atom('CLIPBOARD'), a.atom('UTF8_STRING'),
                a.atom('TARGETS'), a.atom('INCR'))
            owner = a.window()
            # the X program "copies": the server asks for the text and
            # gives it to the host
            a.send(22, 0, a.pack('III', owner, clipboard, 0))
            a.sync()
            serve_selection(a, text, utf8, targets)
            a.sync()
            time.sleep(0.3)     # the server gets the property and the text
            a.close()           # the program stops: the host has the text

            b = X(server.display)
            # xdm removes all children of the root window before the
            # login. It cannot remove a window that the server made.
            check(b.children(b.root) == 0, 'the root window has children')
            end = time.time() + 10
            while True:         # the server becomes the owner
                data = b.reply(b.send(23, 0, b.pack('I', clipboard)))
                if b.unpack('I', data, 8)[0]:
                    break
                check(time.time() < end, 'the host text did not come back')
                time.sleep(0.05)
            got, parts = paste(b, clipboard, utf8, incr)
            check(got == text, 'paste gives %d bytes, not %d: %r' %
                  (len(got), len(text), got[:40]))
            check(parts == (len(text) > 128 * 1024),
                  'INCR was %sused for %d bytes' %
                  ('' if parts else 'not ', len(text)))
            # the list of formats
            data, _ = paste(b, clipboard, targets, incr)
            atoms = struct.unpack('<%dI' % (len(data) // 4), data)
            check(utf8 in atoms and 31 in atoms, 'TARGETS: %r' % (atoms,))
            b.close()


def png_rgb(png, px, py):
    """The (red, green, blue) of one pixel of a PNG file: 8 bits for each
    sample, RGB, not interlaced."""
    width, _height, bits, kind = struct.unpack_from('>IIBB', png, 16)
    check((bits, kind) == (8, 2), 'the PNG file is not RGB')
    data, pos = b'', 8
    while pos < len(png):
        size, name = struct.unpack_from('>I4s', png, pos)
        if name == b'IDAT':
            data += png[pos + 8:pos + 8 + size]
        pos += 12 + size
    raw = zlib.decompress(data)
    stride = width * 3
    prev = bytearray(stride)
    for row in range(py + 1):
        start = row * (stride + 1)
        kind = raw[start]
        line = bytearray(raw[start + 1:start + 1 + stride])
        for i in range(stride):
            left = line[i - 3] if i >= 3 else 0
            up = prev[i]
            corner = prev[i - 3] if i >= 3 else 0
            if kind == 1:
                line[i] = (line[i] + left) & 255
            elif kind == 2:
                line[i] = (line[i] + up) & 255
            elif kind == 3:
                line[i] = (line[i] + (left + up) // 2) & 255
            elif kind == 4:
                guess = left + up - corner
                near = min((abs(guess - left), 0), (abs(guess - up), 1),
                           (abs(guess - corner), 2))[1]
                line[i] = (line[i] + (left, up, corner)[near]) & 255
        prev = line
    return tuple(prev[px * 3:px * 3 + 3])


def test_mcp(xsdl):
    """The MCP server: open a display, read the screen, close."""
    if sys.platform == 'win32':
        raise Skip('no MCP server on Windows')
    usage = subprocess.run([xsdl, '-help'], stdin=subprocess.DEVNULL,
                           capture_output=True, timeout=TIMEOUT, check=False)
    if b'-mcp ' not in usage.stdout + usage.stderr:
        raise Skip('this build has no MCP server')
    with tempfile.TemporaryDirectory() as runtime:
        env = dict(os.environ, XSDL_RUNTIME_DIR=runtime)
        hub = subprocess.Popen([xsdl, '-mcp'], stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE,
                               stderr=subprocess.DEVNULL, env=env)
        number = [0]

        def rpc(method, params=None):
            number[0] += 1
            msg = {'jsonrpc': '2.0', 'id': number[0], 'method': method}
            if params is not None:
                msg['params'] = params
            hub.stdin.write((json.dumps(msg) + '\n').encode())
            hub.stdin.flush()
            end = time.time() + TIMEOUT
            while True:
                ready, _, _ = select.select([hub.stdout], [], [],
                                            max(0, end - time.time()))
                check(ready, 'no answer to ' + method)
                line = hub.stdout.readline()
                check(line, 'the MCP server closed its output')
                answer = json.loads(line)
                if answer.get('id') == number[0]:
                    check('error' not in answer, 'error for %s: %r' %
                          (method, answer.get('error')))
                    return answer['result']

        def tool(name, args):
            result = rpc('tools/call', {'name': name, 'arguments': args})
            text = ' '.join(c.get('text', '') for c in result['content'])
            check(not result.get('isError'), '%s: %s' % (name, text))
            return result['content'], text

        try:
            result = rpc('initialize', {
                'protocolVersion': '2025-06-18', 'capabilities': {},
                'clientInfo': {'name': 'xsdl-test', 'version': '1'}})
            check('serverInfo' in result, 'no serverInfo')
            hub.stdin.write(b'{"jsonrpc":"2.0",'
                            b'"method":"notifications/initialized"}\n')
            hub.stdin.flush()
            tools = {t['name']: t for t in rpc('tools/list')['tools']}
            for name in ('session-open', 'screenshot', 'key', 'mouse-click'):
                check(name in tools, 'no tool ' + name)
            options = tools['session-open']['inputSchema']['properties']
            for name in ('depth', 'headless', 'opengl'):
                check(name in options, 'session-open has no ' + name)

            _, text = tool('session-open', {
                'name': 't1', 'width': 400, 'height': 300, 'depth': 8,
                'allow_any_client': False})
            check('400x300' in text, 'session-open: ' + text)
            content, text = tool('screenshot', {'session': 't1'})
            images = [c for c in content if c['type'] == 'image']
            check(images, 'no picture: ' + text)
            png = base64.b64decode(images[0]['data'])
            check(png[:8] == b'\x89PNG\r\n\x1a\n', 'not a PNG file')
            check(struct.unpack_from('>II', png, 16) == (400, 300),
                  'the picture has the size %r' %
                  (struct.unpack_from('>II', png, 16),))
            tool('mouse-move', {'session': 't1', 'x': 100, 'y': 50})
            _, text = tool('pointer-locate', {'session': 't1'})
            check('x=100 y=50' in text, 'pointer: ' + text)
            tool('session-close', {'session': 't1'})

            # 256 colours: the picture has the second layer of the screen
            _, text = tool('session-open', {
                'name': 't2', 'width': 320, 'height': 200, 'depth': 8,
                'allow_any_client': True})
            check('depth 8' in text, 'session-open: ' + text)
            x = X(int(re.search(r'display :(\d+)', text).group(1)))
            if (24, TRUE_COLOR) in x.visuals.values():
                deep_window(x, (20, 10, 60, 40), 0x3060c0, 0xff8000)
                x.sync()
                content, text = tool('screenshot', {'session': 't2'})
                png = base64.b64decode([c for c in content
                                        if c['type'] == 'image'][0]['data'])
                check(png_rgb(png, 50, 30) == (0x30, 0x60, 0xc0),
                      'window pixel %r' % (png_rgb(png, 50, 30),))
                check(png_rgb(png, 21, 11) == (0xff, 0x80, 0),
                      'border pixel %r' % (png_rgb(png, 21, 11),))
            x.close()
            tool('session-close', {'session': 't2'})
        finally:
            hub.stdin.close()
            try:
                hub.wait(TIMEOUT)
            except subprocess.TimeoutExpired:
                hub.kill()
                hub.wait()


TESTS = [test_depth8, test_depth24, test_overlay, test_video, test_glx,
         test_depths, test_resize, test_many_clients, test_big_endian,
         test_clipboard, test_mcp]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    xsdl = sys.argv[1]
    only = sys.argv[2:]
    failed = skipped = 0
    for test in TESTS:
        name = test.__name__[5:]
        if only and name not in only:
            continue
        start = time.time()
        try:
            test(xsdl)
            print('ok      %-14s %.1f s' % (name, time.time() - start))
        except Skip as reason:
            skipped += 1
            print('skip    %-14s %s' % (name, reason))
        except Exception as error:      # pylint: disable=broad-except
            failed += 1
            print('FAILED  %-14s %s: %s' % (name, type(error).__name__,
                                            error))
        sys.stdout.flush()
    if failed:
        sys.exit(1)
    if skipped == len(TESTS):
        sys.exit(77)


if __name__ == '__main__':
    main()
