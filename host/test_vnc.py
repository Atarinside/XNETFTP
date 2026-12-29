#!/usr/bin/env python3
"""XNETFTP - tests of the VNC server against the fake screen of main_host.

    sudo ./xnetftp_host -i tap0 -v 4 -e /tmp/vnc_events.txt &
    python3 host/test_vnc.py 10.99.0.2 4 /tmp/vnc_events.txt

Every pixel received is compared with the picture host/fb_fake.c draws:
Raw and Hextile, the server's colour map and several true colour formats,
the pointer box after pointer events, keys, and a viewer that replaces
another one.

Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
"""
import socket, struct, sys, time

HOST = sys.argv[1] if len(sys.argv) > 1 else "10.99.0.2"
PLANES = int(sys.argv[2]) if len(sys.argv) > 2 else 4
EVENTS = sys.argv[3] if len(sys.argv) > 3 else None
SIZES = {1: (640, 400), 2: (640, 200), 4: (640, 400), 8: (640, 480), 16: (640, 480)}
W, H = SIZES[PLANES]
fails = 0


def check(ok, what):
    global fails
    print(("ok   " if ok else "FAIL ") + what, flush=True)
    if not ok:
        fails += 1


def palette():
    return [(((i * 37 + 11) & 255), ((i * 91 + 7) & 255), ((i * 53 + 200) & 255)) for i in range(1 << min(PLANES, 8))]


