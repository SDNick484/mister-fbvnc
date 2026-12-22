"""Checks a running fbvnc by hand: saves what it shows as a PNG and reports timings.

    python3 tests/live.py PORT out.png [--raw FILE] [--keys down,up,...] [--watch SECONDS]

--raw FILE compares the result with a raw dump of the framebuffer (cat /dev/fb0).
"""
import argparse
import os
import select
import struct
import sys
import time
import zlib

sys.path.insert(0, os.path.dirname(__file__))
import rfb  # noqa: E402

KEYS = {"down": 0xFF54, "up": 0xFF52, "left": 0xFF51, "right": 0xFF53, "enter": 0xFF0D, "esc": 0xFF1B,
        "f12": 0xFFC9}


def png(path, w, h, bgrx):
    rows = bytearray()
    for y in range(h):
        row = bgrx[y * w * 4:(y + 1) * w * 4]
        rgb = bytearray(w * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = row[2::4], row[1::4], row[0::4]
        rows += b"\0" + rgb

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(bytes(rows), 1)) + chunk(b"IEND", b""))


def drain(c, quiet=0.6, limit=15):
    """Requests updates until none arrives for `quiet` seconds. Returns (updates, bytes, seconds)."""
    t0, n, b0, last = time.time(), 0, c.bytes_in, time.time()
    c.request(True)
    while time.time() - t0 < limit:
        if select.select([c.s], [], [], quiet)[0]:
            c.update()
            n += 1
            last = time.time()
            c.request(True)
        else:
            break
    return n, c.bytes_in - b0, last - t0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port", type=int)
    ap.add_argument("png")
    ap.add_argument("--raw")
    ap.add_argument("--keys", default="")
    ap.add_argument("--watch", type=float, default=0)
    a = ap.parse_args()

    c = rfb.Client("127.0.0.1", a.port, timeout=20)
    print(f"{c.name}: {c.w}x{c.h}")
    t0 = time.time()
    c.request(False)
    c.update()
    print(f"first update: {time.time() - t0:.2f} s, {c.bytes_in // 1024} kB")
    n, b, s = drain(c)
    print(f"settled after {n} more updates, {b // 1024} kB, {s:.2f} s")
    if a.raw:
        raw = open(a.raw, "rb").read()[:c.w * c.h * 4]
        diff = sum(1 for i in range(0, len(raw), 4) if raw[i:i + 3] != c.fb[i:i + 3])
        print(f"pixels that differ from {a.raw}: {diff}")
    for k in filter(None, a.keys.split(",")):
        before = bytes(c.fb)
        c.press(KEYS[k])
        n, b, s = drain(c, quiet=1.0)
        changed = sum(1 for i in range(0, len(before), 4) if before[i:i + 3] != c.fb[i:i + 3])
        print(f"key {k}: {n} updates, {b // 1024} kB, {s:.2f} s, {changed} pixels changed")
    if a.watch:
        t0, n, b0 = time.time(), 0, c.bytes_in
        c.request(True)
        while time.time() - t0 < a.watch:
            if select.select([c.s], [], [], 0.5)[0]:
                c.update()
                n += 1
                c.request(True)
        print(f"watched {a.watch:.0f} s: {n} updates ({n / a.watch:.1f}/s), {(c.bytes_in - b0) // 1024} kB")
    png(a.png, c.w, c.h, c.fb)
    c.close()


if __name__ == "__main__":
    main()
