#!/usr/bin/env python3
"""
Integration tests: boot the system in QEMU, log in on the console and run
the commands of a cases file, checking what they print.

    run.py [--log FILE] [--monitor SOCK] [--vnc SOCK] [--wav FILE] [--machine NAME]
           [--distfiles DIR] [--tls DIR] [--feature NAME ...] CASES -- QEMU ARGS...

QEMU must have its serial line on stdio (-serial stdio); the console
reads it as it does the keyboard.  With --monitor, QEMU's monitor is put
on that socket so a case can also type on the PS/2 keyboard (sendkey).
With --vnc, QEMU's VNC server is on that socket (-vnc unix:SOCK, in the
QEMU arguments, display= the device), and a case can resize the display.
With --wav, QEMU's sound card plays into that file (-audiodev wav), and
a case can check what it plays.

A cases file is a list of cases:

    == name [tag ...] (N s)  the machines it is for, if not every
                            one, and the features it needs (--feature:
                            gl, the host's 3D); N: seconds a command may
                            take, if not TIMEOUT (all optional)
    $ command               typed on the serial line
    % command               typed on the keyboard
    expected                a regular expression
    ...
    ! command               a QEMU monitor command (mouse_move 10 5, ...)
    @ device x,y=rrggbb ... what QEMU's display device (its id) shows:
                            those pixels of a screendump of it
    @ device > FILE         a screendump of it, kept in FILE (a PPM), to
                            look at when writing a case
    @ cursor WxH hx,hy x,y=rrggbb ...
                            the cursor the VNC server has (--vnc): its
                            size, hotspot and pixels (none: clear)
    @ audio HZ              what the sound card has played these last 0.5 s
                            (--wav): a tone of HZ (within 2%)
    ~ WxH                   the size a VNC client asks the display --vnc
                            shows to be (as a window resized)

The expected lines of a command must each match (re.search) a line of
what it printed, in order.  <Tab> in a command types a Tab, for the
shell's completion: what it printed then starts with what the completion
listed, if anything.  <Esc> types an Escape, and <Enter> ends the line
there: what follows is typed at once, for the program the line starts
(vi file<Enter>ihello<Esc>:wq).  Lines starting with # are comments.  After
the last case the system is powered off, which must go cleanly.  A
case for other machines than --machine's (amd64, arm64), or that needs
a feature not given, is skipped.

The cases have NTP servers on the host, which QEMU's user network shows
the machine at 10.0.2.2: on port 12300 with our time, and on the ports
of NTP_PORTS with our time and an offset.  With --distfiles, the
files of DIR (the ports' distfiles) are served by HTTP, on port
DISTFILES_PORT.  With --tls DIR, the answers of WebTestHandler, for
fetch, are served by HTTP and HTTPS on WEB_PORTS, with DIR's certificate
(which tools/test/mkcerts.sh makes).

Exits 0 if every case passes.
"""
import codecs
import functools
import http.server
import os
import re
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

BOOT_TIMEOUT = 120      # seconds, to the login prompt (QEMU may not have KVM)
TIMEOUT = 30            # seconds, for a command
# The shell's prompt, user@inix:dir# (or $), at the start of a line.
# Messages from servers may follow it on the same line.
PROMPT = re.compile(r'\n[^\n]*@inix:[^\n]*[#$] ')
ANSI = re.compile(r'\x1b\[[0-9;=?]*[A-Za-z]')
NTP_PORTS = {12300: 0.0, 12301: 3600.0, 12302: 0.05}    # port: offset (s)
DISTFILES_PORT = 8800
WEB_PORTS = {8880: False, 8443: True}                    # port: over TLS
NTP_EPOCH = 2208988800  # 1970 less 1900, in seconds


def ntp_time(t):
    """A time (since 1970) as an NTP timestamp."""
    t += NTP_EPOCH
    return (int(t) & 0xffffffff).to_bytes(4, 'big') + \
        int((t % 1) * 2**32).to_bytes(4, 'big')


