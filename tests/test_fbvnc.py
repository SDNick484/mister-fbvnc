"""Runs the host build against a plain file that stands in for the framebuffer."""
import os
import random
import select
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(__file__))
import rfb  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
W, H = 330, 210  # not a multiple of 16: the last tiles are partial
PORT = 5987


def picture(seed):
    """Flat areas, a gradient, two-colour 'text' and noise, like a GUI screen."""
    rnd = random.Random(seed)
    fb = bytearray(W * H * 4)

    def put(x, y, c):
        fb[(y * W + x) * 4:(y * W + x) * 4 + 4] = c

    for y in range(H):
        for x in range(W):
            if y < 50:
                c = bytes((40, 20, 10, 255))
            elif y < 100:
                c = bytes((x * 255 // W, y, 128, 255))
            elif y < 150:
                c = bytes((255, 255, 255, 255)) if rnd.random() < 0.3 else bytes((0, 0, 0, 255))
            else:
                c = bytes((rnd.randrange(256), rnd.randrange(256), rnd.randrange(256), 255))
            put(x, y, c)
    return fb


def settle(c, want, seconds=5):
    """Asks for updates until the client's picture equals `want`."""
    end = time.time() + seconds
    c.request(True)
    while time.time() < end:
        if select.select([c.s], [], [], 0.3)[0]:
            c.update()
            if rfb.rgb(c.fb) == rfb.rgb(want):
                return True
            c.request(True)
    return False


def run(args, encodings, label):
    with tempfile.NamedTemporaryFile(suffix=".fb") as f:
        pic = picture(1)
        f.write(pic)
        f.flush()
        srv = subprocess.Popen([os.path.join(ROOT, "build/fbvnc"), "-f", f.name, "-g", f"{W}x{H}",
                                "-p", str(PORT), "-v", "-r", "60", *args])
        try:
            for _ in range(50):
                try:
                    c = rfb.Client("127.0.0.1", PORT, encodings)
                    break
                except OSError:
                    time.sleep(0.05)
            assert (c.w, c.h) == (W, H)

            c.request(False)
            assert c.update() > 0
            first = c.bytes_in
            assert settle(c, pic) or rfb.rgb(c.fb) == rfb.rgb(pic), f"{label}: first picture differs"

            # a small change: only that part is sent again
            for y in range(20, 30):
                o = (y * W + 100) * 4
                pic[o:o + 40] = bytes((0, 0, 255, 255)) * 10
            f.seek(0), f.write(pic), f.flush()
            before = c.bytes_in
            assert settle(c, pic), f"{label}: small change did not arrive"
            small = c.bytes_in - before
            assert small < first // 10, f"{label}: small change cost {small} of {first} bytes"

            # everything changes at once
            pic = picture(2)
            f.seek(0), f.write(pic), f.flush()
            assert settle(c, pic), f"{label}: full change did not arrive"

            # a key event must not disturb a view-only server
            c.press(0xFF54)
            c.close()

            # the server takes a second client
            c = rfb.Client("127.0.0.1", PORT, encodings)
            c.request(False)
            c.update()
            assert settle(c, pic) or rfb.rgb(c.fb) == rfb.rgb(pic), f"{label}: second client"
            c.close()
            print(f"ok   {label}: first update {first} bytes, small change {small} bytes")
        finally:
            srv.terminate()
            srv.wait()


if __name__ == "__main__":
    run([], (5, 0), "hextile, coarse preview")
    run(["-c", "0"], (5, 0), "hextile, lossless only")
    run([], (0,), "raw only")
    run(["-m"], (5, 0), "hextile, mmap")
