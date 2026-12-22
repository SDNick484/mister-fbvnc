# mister-fbvnc

A small VNC server for the MiSTer FPGA's Linux framebuffer: see the menu or a
framebuffer GUI from another machine and drive it with your keyboard.

The MiSTer's ARM side has no X server, no GPU and no video encoder, so the usual
remote desktop tools do not fit. `fbvnc` is one static binary with no
dependencies that

- polls `/dev/fb0` and sends only the 16x16 tiles that changed (Hextile, or Raw),
- sends a coarse preview first when much of the screen changes at once, and the
  exact picture as soon as the screen settles,
- turns VNC key events into a virtual keyboard through `/dev/uinput`, which
  MiSTer picks up like a USB keyboard.

## Limits

- It shows the Linux framebuffer only. A running core's video is produced in the
  FPGA and never passes through `/dev/fb0`. Keys still reach the core.
- 32-bit framebuffers only. When the framebuffer's size changes, the client is
  dropped and has to reconnect.
- Keyboard only (US layout). There is no pointer; `-M` maps the mouse wheel and
  buttons to keys instead.
- One client at a time.
- No authentication and no encryption. It listens on 127.0.0.1 by default, to be
  used through an SSH tunnel. Anyone who can reach the port can type on the
  MiSTer, so think before you use `-l 0.0.0.0`.

## Build

    make arm      # static ARM binary in build/fbvnc.arm (needs Docker and an image with the Arm GNU toolchain)
    make test     # host build, tested against a file that stands in for the framebuffer

`make arm` runs `make build/fbvnc.arm` in the image named by `ARM_IMAGE`; the
toolchain prefix is `CROSS`. With a cross compiler on your PATH you can run
`make build/fbvnc.arm CROSS=...` directly.

## Use

    ./mister-view root@mister.example.com

copies the binary to the MiSTer's `/tmp`, starts it for this session, opens an
SSH tunnel and starts a VNC viewer (TigerVNC's `vncviewer` if it is installed).
Nothing is written to the SD card. Options after the host go to `fbvnc`:

    -v         view only: no virtual keyboard
    -M         mouse as keys: wheel = Up/Down (tilt = Left/Right), left button = Enter,
               right button = Esc; where the pointer is does not matter
    -P         pad keys: F1 = a controller's Start, F2 = Select, for GUIs that
               have no keyboard key for them; F1 and F2 themselves are then not sent
    -r FPS     scans per second at most (default 20)
    -c PCT     coarse preview when more than PCT% of the screen changed (default 30, 0 = never)
    -i N       check one row in N per scan before reading a band (default 4)
    -d         print statistics once a second

By hand:

    ssh -L 5931:127.0.0.1:5900 root@mister.example.com /tmp/fbvnc
    vncviewer localhost::5931

`tests/live.py PORT out.png` saves what the server shows as a PNG and can press
keys, which is handy in scripts.

## License

MIT, see [LICENSE](LICENSE).