def ntp_server(port, offset):
    """Answer NTP requests on port, offset seconds from our time."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    # (Another run beside us may serve the port too: either answers.)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    try:
        s.bind(('127.0.0.1', port))
    except OSError as e:
        print('warning: no NTP server on port %d: %s' % (port, e))
        return
    while True:
        req, peer = s.recvfrom(512)
        received = time.time() + offset
        if len(req) < 48 or req[0] & 7 != 3:
            continue
        # Leap 0, version 4, mode 4 (server); stratum 2; a reference of
        # our own; the request's transmit time as the origin.
        reply = bytes([4 << 3 | 4, 2, req[2], 0xec]) + bytes(8) + b'LOCL' + \
            ntp_time(received) + req[40:48] + ntp_time(received) + \
            ntp_time(time.time() + offset)
        s.sendto(reply, peer)


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    """Files, without a line printed for each request."""

    def log_message(self, *args):
        pass


class SharedHTTPServer(http.server.ThreadingHTTPServer):
    # (Another run beside us may serve the port too: either answers.)
    allow_reuse_port = True


def http_server(port, directory):
    """Serve directory's files on port."""
    handler = functools.partial(QuietHandler, directory=directory)
    try:
        server = SharedHTTPServer(('127.0.0.1', port), handler)
    except OSError as e:
        print('warning: no HTTP server on port %d: %s' % (port, e))
        return
    server.serve_forever()


class WebTestHandler(http.server.BaseHTTPRequestHandler):
    """The answers fetch's cases want, by HTTP and HTTPS alike."""

    def log_message(self, *args):
        pass

    def answer(self, status, body, headers=(), length=None):
        self.send_response(status)
        self.send_header('Content-Length', str(len(body) if length is None else length))
        for name, value in headers:
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == '/ca.pem':                  # what to trust, by HTTP
            with open(os.path.join(self.server.tls_dir, 'ca.pem'), 'rb') as f:
                self.answer(200, f.read())
        elif self.path == '/hello':
            self.answer(200, b'hello over TLS\n' if self.server.tls else b'hello\n')
        elif self.path == '/moved':
            self.answer(302, b'', [('Location', '/hello')])
        elif self.path == '/short':                 # cut short
            self.answer(200, b'short\n', length=100)
            self.close_connection = True
        else:
            self.answer(404, b'')


class WebTestServer(SharedHTTPServer):
    def handle_error(self, request, client_address):
        pass                # (a handshake refused, as the cases want)


def web_server(port, tls, tls_dir):
    """Serve WebTestHandler's answers on port, over TLS if tls, with
    tls_dir's certificate for 10.0.2.2."""
    try:
        server = WebTestServer(('127.0.0.1', port), WebTestHandler)
    except OSError as e:
        print('warning: no HTTP%s server on port %d: %s' % ('S' if tls else '', port, e))
        return
    server.tls, server.tls_dir = tls, tls_dir
    if tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(os.path.join(tls_dir, 'server.pem'), os.path.join(tls_dir, 'server.key'))
        # (The handshake in the request's thread, at its first read.)
        server.socket = ctx.wrap_socket(server.socket, server_side=True,
                                        do_handshake_on_connect=False)
    server.serve_forever()


