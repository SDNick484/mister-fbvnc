"""A minimal RFB client for the tests: Raw and Hextile, 32-bit pixels only."""
import socket
import struct


class Client:
    def __init__(self, host, port, encodings=(5, 0), timeout=10):
        self.s = socket.create_connection((host, port), timeout=timeout)
        assert self._read(12).startswith(b"RFB 003.008")
        self.s.sendall(b"RFB 003.008\n")
        n = self._read(1)[0]
        assert 1 in self._read(n)
        self.s.sendall(b"\x01")
        assert self._read(4) == b"\0\0\0\0"
        self.s.sendall(b"\x01")
        self.w, self.h = struct.unpack(">HH", self._read(4))
        self.pixfmt = self._read(16)
        (namelen,) = struct.unpack(">I", self._read(4))
        self.name = self._read(namelen).decode()
        self.fb = bytearray(self.w * self.h * 4)
        self.s.sendall(struct.pack(">BxH", 2, len(encodings)) + b"".join(struct.pack(">i", e) for e in encodings))
        self.bytes_in = 0

    def _read(self, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = self.s.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("server closed the connection")
            buf += chunk
        self.bytes_in = getattr(self, "bytes_in", 0) + n
        return bytes(buf)

    def request(self, incremental=True):
        self.s.sendall(struct.pack(">BBHHHH", 3, int(incremental), 0, 0, self.w, self.h))

    def key(self, keysym, down):
        self.s.sendall(struct.pack(">BBxxI", 4, int(down), keysym))

    def pointer(self, mask, x=0, y=0):
        self.s.sendall(struct.pack(">BBHH", 5, mask, x, y))

    def press(self, keysym):
        self.key(keysym, True)
        self.key(keysym, False)

    def _fill(self, x, y, w, h, px):
        row = px * w
        for yy in range(y, y + h):
            o = (yy * self.w + x) * 4
            self.fb[o:o + w * 4] = row

    def update(self):
        """Reads one FramebufferUpdate. Returns the number of rectangles."""
        t = self._read(1)[0]
        assert t == 0, t
        (nrects,) = struct.unpack(">xH", self._read(3))
        for _ in range(nrects):
            x, y, w, h, enc = struct.unpack(">HHHHi", self._read(12))
            assert x + w <= self.w and y + h <= self.h, (x, y, w, h)
            if enc == 0:
                data = self._read(w * h * 4)
                for r in range(h):
                    o = ((y + r) * self.w + x) * 4
                    self.fb[o:o + w * 4] = data[r * w * 4:(r + 1) * w * 4]
            elif enc == 5:
                self._hextile(x, y, w, h)
            else:
                raise AssertionError(f"encoding {enc}")
        return nrects

    def _hextile(self, x, y, w, h):
        bg = fg = None
        for ty in range(y, y + h, 16):
            th = min(16, y + h - ty)
            for tx in range(x, x + w, 16):
                tw = min(16, x + w - tx)
                flags = self._read(1)[0]
                if flags & 1:
                    data = self._read(tw * th * 4)
                    for r in range(th):
                        o = ((ty + r) * self.w + tx) * 4
                        self.fb[o:o + tw * 4] = data[r * tw * 4:(r + 1) * tw * 4]
                    continue
                if flags & 2:
                    bg = self._read(4)
                if flags & 4:
                    fg = self._read(4)
                assert bg is not None
                self._fill(tx, ty, tw, th, bg)
                if flags & 8:
                    n = self._read(1)[0]
                    for _ in range(n):
                        c = self._read(4) if flags & 16 else fg
                        xy, wh = self._read(2)
                        sx, sy, sw, sh = xy >> 4, xy & 15, (wh >> 4) + 1, (wh & 15) + 1
                        assert sx + sw <= tw and sy + sh <= th
                        self._fill(tx + sx, ty + sy, sw, sh, c)

    def close(self):
        self.s.close()


def rgb(fb):
    """Drops the unused fourth byte of every pixel, for comparisons."""
    b = bytearray(fb)
    b[3::4] = bytes(len(b) // 4)
    return bytes(b)