def expected(box=None):
    """the screen as colour values (indexes, or RGB565)"""
    img = []
    for y in range(H):
        row = []
        for x in range(W):
            if box and box[0] <= x < box[0] + 20 and box[1] <= y < box[1] + 20:
                row.append(0xF800 if PLANES == 16 else 1)
            elif y >= H - 48:
                row.append(0x07E0 if PLANES == 16 else 2 % (1 << PLANES))
            elif y >= H - 96 and PLANES <= 8:
                fg, bg = {1: (1, 0), 2: (2, 1), 4: (10, 5), 8: (0xA6, 0x59)}[PLANES]
                row.append(fg if (x * 7 + y * 3) % 5 == 0 else bg)
            elif PLANES == 16:
                row.append(((x * 31 // W) << 11) | ((y * 63 // H) << 5) | (((x + y) // 16) & 31))
            else:
                row.append((x // 8 + y // 8 * 3) % (1 << PLANES))
        img.append(row)
    return img


def rgb_of(v):
    if PLANES == 16:
        r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
        return (r * 255 // 31, g * 255 // 63, b * 255 // 31)
    return palette()[v]


class Viewer:
    def __init__(self, version=b"RFB 003.008\n", hextile=True, fmt=None):
        self.s = socket.create_connection((HOST, 5900), timeout=10)
        self.buf = b""
        v = self.read(12)
        assert v == b"RFB 003.008\n", v
        self.s.sendall(version)
        minor = int(version[8:11])
        if minor >= 7:
            n = self.read(1)[0]
            types = self.read(n)
            assert 1 in types
            self.s.sendall(b"\x01")
            if minor >= 8:
                assert struct.unpack(">I", self.read(4))[0] == 0
        else:
            assert struct.unpack(">I", self.read(4))[0] == 1
        self.s.sendall(b"\x01")                         # shared
        w, h = struct.unpack(">HH", self.read(4))
        pf = self.read(16)
        nl = struct.unpack(">I", self.read(4))[0]
        self.name = self.read(nl)
        self.w, self.h = w, h
        self.set_format(pf if fmt is None else fmt, send=fmt is not None)
        encs = [5, 0, -223] if hextile else [0, -223]
        if hextile and version == b"RFB 003.008\n":    # a viewer that lists many (RealVNC, TigerVNC do)
            encs = [16, 7, 6, 2, 1] + list(range(-260, -224)) + encs
        self.s.sendall(struct.pack(">BBH", 2, 0, len(encs)) + b"".join(struct.pack(">i", e) for e in encs))
        self.map = {}
        self.fb = [[None] * w for _ in range(h)]

    def read(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise EOFError
            self.buf += d
        r, self.buf = self.buf[:n], self.buf[n:]
        return r

    def set_format(self, pf, send):
        self.bpp, self.depth, self.big, self.tc = pf[0], pf[1], pf[2], pf[3]
        self.rmax, self.gmax, self.bmax = struct.unpack(">HHH", pf[4:10])
        self.rsh, self.gsh, self.bsh = pf[10], pf[11], pf[12]
        if send:
            self.s.sendall(b"\x00\x00\x00\x00" + pf)

    def pixel(self, b):
        n = self.bpp // 8
        v = int.from_bytes(b[:n], "big" if self.big else "little")
        if not self.tc:
            return self.map.get(v, ("?", v))
        r = (v >> self.rsh) & self.rmax
        g = (v >> self.gsh) & self.gmax
        bb = (v >> self.bsh) & self.bmax
        return (r, g, bb)

    def want(self, incremental):
        self.s.sendall(struct.pack(">BBHHHH", 3, incremental, 0, 0, self.w, self.h))

    def update(self):
        """read messages until one FramebufferUpdate is done"""
        n = self.bpp // 8
        while True:
            t = self.read(1)[0]
            if t == 1:                                   # colour map
                self.read(1)
                first, count = struct.unpack(">HH", self.read(4))
                for i in range(count):
                    r, g, b = struct.unpack(">HHH", self.read(6))
                    self.map[first + i] = (r >> 8, g >> 8, b >> 8)
                continue
            assert t == 0, t
            self.read(1)
            rects = struct.unpack(">H", self.read(2))[0]
            for _ in range(rects):
                x, y, w, h, e = struct.unpack(">HHHHi", self.read(12))
                self.tiles = getattr(self, "tiles", 0) + ((w + 15) // 16) * ((h + 15) // 16)
                if e == 0:
                    for j in range(h):
                        for i in range(w):
                            self.fb[y + j][x + i] = self.pixel(self.read(n))
                elif e == 5:
                    self.hextile(x, y, w, h, n)
                elif e == -223:
                    self.w, self.h = w, h
                else:
                    raise ValueError("encoding %d" % e)
            return rects

    def hextile(self, x0, y0, w, h, n):
        bg = fg = None
        for ty in range(y0, y0 + h, 16):
            for tx in range(x0, x0 + w, 16):
                tw, th = min(16, x0 + w - tx), min(16, y0 + h - ty)
                se = self.read(1)[0]
                if se & 1:
                    for j in range(th):
                        for i in range(tw):
                            self.fb[ty + j][tx + i] = self.pixel(self.read(n))
                    continue
                if se & 2:
                    bg = self.pixel(self.read(n))
                if se & 4:
                    fg = self.pixel(self.read(n))
                for j in range(th):
                    for i in range(tw):
                        self.fb[ty + j][tx + i] = bg
                if se & 8:
                    for _ in range(self.read(1)[0]):
                        c = self.pixel(self.read(n)) if se & 16 else fg
                        xy, wh = self.read(2)
                        for j in range((wh & 15) + 1):
                            for i in range((wh >> 4) + 1):
                                self.fb[ty + (xy & 15) + j][tx + (xy >> 4) + i] = c

    def matches(self, img):
        bad = 0
        for y in range(H):
            for x in range(W):
                want = self.colour(img[y][x])
                if self.fb[y][x] != want:
                    bad += 1
                    if bad == 1 and not getattr(self, "quiet", False):
                        print("     first difference at", x, y, self.fb[y][x], want)
        return bad == 0

    def colour(self, v):
        r, g, b = rgb_of(v)
        if not self.tc:
            return (r, g, b) if PLANES <= 8 else None
        return ((r * self.rmax + 127) // 255, (g * self.gmax + 127) // 255, (b * self.bmax + 127) // 255)

    def close(self):
        self.s.close()


FORMATS = {
    "32 bits, little-endian": bytes([32, 24, 0, 1]) + struct.pack(">HHH", 255, 255, 255) + bytes([16, 8, 0, 0, 0, 0]),
    "32 bits, big-endian": bytes([32, 24, 1, 1]) + struct.pack(">HHH", 255, 255, 255) + bytes([0, 8, 16, 0, 0, 0]),
    "16 bits RGB565": bytes([16, 16, 0, 1]) + struct.pack(">HHH", 31, 63, 31) + bytes([11, 5, 0, 0, 0, 0]),
    "8 bits BGR233": bytes([8, 8, 0, 1]) + struct.pack(">HHH", 7, 7, 3) + bytes([0, 3, 6, 0, 0, 0]),
}


def full(v, what, box=None):
    t = time.time()
    v.want(0)
    v.update()
    dt = time.time() - t
    check(v.matches(expected(box)), "%s: whole screen (%.2f s)" % (what, dt))


def until(v, img, seconds=45):
    """incremental updates until the picture is img; tiles received"""
    deadline, tiles = time.time() + seconds, 0
    v.quiet = True
    while not v.matches(img) and time.time() < deadline:
        v.want(1)
        v.tiles = 0
        v.update()
        tiles += v.tiles
    v.quiet = False
    return v.matches(img), tiles


def main():
    img = expected()
    # native format (colour map, or RGB565), Hextile and Raw, 3.8 / 3.7 / 3.3
    for version in (b"RFB 003.008\n", b"RFB 003.007\n", b"RFB 003.003\n"):
        for hx in (True, False):
            v = Viewer(version, hextile=hx)
            check((v.w, v.h) == (W, H), "%s size %dx%d" % (version.strip().decode(), v.w, v.h))
            full(v, "%s %s, native format" % (version.strip().decode(), "Hextile" if hx else "Raw"))
            v.close()
    for name, pf in FORMATS.items():
        v = Viewer(fmt=pf)
        full(v, "Hextile, " + name)
        v.close()
    # pointer: the box moves, only changed tiles come back
    v = Viewer()
    v.want(0); v.update()
    v.s.sendall(struct.pack(">BBHH", 5, 1, 100, 100))
    ok, rects = until(v, expected((100, 100)))
    check(ok, "pointer box drawn at 100,100 after incremental updates")
    v.s.sendall(struct.pack(">BBHH", 5, 0, 300, 50))
    ok, rects = until(v, expected((300, 50)))
    check(ok and rects <= 24, "box moved to 300,50 with %d changed tile(s)" % rects)
    # keys, cut text, then a second viewer replaces the first one
    v.s.sendall(struct.pack(">BBHI", 4, 1, 0, 0x61) + struct.pack(">BBHI", 4, 0, 0, 0x61))
    v.s.sendall(struct.pack(">BBBBI", 6, 0, 0, 0, 5) + b"hello")
    v.s.sendall(struct.pack(">BBHH", 5, 0, 300, 50))
    time.sleep(0.5)
    w = Viewer()
    full(w, "second viewer while the first is connected", (300, 50))
    try:
        v.s.settimeout(3)
        dead = v.s.recv(100) == b""
    except (ConnectionResetError, socket.timeout, OSError):
        dead = True
    check(dead, "the first viewer was disconnected")
    w.close()
    # double clicks: a slow one from the PC is completed for the Atari
    if EVENTS:
        def clicks(pairs):
            mark0 = len(open(EVENTS).read().split("\n")) - 1
            d = Viewer(); d.want(0); d.update()
            for (x, y, wait) in pairs:
                d.s.sendall(struct.pack(">BBHH", 5, 1, x, y) + struct.pack(">BBHH", 5, 0, x, y))
                time.sleep(wait)
            time.sleep(0.6); d.close(); time.sleep(0.3)
            ms = []
            for l in open(EVENTS).read().split("\n")[mark0:]:
                if l.startswith("pointer"):
                    m = int(l.split()[3]) & 1
                    if not ms or ms[-1] != m: ms.append(m)
            return ms.count(1)
        check(clicks([(200, 50, 0.32), (200, 50, 0)]) == 3, "slow double click (0.32 s) completed: 3 presses")
        check(clicks([(200, 50, 0.05), (200, 50, 0)]) == 2, "quick double click left as it is: 2 presses")
        check(clicks([(200, 50, 0.8), (200, 50, 0)]) == 2, "two clicks 0.8 s apart left as they are")
        check(clicks([(200, 50, 0.32), (220, 50, 0)]) == 2, "two clicks 20 pixels apart left as they are")
        check(clicks([(200, 50, 0.32), (200, 50, 0.32), (200, 50, 0)]) == 4, "three slow clicks: only one is completed")

    # paste: text copied on the PC, typed on Shift+Insert, then Ctrl+Alt+V
    def key(ks, down):
        return struct.pack(">BBHI", 4, down, 0, ks)
    mark = len(open(EVENTS).read().split("\n")) - 1 if EVENTS else 0
    p = Viewer()
    p.want(0); p.update()
    text = "Ab\r\nc\t\xe9".encode("latin-1")
    p.s.sendall(struct.pack(">BBBBI", 6, 0, 0, 0, len(text)) + text)
    p.s.sendall(key(0xffe1, 1) + key(0xff63, 1) + key(0xff63, 1) + key(0xff63, 0) + key(0xffe1, 0))
    time.sleep(1.5)
    p.s.sendall(key(0xffe3, 1) + key(0xffe9, 1) + key(0x76, 1) + key(0x76, 0) + key(0xffe9, 0) + key(0xffe3, 0))
    time.sleep(1.5)
    # a long text is stopped by any key; extended cut text is ignored
    p.s.sendall(struct.pack(">BBBBI", 6, 0, 0, 0, 200) + b"x" * 200)
    p.s.sendall(key(0xffe1, 1) + key(0xff63, 1) + key(0xff63, 0) + key(0xffe1, 0))
    time.sleep(0.15)
    p.s.sendall(key(0xff1b, 1) + key(0xff1b, 0))
    p.s.sendall(struct.pack(">BBBBi", 6, 0, 0, 0, -8) + b"\0\0\0\x01ABCD")
    time.sleep(1.0)
    # Ctrl+Alt+Del: a restart request, the key itself not typed
    p.s.sendall(key(0xffe3, 1) + key(0xffe9, 1) + key(0xffff, 1) + key(0xffff, 0) + key(0xffe9, 0) + key(0xffe3, 0))
    time.sleep(0.8)
    p.s.sendall(struct.pack(">BBHH", 5, 0, 120, 120))
    ok, rects = until(p, expected((120, 120)))
    check(ok, "the protocol goes on after paste and extended cut text")
    p.close()
    if EVENTS:
        time.sleep(0.3)
        pe = [l for l in open(EVENTS).read().split("\n")[mark:] if l.startswith("key") and l.endswith(" 1")]
        typed = [l.split()[1] for l in pe if l.split()[1] not in ("ffe1", "ffe3", "ffe9")]
        one = ["41", "62", "ff0d", "63", "ff09", "e9"]
        check(typed[:12] == one + one, "pasted text typed twice: %s" % " ".join(typed[:12]))
        check("ff63" not in typed and "76" not in typed, "the paste shortcuts are not typed")
        xs = typed[12:].count("78")
        check(1 <= xs < 50, "Esc stops a long paste (%d of 200 typed)" % xs)
        check("ff1b" not in typed[12:], "the key that stops a paste is not typed")
        allev = open(EVENTS).read().split("\n")[mark:]
        check(allev.count("reboot") == 1, "Ctrl+Alt+Del asks once for a restart")
        check("ffff" not in typed, "Delete is not typed with Ctrl+Alt")
    # a quick Ctrl+N: Control is let go after the N, never before
    if EVENTS:
        m1 = len(open(EVENTS).read().split("\n")) - 1
        q = Viewer(); q.want(0); q.update()
        q.s.sendall(key(0xffe3, 1) + key(0x6e, 1) + key(0x6e, 0) + key(0xffe3, 0))
        time.sleep(0.6); q.close(); time.sleep(0.3)
        ev = [l for l in open(EVENTS).read().split("\n")[m1:] if l.startswith("key")]
        check("key ffe3 0" in ev and "key 6e 1" in ev and ev.index("key ffe3 0") > ev.index("key 6e 1"),
              "quick Ctrl+N: Control released after the key")
    if EVENTS:
        time.sleep(0.3)
        ev = open(EVENTS).read().split("\n")
        check("key 61 1" in ev and "key 61 0" in ev, "key 'a' down and up reached the Atari side")
        check("pointer 100 100 1" in ev, "pointer event with the left button reached the Atari side")
        check(ev.count("release") >= 1, "keys and buttons released when a viewer goes")
    print("%d FAILED" % fails if fails else "all good")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