class Console:
    """The system's serial console, and optionally its keyboard."""

    def __init__(self, argv, log, monitor, vnc=None, wav=None):
        self.text = ''
        self.partial = ''       # an escape sequence cut short by a read
        self.lock = threading.Condition()
        self.log = open(log, 'w') if log else None
        self.monitor = monitor
        self.vnc = vnc
        self.wav = wav
        self.qemu = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        # (A character may come in pieces, a byte at a time.)
        utf8 = codecs.getincrementaldecoder('utf-8')('replace')
        while True:
            data = self.qemu.stdout.read1(4096)
            if not data:
                break
            s = utf8.decode(data)
            if self.log:
                self.log.write(s)
                self.log.flush()
            s = self.partial + s
            esc = s.rfind('\x1b')
            if esc >= 0 and not re.match(r'\x1b\[[0-9;=?]*[A-Za-z]', s[esc:]):
                s, self.partial = s[:esc], s[esc:]
            else:
                self.partial = ''
            with self.lock:
                self.text += ANSI.sub('', s).replace('\r', '')
                self.lock.notify_all()
        with self.lock:
            self.lock.notify_all()

    def wait(self, pattern, start=0, timeout=TIMEOUT):
        """Wait for pattern in what was printed from start; the match or None."""
        end = time.monotonic() + timeout
        with self.lock:
            while True:
                m = re.compile(pattern, re.S).search(self.text, start)
                if m or self.qemu.poll() is not None:
                    return m
                left = end - time.monotonic()
                if left <= 0:
                    return None
                self.lock.wait(left)

    def mark(self):
        with self.lock:
            return len(self.text)

    def type_serial(self, s):
        self.qemu.stdin.write(s.encode())
        self.qemu.stdin.flush()

    def type_keyboard(self, s):
        with socket.socket(socket.AF_UNIX) as sock:
            sock.connect(self.monitor)
            for c in s:
                sock.sendall(('sendkey %s\n' % qcode(c)).encode())
                time.sleep(0.03)
            time.sleep(0.2)

    def monitor_command(self, command):
        """Run a monitor command, until its prompt comes back (a screendump of a
        GL display is finished later, and not if the monitor has gone): what
        it said."""
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(TIMEOUT)
            sock.connect(self.monitor)
            data = b''
            try:
                while b'(qemu)' not in data:            # (its banner's)
                    data += sock.recv(4096)
                sock.sendall((command + '\n').encode())
                data = b''
                while b'(qemu)' not in data:
                    more = sock.recv(4096)
                    if not more:
                        break
                    data += more
            except OSError:
                pass
            time.sleep(0.2)     # (what it did may take the guest a moment: the cases' pace)
            text = re.sub(r'\x1b\[[0-9;]*[A-Za-z]', '', data.decode(errors='replace'))
            return text.replace('\r', '').split('\n', 1)[-1].replace('(qemu)', '').strip()

    def vnc_session(self, session):
        """Talk RFB to the VNC server: session(sock, recv, width, height) once
        it is set up, with raw pixels (32 bits, 0x00rrggbb) asked for; its
        result, or what is wrong."""
        if not self.vnc:
            return 'no VNC server (--vnc)'
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(TIMEOUT)
            sock.connect(self.vnc)

            def recv(n):
                data = b''
                while len(data) < n:
                    more = sock.recv(n - len(data))
                    if not more:
                        raise OSError('the VNC server hung up')
                    data += more
                return data
            try:
                recv(12)                            # "RFB 003.008"
                sock.sendall(b'RFB 003.008\n')
                types = recv(recv(1)[0])
                if 1 not in types:
                    return 'the VNC server wants a password'
                sock.sendall(b'\x01')               # no security
                if struct.unpack('>I', recv(4))[0] != 0:
                    return 'the VNC server refused us'
                sock.sendall(b'\x01')               # shared
                w, h = struct.unpack('>HH', recv(20)[:4])       # its size, pixel format
                recv(struct.unpack('>I', recv(4))[0])           # its name
                sock.sendall(struct.pack('>Bxxx BBBB HHH BBB xxx', 0, 32, 24, 0, 1,
                                         255, 255, 255, 16, 8, 0))
                return session(sock, recv, w, h)
            except OSError as e:
                return 'VNC: %s' % e

    def resize(self, spec):
        """Ask for the VNC display to be WxH (RFB's SetDesktopSize): None, or what is wrong."""
        w, h = map(int, spec.split('x'))

        def session(sock, recv, *_):
            # Encodings: raw, and ExtendedDesktopSize, which resizing is.
            sock.sendall(struct.pack('>BxHii', 2, 2, 0, -308))
            sock.sendall(struct.pack('>BxHHBx', 251, w, h, 1) +
                         struct.pack('>IHHHHI', 0, 0, 0, w, h, 0))
            time.sleep(0.5)
        return self.vnc_session(session)

    def vnc_frame(self):
        """What the VNC server shows: (width, height, RGB bytes), or what is wrong."""
        def session(sock, recv, w, h):
            sock.sendall(struct.pack('>BxHi', 2, 1, 0))             # raw only
            sock.sendall(struct.pack('>BBHHHH', 3, 0, 0, 0, w, h))  # all of it
            rgb = bytearray(3 * w * h)
            while recv(1)[0] != 0:                  # (not a FramebufferUpdate)
                pass
            for _ in range(struct.unpack('>xH', recv(3))[0]):
                x, y, rw, rh, enc = struct.unpack('>HHHHi', recv(12))
                if enc != 0:
                    return 'VNC: encoding %d, not raw' % enc
                data = recv(4 * rw * rh)
                for row in range(rh):
                    if y + row >= h:
                        break
                    line = data[4 * rw * row:4 * rw * (row + 1)]
                    n = min(rw, w - x)
                    dst = 3 * ((y + row) * w + x)
                    rgb[dst:dst + 3 * n:3] = line[2:4 * n:4]
                    rgb[dst + 1:dst + 3 * n:3] = line[1:4 * n:4]
                    rgb[dst + 2:dst + 3 * n:3] = line[0:4 * n:4]
            return (w, h, bytes(rgb))
        return self.vnc_session(session)

    def vnc_cursor(self):
        """The VNC server's cursor (RFB's Cursor pseudo-encoding, which it
        sends when asked for, if there is one): (width, height, hot_x,
        hot_y, {(x, y): 'rrggbb' or 'none'}), or what is wrong."""
        def session(sock, recv, *_):
            sock.sendall(struct.pack('>BxHii', 2, 2, 0, -239))     # raw, Cursor
            sock.sendall(struct.pack('>BBHHHH', 3, 1, 0, 0, 1, 1))  # (so something comes)
            while True:
                if recv(1)[0] != 0:
                    return 'VNC: not an update'
                for _ in range(struct.unpack('>xH', recv(3))[0]):
                    x, y, w, h, enc = struct.unpack('>HHHHi', recv(12))
                    if enc == 0:
                        recv(4 * w * h)
                        continue
                    if enc != -239:
                        return 'VNC: encoding %d' % enc
                    data = recv(4 * w * h)
                    stride = (w + 7) // 8
                    mask = recv(stride * h)
                    pixels = {}
                    for py in range(h):
                        for px in range(w):
                            shown = mask[py * stride + px // 8] & (0x80 >> (px % 8))
                            b = data[4 * (py * w + px):4 * (py * w + px) + 3]
                            pixels[px, py] = bytes(b[::-1]).hex() if shown else 'none'
                    return (w, h, x, y, pixels)
                sock.sendall(struct.pack('>BBHHHH', 3, 1, 0, 0, 1, 1))
        return self.vnc_session(session)

    def cursor(self, spec):
        """Check the cursor ("WxH hx,hy x,y=rrggbb ..."): None, or what is wrong."""
        size, hot, *pixels = spec.split()
        cur = self.vnc_cursor()
        if isinstance(cur, str):
            return cur
        w, h, hx, hy, got = cur
        if size != '%dx%d' % (w, h) or hot != '%d,%d' % (hx, hy):
            return 'the cursor is %dx%d, its hotspot %d,%d' % (w, h, hx, hy)
        for p in pixels:
            xy, want = p.split('=')
            x, y = map(int, xy.split(','))
            if got.get((x, y)) != want.lower():
                return "the cursor's pixel %d,%d is %s, not %s" % (x, y, got.get((x, y)), want)
        return None

    def image(self, device):
        """A picture of a display: (width, height, RGB bytes), or what is wrong.
        A screendump; or, of a display QEMU draws with GL (virtio-gpu-gl),
        which it cannot dump, the VNC server's picture, read back from GL."""
        path = '%s.%s.ppm' % (self.monitor, device)
        if os.path.exists(path):
            os.unlink(path)
        said = self.monitor_command('screendump %s %s' % (path, device))
        if 'no surface' in said and self.vnc:
            return self.vnc_frame()
        for _ in range(50):     # (QEMU writes it after answering)
            image = read_ppm(path)
            if image:
                return image
            time.sleep(0.2)
        return 'no screendump of %s%s' % (device, ': ' + said if said else '')

    def screen(self, spec):
        """Check pixels of a display ("device x,y=rrggbb ..."): None, or what is wrong.
        (Tried for a while: a picture read back from GL comes a little later.)"""
        device, *pixels = spec.split()
        if device == 'audio':
            return self.audio(float(pixels[0]))
        if device == 'cursor':
            return self.cursor(' '.join(pixels))
        if len(pixels) == 2 and pixels[0] == '>':
            image = self.image(device)
            if isinstance(image, str):
                return image
            w, h, data = image
            with open(pixels[1], 'wb') as f:
                f.write(b'P6 %d %d 255\n' % (w, h) + data[:3 * w * h])
            return None
        for _ in range(10):
            wrong = self.screen_once(device, pixels)
            if not wrong:
                return None
            time.sleep(0.3)
        return wrong

    def audio(self, hz):
        """Check that the last 0.5 s of --wav is a tone of hz: None, or what is wrong.
        (QEMU writes the samples as the card plays them, 16 or 32 bits, at the
        rate the header says; the header's lengths are written only at the end.)"""
        if not self.wav:
            return 'no sound card (--wav)'
        with open(self.wav, 'rb') as f:
            head = f.read(44)
            bits = struct.unpack('<H', head[34:36])[0] if len(head) == 44 else 0
            if head[:4] != b'RIFF' or bits not in (16, 32):
                return '%s is not 16- or 32-bit WAV' % self.wav
            channels, rate = struct.unpack('<HI', head[22:28])
            frame = bits // 8 * channels
            n = rate // 2
            size = os.fstat(f.fileno()).st_size
            if size - 44 < n * frame:
                return 'the sound card has played %.2f s, not 0.5' % ((size - 44) / frame / rate)
            f.seek(44 + ((size - 44) // frame - n) * frame)
            data = f.read(n * frame)
        # (The left channel's, as 16-bit samples.)
        left = struct.unpack('<%d%s' % (n * channels, 'h' if bits == 16 else 'i'), data)[::channels]
        if bits == 32:
            left = [x >> 16 for x in left]
        power = sum(x * x for x in left) / n
        if power < 100 ** 2:
            return 'the sound card plays silence (RMS %.0f)' % power ** 0.5
        # Its frequency: from the zero crossings, which a pure tone has 2 hz of a second.
        crossings = sum(1 for a, b in zip(left, left[1:]) if (a < 0) != (b < 0))
        got = crossings / 2 / (n / rate)
        if abs(got - hz) > hz * 0.02:
            return 'the sound card plays %.0f Hz, not %.0f' % (got, hz)
        return None

    def screen_once(self, device, pixels):
        image = self.image(device)
        if isinstance(image, str):
            return image
        w, h, data = image
        for p in pixels:
            xy, want = p.split('=')
            x, y = map(int, xy.split(','))
            if x >= w or y >= h:
                return '%d,%d is outside the %dx%d screen' % (x, y, w, h)
            got = data[3 * (y * w + x):3 * (y * w + x) + 3].hex()
            if got != want.lower():
                return 'pixel %d,%d of %s is %s, not %s' % (x, y, device, got, want)
        return None

    def run(self, command, keyboard=False, timeout=TIMEOUT):
        """Type a command line; what it printed, or None if no prompt came back.

        The shell draws the line again as it is typed (and below any
        message printed meanwhile), so what it printed starts after the
        line as it was entered: the command, then a newline.
        """
        start = self.mark()
        if '\t' in command:
            return self.run_completed(command, start)
        if keyboard:
            # (What a key types is the keymap's: the line need not be the command.)
            self.type_keyboard(command + '\n')
            echo = self.wait(r'[^\n]*\n', start)
        else:
            self.type_serial(command + '\r')
            echo = self.wait(re.escape(command.split('\r')[0]) + r'[^\n]*\n', start)
        if not echo:
            return None
        m = self.wait(PROMPT.pattern, echo.end() - 1, timeout)
        # (A line as wide as the terminal wraps as its last character is
        # typed, and the shell draws it again below, prompt and all: that
        # newline was not the one entering it, and "what it printed" is
        # nothing.  Only a long line can; the line drawn again follows.)
        line = command.split('\r')[0]
        while m and not keyboard and len(line) > 60 and m.start() <= echo.end():
            again = self.wait(re.escape(line) + r'[^\n]*\n', m.end(), 1)
            if not again or again.start() != m.end():
                break
            echo = again
            m = self.wait(PROMPT.pattern, echo.end() - 1, timeout)
        if not m:
            return None
        return self.text[echo.end():m.start()].split('\n')

    def run_completed(self, command, start):
        """A line with Tabs: what completion listed (and the line drawn
        again after it), then what the line printed when entered."""
        self.type_serial(command)
        time.sleep(1)               # completed (and listed) by now
        entered = self.mark()
        self.type_serial('\r')
        echo = self.wait(r'\n', entered)
        m = echo and self.wait(PROMPT.pattern, echo.end() - 1)
        if not m:
            return None
        first = self.text.find('\n', start, entered)
        listed = self.text[first + 1:entered] if first >= 0 else ''
        return (listed + '\n' + self.text[echo.end():m.start()]).split('\n')

    def stop(self):
        if self.qemu.poll() is None:
            self.qemu.kill()
        self.qemu.wait()


KEYS = {' ': 'spc', '\n': 'ret', '/': 'slash', '.': 'dot', '-': 'minus', '=': 'equal',
        ';': 'semicolon', "'": 'apostrophe', ',': 'comma', '|': 'shift-backslash',
        '>': 'shift-dot', '<': 'shift-comma', '_': 'shift-minus', '&': 'shift-7',
        '$': 'shift-4', '"': 'shift-apostrophe', '?': 'shift-slash', '*': 'shift-8',
        '!': 'shift-1', ':': 'shift-semicolon', '+': 'shift-equal', '@': 'shift-2'}


def qcode(c):
    if c in KEYS:
        return KEYS[c]
    if c.isupper():
        return 'shift-' + c.lower()
    if c.isalnum():
        return c
    raise ValueError('cannot type %r on the keyboard' % c)


def read_ppm(path):
    """A binary PPM (P6, 8 bits): (width, height, RGB bytes), or None if not all there."""
    try:
        data = open(path, 'rb').read()
    except OSError:
        return None
    m = re.match(rb'P6\s+(\d+)\s+(\d+)\s+255\s', data)
    if not m:
        return None
    w, h = int(m.group(1)), int(m.group(2))
    pixels = data[m.end():]
    return (w, h, pixels) if len(pixels) >= 3 * w * h else None


MACHINES = ('amd64', 'arm64')


def parse(path):
    """The cases: [(name, tags, timeout, [(command, how, [expected])])]."""
    cases = []
    for n, line in enumerate(open(path), 1):
        line = line.rstrip('\n')
        if not line.strip() or line.startswith('#'):
            continue
        if line.startswith('== '):
            # (The tags and the time, in either order: "[gl] (60 s)", "(60 s) [gl]".)
            m = re.match(r'(.*?)\s*(?:\[([\w ]+)\])?\s*(?:\((\d+) s\))?\s*(?:\[([\w ]+)\])?$',
                         line[3:].strip())
            tags = (m.group(2) or m.group(4) or '').split() or None
            timeout = int(m.group(3)) if m.group(3) else TIMEOUT
            cases.append((m.group(1), tags, timeout, []))
        elif not cases:
            sys.exit('%s:%d: expected "== name"' % (path, n))
        elif line[:2] in ('$ ', '% ', '! ', '@ ', '~ '):
            command = line[2:].replace('<Tab>', '\t').replace('<Esc>', '\x1b')
            cases[-1][3].append((command.replace('<Enter>', '\r'), line[0], []))
        elif not cases[-1][3]:
            sys.exit('%s:%d: expected a command' % (path, n))
        else:
            cases[-1][3][-1][2].append(line)
    return cases


def check(out, expected):
    """The first expected line not found (in order), or None."""
    i = 0
    for e in expected:
        while i < len(out) and not re.search(e, out[i]):
            i += 1
        if i == len(out):
            return e
        i += 1
    return None


def main():
    args = sys.argv[1:]
    log = monitor = vnc = wav = machine = distfiles = tls_dir = None
    features = set()
    while args and args[0].startswith('--'):
        opt = args.pop(0)
        if opt == '--log':
            log = args.pop(0)
        elif opt == '--monitor':
            monitor = args.pop(0)
        elif opt == '--vnc':
            vnc = args.pop(0)
        elif opt == '--wav':
            wav = args.pop(0)
        elif opt == '--machine':
            machine = args.pop(0)
        elif opt == '--distfiles':
            distfiles = args.pop(0)
        elif opt == '--tls':
            tls_dir = args.pop(0)
        elif opt == '--feature':
            features.add(args.pop(0))
        else:
            break
    if len(args) < 3 or args[1] != '--':
        sys.exit(__doc__.strip().split('\n\n')[1])
    cases, qemu = parse(args[0]), args[2:]
    if monitor:
        if os.path.exists(monitor):
            os.unlink(monitor)
        qemu += ['-monitor', 'unix:%s,server,nowait' % monitor]

    for port, offset in NTP_PORTS.items():
        threading.Thread(target=ntp_server, args=(port, offset), daemon=True).start()
    if tls_dir:
        for port, tls in WEB_PORTS.items():
            threading.Thread(target=web_server, args=(port, tls, tls_dir), daemon=True).start()
    if distfiles:
        threading.Thread(target=http_server, args=(DISTFILES_PORT, distfiles), daemon=True).start()
    con = Console(qemu, log, monitor, vnc, wav)
    failed = skipped = 0
    try:
        if not con.wait(r'login: ', timeout=BOOT_TIMEOUT):
            print('FAIL boot: no login prompt')
            return 1
        con.type_serial('root\r')
        con.wait(r'Password:')
        con.type_serial('root\r')
        if not con.wait(PROMPT.pattern):
            print('FAIL login: no shell prompt')
            return 1
        # The cases want the address DHCP gives (which the console no
        # longer says, once login runs: errors only).
        con.run('for i in $(seq 100); do ifconfig en0 | grep -q "inet " && break; '
                'sleep 0.2; done', False, 30)

        for name, tags, timeout, commands in cases:
            machines = [t for t in tags or [] if t in MACHINES]
            needs = [t for t in tags or [] if t not in MACHINES]
            if machines and machine and machine not in machines:
                print('skip %s (on %s only)' % (name, ', '.join(machines)))
                skipped += 1
                continue
            if any(t not in features for t in needs):
                print('skip %s (needs %s)' % (name, ', '.join(needs)))
                skipped += 1
                continue
            why = None
            for command, how, expected in commands:
                if how != '$' and not monitor:
                    why = 'no QEMU monitor for the keyboard or mouse'
                    break
                if how == '!':
                    con.monitor_command(command)
                    continue
                if how in '@~':
                    why = con.screen(command) if how == '@' else con.resize(command)
                    if why:
                        break
                    continue
                out = con.run(command, how == '%', timeout)
                if out is None:
                    why = '"%s" did not finish' % command
                    break
                missing = check(out, expected)
                if missing:
                    why = '"%s": no line matches /%s/; it printed:\n%s' % (
                        command, missing, '\n'.join('    | ' + l for l in out))
                    break
            print('ok   %s' % name if not why else 'FAIL %s: %s' % (name, why))
            failed += why is not None

        start = con.mark()
        con.type_serial('poweroff\r')
        # The machine stopping is what counts.  (Its "powering off" may
        # not be whole: the kernel says it while the console may still
        # be writing init's line, and the two interleave.)
        con.wait(r'powering off', start)
        if con.qemu.wait(timeout=TIMEOUT) is None:
            print('FAIL poweroff')
            failed += 1
        else:
            print('ok   poweroff')
        if re.search(r'panic', con.text):
            print('FAIL the kernel panicked')
            failed += 1
    except subprocess.TimeoutExpired:
        print('FAIL poweroff: the machine did not stop')
        failed += 1
    finally:
        con.stop()

    total = len(cases) + 1 - skipped
    print('%d of %d passed%s' % (total - min(failed, total), total,
                                 ', %d skipped' % skipped if skipped else ''))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
