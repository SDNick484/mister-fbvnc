/*
 * fbvnc: a small VNC (RFB 3.8) server for a Linux framebuffer device.
 *
 * Written for the MiSTer FPGA's ARM side, where there is no X server, no GPU and
 * no video encoder: it polls /dev/fb0, sends only the 16x16 tiles that changed
 * (Hextile, or Raw for clients without it), and turns VNC key events into a
 * virtual keyboard through /dev/uinput.
 *
 * When a large part of the screen changes at once it first sends a coarse
 * picture (one colour per 4x4 block) and refines it losslessly once the screen
 * settles, so animations stay responsive on a slow CPU.
 *
 * No authentication: it listens on 127.0.0.1 unless told otherwise. Reach it
 * through an SSH tunnel.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TILE 16
enum { CLEAN = 0, DIRTY = 1, COARSE = 2 };

/* ---- options ---- */
static const char *opt_dev = "/dev/fb0";
static const char *opt_listen = "127.0.0.1";
static int opt_port = 5900;
static int opt_fps = 20;
static int opt_coarse_pct = 30; /* 0 = never send coarse tiles */
static int opt_viewonly = 0;
static int opt_mmap = 0;
static int opt_debug = 0;
static int opt_mousekeys = 0;
static int opt_padkeys = 0;
static int opt_skip = 4;
static int opt_w = 0, opt_h = 0; /* forced geometry: the source is a plain file */

/* ---- source ---- */
static int fbfd = -1;
static int W, H, STRIDE;
static off_t fboff;
static size_t fblen;
static uint8_t *fbmap;
static uint8_t *band; /* TILE rows, for the pread path */

/* ---- state ---- */
static int TW, TH;
static uint32_t *shadow; /* W*H: what the client has, or will get next */
static uint8_t *state;   /* TW*TH */
static uint8_t *rowchg;  /* TW */

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void die(const char *msg)
{
    perror(msg);
    exit(1);
}

/* Reads the device's geometry. Returns 1 when it differs from the current one. */
static int src_geometry(int apply)
{
    int w, h, stride;
    off_t off = 0;
    size_t len;

    if (opt_w) {
        w = opt_w, h = opt_h, stride = w * 4;
        len = (size_t)stride * h;
    } else {
        struct fb_var_screeninfo v;
        struct fb_fix_screeninfo f;
        if (ioctl(fbfd, FBIOGET_VSCREENINFO, &v) < 0 || ioctl(fbfd, FBIOGET_FSCREENINFO, &f) < 0)
            die("framebuffer ioctl");
        if (v.bits_per_pixel != 32) {
            fprintf(stderr, "fbvnc: %u bits per pixel is not supported (32 only)\n", v.bits_per_pixel);
            exit(1);
        }
        w = v.xres, h = v.yres, stride = f.line_length;
        len = f.smem_len;
        off = (off_t)v.yoffset * stride + (off_t)v.xoffset * 4;
        if ((size_t)off + (size_t)stride * h > len)
            off = 0;
    }
    if (!apply)
        return w != W || h != H || stride != STRIDE;
    W = w, H = h, STRIDE = stride, fboff = off, fblen = len;
    return 0;
}

static void src_open(void)
{
    fbfd = open(opt_dev, O_RDONLY);
    if (fbfd < 0)
        die(opt_dev);
    src_geometry(1);
    if (W <= 0 || H <= 0 || W > 8192 || H > 8192) {
        fprintf(stderr, "fbvnc: bad geometry %dx%d\n", W, H);
        exit(1);
    }
    if (opt_mmap) {
        fbmap = mmap(NULL, fblen, PROT_READ, MAP_SHARED, fbfd, 0);
        if (fbmap == MAP_FAILED) {
            perror("fbvnc: mmap failed, reading instead");
            fbmap = NULL;
        }
    }
    TW = (W + TILE - 1) / TILE;
    TH = (H + TILE - 1) / TILE;
    band = malloc((size_t)STRIDE * TILE);
    shadow = calloc((size_t)W * H, 4);
    state = calloc((size_t)TW * TH, 1);
    rowchg = malloc(TW);
    if (!band || !shadow || !state || !rowchg)
        die("malloc");
}

static void src_close(void)
{
    if (fbmap)
        munmap(fbmap, fblen);
    fbmap = NULL;
    close(fbfd);
    free(band), free(shadow), free(state), free(rowchg);
}

/* Compares the framebuffer with the shadow copy, one band of tiles at a time,
 * copies the tiles that differ and marks them DIRTY. Returns -1 when the
 * device's geometry changed. */
static int scan(void)
{
    if (!opt_w) {
        if (src_geometry(0))
            return -1;
        src_geometry(1); /* follow panning */
    }
    static unsigned phase;
    phase++;
    for (int ty = 0; ty < TH; ty++) {
        int y0 = ty * TILE, rows = H - y0 < TILE ? H - y0 : TILE, any = 0;
        const uint8_t *src;
        /* Look at one row in `opt_skip` first; the row moves with every scan, so
         * a change of any height is seen within opt_skip scans. Reading the
         * framebuffer is the expensive part on the MiSTer. */
        int hit = opt_skip <= 1;
        for (int r = phase % opt_skip; r < rows && !hit; r += opt_skip) {
            const uint8_t *a;
            off_t o = (off_t)(y0 + r) * STRIDE;
            if (fbmap)
                a = fbmap + fboff + o;
            else if (pread(fbfd, band, (size_t)W * 4, fboff + o) == (ssize_t)W * 4)
                a = band;
            else
                continue;
            hit = memcmp(a, shadow + (size_t)(y0 + r) * W, (size_t)W * 4) != 0;
        }
        if (!hit)
            continue;
        if (fbmap) {
            src = fbmap + fboff + (size_t)y0 * STRIDE;
        } else {
            ssize_t want = (ssize_t)STRIDE * rows;
            if (pread(fbfd, band, want, fboff + (off_t)y0 * STRIDE) != want)
                continue;
            src = band;
        }
        memset(rowchg, 0, TW);
        for (int r = 0; r < rows; r++) {
            const uint8_t *a = src + (size_t)r * STRIDE;
            const uint8_t *b = (const uint8_t *)(shadow + (size_t)(y0 + r) * W);
            if (!memcmp(a, b, (size_t)W * 4))
                continue;
            for (int tx = 0; tx < TW; tx++) {
                if (rowchg[tx])
                    continue;
                int x0 = tx * TILE, cols = W - x0 < TILE ? W - x0 : TILE;
                if (memcmp(a + x0 * 4, b + x0 * 4, (size_t)cols * 4))
                    rowchg[tx] = 1, any = 1;
            }
        }
        if (!any)
            continue;
        for (int tx = 0; tx < TW; tx++) {
            if (!rowchg[tx])
                continue;
            int x0 = tx * TILE, cols = W - x0 < TILE ? W - x0 : TILE;
            for (int r = 0; r < rows; r++)
                memcpy(shadow + (size_t)(y0 + r) * W + x0, src + (size_t)r * STRIDE + x0 * 4, (size_t)cols * 4);
            state[ty * TW + tx] = DIRTY;
        }
    }
    return 0;
}

/* ---- output buffer ---- */
static uint8_t *out;
static size_t outlen, outcap;

static void out_need(size_t n)
{
    if (outlen + n <= outcap)
        return;
    outcap = (outlen + n) * 2;
    out = realloc(out, outcap);
    if (!out)
        die("realloc");
}
static void put8(unsigned v) { out[outlen++] = v; }
static void put16(unsigned v) { out[outlen++] = v >> 8, out[outlen++] = v; }
static void put32(uint32_t v) { put16(v >> 16), put16(v & 0xffff); }

/* ---- client pixel format ---- */
static struct {
    int bypp, be, native;
    unsigned rmax, gmax, bmax, rsh, gsh, bsh;
} pf;

static void pf_default(void)
{
    pf.bypp = 4, pf.be = 0, pf.native = 1;
    pf.rmax = pf.gmax = pf.bmax = 255;
    pf.rsh = 16, pf.gsh = 8, pf.bsh = 0;
}

/* The caller has reserved the room. */
static inline void put_px(uint32_t p)
{
    if (pf.native) {
        memcpy(out + outlen, &p, 4);
        outlen += 4;
        return;
    }
    uint32_t r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
    uint32_t v = ((r * pf.rmax + 127) / 255) << pf.rsh | ((g * pf.gmax + 127) / 255) << pf.gsh |
                 ((b * pf.bmax + 127) / 255) << pf.bsh;
    switch (pf.bypp) {
    case 1:
        out[outlen++] = v;
        break;
    case 2:
        if (pf.be)
            out[outlen++] = v >> 8, out[outlen++] = v;
        else
            out[outlen++] = v, out[outlen++] = v >> 8;
        break;
    default:
        if (pf.be)
            out[outlen++] = v >> 24, out[outlen++] = v >> 16, out[outlen++] = v >> 8, out[outlen++] = v;
        else
            out[outlen++] = v, out[outlen++] = v >> 8, out[outlen++] = v >> 16, out[outlen++] = v >> 24;
    }
}

/* ---- Hextile ---- */
struct hrun {
    uint8_t x, y, w, h;
    uint32_t c;
};

/* Encodes one tile of up to 16x16 pixels. *bg is the background colour the
 * client currently holds for this rectangle, or -1 when it holds none. */
static void enc_tile(const uint32_t *p, int stride, int tw, int th, int64_t *bg_held)
{
    struct hrun runs[256];
    int n = 0, onefg = 1, raw = 0;
    uint32_t bg = p[0] & 0xffffff, fg = 0;
    int rawsize = tw * th * pf.bypp;

    for (int y = 0; y < th && !raw; y++) {
        const uint32_t *row = p + (size_t)y * stride;
        for (int x = 0; x < tw;) {
            uint32_t c = row[x] & 0xffffff;
            int x0 = x;
            while (x < tw && (row[x] & 0xffffff) == c)
                x++;
            if (c == bg)
                continue;
            int merged = 0;
            for (int i = n - 1; i >= 0 && i >= n - 32; i--) {
                struct hrun *r = &runs[i];
                if (r->x == x0 && r->w == x - x0 && r->c == c && r->y + r->h == y) {
                    r->h++, merged = 1;
                    break;
                }
            }
            if (merged)
                continue;
            if (n == 255 || (n + 1) * 2 > rawsize) {
                raw = 1;
                break;
            }
            if (n == 0)
                fg = c;
            else if (c != fg)
                onefg = 0;
            runs[n++] = (struct hrun){x0, y, x - x0, 1, c};
        }
    }
    if (!raw) {
        int size = pf.bypp + (n ? 1 + (onefg ? pf.bypp + n * 2 : n * (2 + pf.bypp)) : 0);
        if (size >= rawsize)
            raw = 1;
    }
    out_need(2 + 2 * 4 + 256 * 6 + 1024);
    if (raw) {
        put8(1);
        for (int y = 0; y < th; y++)
            for (int x = 0; x < tw; x++)
                put_px(p[(size_t)y * stride + x]);
        *bg_held = -1;
        return;
    }
    int flags = 0;
    if (*bg_held != (int64_t)bg)
        flags |= 2;
    if (n)
        flags |= 8 | (onefg ? 4 : 16);
    put8(flags);
    if (flags & 2)
        put_px(bg);
    *bg_held = bg;
    if (!n)
        return;
    if (onefg)
        put_px(fg);
    put8(n);
    for (int i = 0; i < n; i++) {
        if (!onefg)
            put_px(runs[i].c);
        put8(runs[i].x << 4 | runs[i].y);
        put8((runs[i].w - 1) << 4 | (runs[i].h - 1));
    }
}

/* The same tile with one colour per 4x4 block: a cheap preview. */
static void enc_tile_coarse(const uint32_t *p, int stride, int tw, int th, int64_t *bg_held)
{
    uint32_t tmp[TILE * TILE];
    for (int y = 0; y < th; y++) {
        int sy = (y & ~3) + 2;
        if (sy >= th)
            sy = th - 1;
        for (int x = 0; x < tw; x++) {
            int sx = (x & ~3) + 2;
            if (sx >= tw)
                sx = tw - 1;
            tmp[y * TILE + x] = p[(size_t)sy * stride + sx];
        }
    }
    enc_tile(tmp, TILE, tw, th, bg_held);
}

static int cl_hextile;

/* Builds one FramebufferUpdate in `out`. Returns the number of rectangles. */
static int build_update(void)
{
    int ntiles = TW * TH, nd = 0, nrects = 0;
    for (int i = 0; i < ntiles; i++)
        nd += state[i] == DIRTY;
    int coarse = cl_hextile && opt_coarse_pct && nd * 100 > opt_coarse_pct * ntiles;
    int budget = coarse ? 0 : ntiles / 3 - nd; /* COARSE tiles to refine in this update */

    outlen = 0;
    out_need(4);
    put8(0), put8(0), put16(0);
    for (int ty = 0; ty < TH; ty++) {
        int y0 = ty * TILE, rows = H - y0 < TILE ? H - y0 : TILE;
        for (int tx = 0; tx < TW;) {
            uint8_t *s = &state[ty * TW + tx];
            int mode = *s == DIRTY ? (coarse ? COARSE : CLEAN) : (*s == COARSE && budget > 0) ? CLEAN : -1;
            if (mode < 0) {
                tx++;
                continue;
            }
            /* a run of tiles that get the same treatment */
            int t1 = tx;
            while (t1 < TW && nrects < 65535) {
                uint8_t v = state[ty * TW + t1];
                if (v == DIRTY) {
                    /* mode already decided by `coarse` */
                } else if (v == COARSE && mode == CLEAN && budget > 0) {
                    budget--;
                } else {
                    break;
                }
                state[ty * TW + t1] = mode;
                t1++;
            }
            if (t1 == tx)
                break; /* rectangle limit reached: the rest goes in the next update */
            int x0 = tx * TILE, x1 = t1 * TILE < W ? t1 * TILE : W;
            out_need(12);
            put16(x0), put16(y0), put16(x1 - x0), put16(rows);
            put32(cl_hextile ? 5 : 0);
            if (cl_hextile) {
                int64_t bg = -1;
                for (int t = tx; t < t1; t++) {
                    int cols = W - t * TILE < TILE ? W - t * TILE : TILE;
                    const uint32_t *p = shadow + (size_t)y0 * W + t * TILE;
                    if (mode == COARSE)
                        enc_tile_coarse(p, W, cols, rows, &bg);
                    else
                        enc_tile(p, W, cols, rows, &bg);
                }
            } else {
                out_need((size_t)(x1 - x0) * rows * 4);
                for (int y = y0; y < y0 + rows; y++)
                    for (int x = x0; x < x1; x++)
                        put_px(shadow[(size_t)y * W + x]);
            }
            nrects++;
            tx = t1;
        }
    }
    out[2] = nrects >> 8, out[3] = nrects;
    return nrects;
}

/* ---- virtual keyboard ---- */
static int ui = -1;

static void ui_open(void)
{
    if (opt_viewonly)
        return;
    ui = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (ui < 0) {
        perror("fbvnc: /dev/uinput (view only)");
        return;
    }
    ioctl(ui, UI_SET_EVBIT, EV_KEY);
    for (int k = 1; k < 256; k++)
        ioctl(ui, UI_SET_KEYBIT, k);
    if (opt_padkeys) {
        ioctl(ui, UI_SET_KEYBIT, BTN_START);
        ioctl(ui, UI_SET_KEYBIT, BTN_SELECT);
    }
    struct uinput_setup us;
    memset(&us, 0, sizeof us);
    us.id.bustype = BUS_VIRTUAL;
    us.id.vendor = 0x0fb0;
    us.id.product = 0x0001;
    us.id.version = 1;
    strcpy(us.name, "fbvnc keyboard");
    if (ioctl(ui, UI_DEV_SETUP, &us) < 0 || ioctl(ui, UI_DEV_CREATE) < 0) {
        perror("fbvnc: uinput setup (view only)");
        close(ui);
        ui = -1;
    }
}

static void ui_close(void)
{
    if (ui < 0)
        return;
    ioctl(ui, UI_DEV_DESTROY);
    close(ui);
    ui = -1;
}

static void ui_key(int code, int down)
{
    if (ui < 0 || !code)
        return;
    struct input_event e[2];
    memset(e, 0, sizeof e);
    e[0].type = EV_KEY, e[0].code = code, e[0].value = down;
    e[1].type = EV_SYN, e[1].code = SYN_REPORT;
    ssize_t r = write(ui, e, sizeof e);
    if (opt_debug)
        fprintf(stderr, "fbvnc: key %d %s%s\n", code, down ? "down" : "up", r < 0 ? " (write failed)" : "");
}

/* X11 keysym to Linux key code, US layout. The client sends Shift itself, so
 * 'A' and 'a' are the same key here. */
static int keysym_to_code(uint32_t ks)
{
    static const uint8_t letters[26] = {KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I,
                                        KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R,
                                        KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z};
    static const uint8_t digits[10] = {KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9};
    static const uint8_t keypad[10] = {KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4,
                                       KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9};
    static const struct {
        const char *chars;
        int code;
    } punct[] = {{"-_", KEY_MINUS},     {"=+", KEY_EQUAL},      {"[{", KEY_LEFTBRACE}, {"]}", KEY_RIGHTBRACE},
                 {";:", KEY_SEMICOLON}, {"'\"", KEY_APOSTROPHE}, {"`~", KEY_GRAVE},     {"\\|", KEY_BACKSLASH},
                 {",<", KEY_COMMA},     {".>", KEY_DOT},        {"/?", KEY_SLASH},     {" ", KEY_SPACE},
                 {"!", KEY_1},          {"@", KEY_2},           {"#", KEY_3},          {"$", KEY_4},
                 {"%", KEY_5},          {"^", KEY_6},           {"&", KEY_7},          {"*", KEY_8},
                 {"(", KEY_9},          {")", KEY_0}};

    if (ks >= 'a' && ks <= 'z')
        return letters[ks - 'a'];
    if (ks >= 'A' && ks <= 'Z')
        return letters[ks - 'A'];
    if (ks >= '0' && ks <= '9')
        return digits[ks - '0'];
    if (ks > 0 && ks < 0x7f)
        for (size_t i = 0; i < sizeof punct / sizeof *punct; i++)
            if (strchr(punct[i].chars, (int)ks))
                return punct[i].code;
    if (opt_padkeys && ks == 0xffbe) /* F1 */
        return BTN_START;
    if (opt_padkeys && ks == 0xffbf) /* F2 */
        return BTN_SELECT;
    if (ks >= 0xffbe && ks <= 0xffc7) /* F1..F10 */
        return KEY_F1 + (ks - 0xffbe);
    if (ks >= 0xffb0 && ks <= 0xffb9)
        return keypad[ks - 0xffb0];
    switch (ks) {
    case 0xffc8: return KEY_F11;
    case 0xffc9: return KEY_F12;
    case 0xff08: return KEY_BACKSPACE;
    case 0xff09: return KEY_TAB;
    case 0xff0d: return KEY_ENTER;
    case 0xff8d: return KEY_KPENTER;
    case 0xff1b: return KEY_ESC;
    case 0xff13: return KEY_PAUSE;
    case 0xff14: return KEY_SCROLLLOCK;
    case 0xff50: return KEY_HOME;
    case 0xff51: return KEY_LEFT;
    case 0xff52: return KEY_UP;
    case 0xff53: return KEY_RIGHT;
    case 0xff54: return KEY_DOWN;
    case 0xff55: return KEY_PAGEUP;
    case 0xff56: return KEY_PAGEDOWN;
    case 0xff57: return KEY_END;
    case 0xff61: return KEY_SYSRQ;
    case 0xff63: return KEY_INSERT;
    case 0xff67: return KEY_COMPOSE;
    case 0xff7f: return KEY_NUMLOCK;
    case 0xffaa: return KEY_KPASTERISK;
    case 0xffab: return KEY_KPPLUS;
    case 0xffad: return KEY_KPMINUS;
    case 0xffae: return KEY_KPDOT;
    case 0xffaf: return KEY_KPSLASH;
    case 0xffe1: return KEY_LEFTSHIFT;
    case 0xffe2: return KEY_RIGHTSHIFT;
    case 0xffe3: return KEY_LEFTCTRL;
    case 0xffe4: return KEY_RIGHTCTRL;
    case 0xffe5: return KEY_CAPSLOCK;
    case 0xffe7: case 0xffeb: return KEY_LEFTMETA;
    case 0xffe8: case 0xffec: return KEY_RIGHTMETA;
    case 0xffe9: return KEY_LEFTALT;
    case 0xffea: case 0xfe03: return KEY_RIGHTALT;
    case 0xffff: return KEY_DELETE;
    }
    return 0;
}

/* The GUI has no pointer, so the mouse drives the selection instead: the wheel
 * moves it, the left button confirms and the right button goes back. Where the
 * pointer is does not matter. */
static unsigned ptr_mask;

static void pointer_keys(unsigned mask)
{
    static const struct {
        unsigned bit;
        int code, tap;
    } map[] = {{1, KEY_ENTER, 0}, {4, KEY_ESC, 0},  {8, KEY_UP, 1},
               {16, KEY_DOWN, 1}, {32, KEY_LEFT, 1}, {64, KEY_RIGHT, 1}};
    unsigned changed = mask ^ ptr_mask;
    ptr_mask = mask;
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) {
        if (!(changed & map[i].bit))
            continue;
        int down = (mask & map[i].bit) != 0;
        if (map[i].tap) { /* a wheel step is a press and a release */
            if (down)
                ui_key(map[i].code, 1), ui_key(map[i].code, 0);
        } else {
            ui_key(map[i].code, down);
        }
    }
}

/* ---- socket helpers ---- */
static int readn(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR)
                continue;
            return -1;
        }
        p += r, n -= r;
    }
    return 0;
}

static int writen(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR)
                continue;
            return -1;
        }
        p += r, n -= r;
    }
    return 0;
}

static unsigned rd16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static int handshake(int fd)
{
    char ver[13] = {0};
    uint8_t b[64];
    int minor;

    if (writen(fd, "RFB 003.008\n", 12) || readn(fd, ver, 12))
        return -1;
    if (sscanf(ver, "RFB 003.%3d", &minor) != 1)
        return -1;
    if (minor < 7) {
        memcpy(b, "\0\0\0\1", 4); /* security type: None */
        if (writen(fd, b, 4))
            return -1;
    } else {
        b[0] = 1, b[1] = 1;
        if (writen(fd, b, 2) || readn(fd, b, 1) || b[0] != 1)
            return -1;
        if (minor >= 8 && writen(fd, "\0\0\0\0", 4))
            return -1;
    }
    if (readn(fd, b, 1)) /* ClientInit */
        return -1;

    static const char name[] = "MiSTer framebuffer";
    uint8_t init[24 + sizeof name - 1] = {0};
    init[0] = W >> 8, init[1] = W, init[2] = H >> 8, init[3] = H;
    init[4] = 32, init[5] = 24, init[6] = 0, init[7] = 1;
    init[9] = 255, init[11] = 255, init[13] = 255;
    init[14] = 16, init[15] = 8, init[16] = 0;
    init[23] = sizeof name - 1;
    memcpy(init + 24, name, sizeof name - 1);
    return writen(fd, init, sizeof init);
}

/* Handles one client message. Returns -1 to drop the client. */
static int client_message(int fd, int *pending)
{
    uint8_t t, b[20];
    if (readn(fd, &t, 1))
        return -1;
    switch (t) {
    case 0: /* SetPixelFormat */
        if (readn(fd, b, 19))
            return -1;
        if (!b[6] || (b[3] != 8 && b[3] != 16 && b[3] != 32)) {
            fprintf(stderr, "fbvnc: client pixel format not supported (bpp %d, true colour %d)\n", b[3], b[6]);
            return -1;
        }
        pf.bypp = b[3] / 8, pf.be = b[5];
        pf.rmax = rd16(b + 7), pf.gmax = rd16(b + 9), pf.bmax = rd16(b + 11);
        pf.rsh = b[13] & 31, pf.gsh = b[14] & 31, pf.bsh = b[15] & 31;
        pf.native = pf.bypp == 4 && !pf.be && pf.rmax == 255 && pf.gmax == 255 && pf.bmax == 255 &&
                    pf.rsh == 16 && pf.gsh == 8 && pf.bsh == 0;
        memset(state, DIRTY, (size_t)TW * TH);
        break;
    case 2: { /* SetEncodings */
        if (readn(fd, b, 3))
            return -1;
        int n = rd16(b + 1);
        cl_hextile = 0;
        while (n--) {
            if (readn(fd, b, 4))
                return -1;
            if (rd32(b) == 5)
                cl_hextile = 1;
        }
        break;
    }
    case 3: /* FramebufferUpdateRequest */
        if (readn(fd, b, 9))
            return -1;
        if (!b[0])
            memset(state, DIRTY, (size_t)TW * TH);
        *pending = 1;
        break;
    case 4: /* KeyEvent */
        if (readn(fd, b, 7))
            return -1;
        ui_key(keysym_to_code(rd32(b + 3)), b[0] ? 1 : 0);
        break;
    case 5: /* PointerEvent: buttons and wheel become keys with -M */
        if (readn(fd, b, 5))
            return -1;
        if (opt_mousekeys)
            pointer_keys(b[0]);
        break;
    case 6: { /* ClientCutText: skipped */
        if (readn(fd, b, 7))
            return -1;
        uint32_t len = rd32(b + 3);
        if (len > 1 << 20)
            return -1;
        while (len) {
            uint8_t skip[256];
            size_t k = len < sizeof skip ? len : sizeof skip;
            if (readn(fd, skip, k))
                return -1;
            len -= k;
        }
        break;
    }
    default:
        fprintf(stderr, "fbvnc: unknown client message %d\n", t);
        return -1;
    }
    return 0;
}

static void serve(int fd)
{
    int one = 1, pending = 0;
    struct timeval tv = {10, 0};
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    src_open();
    pf_default();
    cl_hextile = 0;
    if (handshake(fd)) {
        src_close();
        return;
    }
    ui_open();
    ptr_mask = 0;

    double tick = 1.0 / opt_fps, next = now(), stat_t = now(), scan_s = 0;
    long stat_bytes = 0;
    int stat_updates = 0, stat_scans = 0;
    for (;;) {
        double t = now();
        int wait_ms = pending ? (next > t ? (int)((next - t) * 1000) + 1 : 0) : 1000;
        struct pollfd p = {fd, POLLIN, 0};
        int r = poll(&p, 1, wait_ms);
        if (r < 0 && errno != EINTR)
            break;
        if (r > 0) {
            if (p.revents & (POLLERR | POLLHUP | POLLNVAL) && !(p.revents & POLLIN))
                break;
            if (client_message(fd, &pending))
                break;
            continue; /* drain the socket before the next scan */
        }
        t = now();
        if (!pending || t < next)
            continue;
        next = t + tick;
        if (scan() < 0) {
            fprintf(stderr, "fbvnc: framebuffer geometry changed, dropping the client\n");
            break;
        }
        scan_s += now() - t, stat_scans++;
        if (build_update()) {
            if (writen(fd, out, outlen))
                break;
            pending = 0;
            stat_bytes += outlen, stat_updates++;
        }
        if (opt_debug && now() - stat_t >= 1.0) {
            fprintf(stderr, "fbvnc: %d updates, %ld kB, %d scans, %.1f ms per scan\n", stat_updates,
                    stat_bytes / 1024, stat_scans, stat_scans ? scan_s * 1000 / stat_scans : 0.0);
            stat_t = now(), stat_bytes = 0, stat_updates = stat_scans = 0, scan_s = 0;
        }
    }
    ui_close();
    src_close();
}

static void usage(void)
{
    fprintf(stderr,
            "usage: fbvnc [options]\n"
            "  -f PATH    framebuffer device (default /dev/fb0)\n"
            "  -g WxH     PATH is a plain file of 32-bit BGRX pixels with this geometry\n"
            "  -l ADDR    listen address (default 127.0.0.1; there is no authentication)\n"
            "  -p PORT    listen port (default 5900)\n"
            "  -r FPS     scans per second at most (default 20)\n"
            "  -c PCT     send a coarse preview when more than PCT%% of the screen changed\n"
            "             (default 30, 0 = always lossless)\n"
            "  -i N       check one row in N per scan before reading a band (default 4,\n"
            "             1 = every row every time)\n"
            "  -m         mmap the framebuffer instead of reading it\n"
            "  -M         mouse as keys: wheel = Up/Down (tilt = Left/Right), left button =\n"
            "             Enter, right button = Esc\n"
            "  -P         pad keys: F1 = Start, F2 = Select (both together = the pad's\n"
            "             Start+Select chord); F1 and F2 themselves are then not sent\n"
            "  -v         view only: no virtual keyboard\n"
            "  -d         print statistics once a second\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "f:g:l:p:r:c:i:mMPvdh")) != -1) {
        switch (c) {
        case 'f': opt_dev = optarg; break;
        case 'g':
            if (sscanf(optarg, "%dx%d", &opt_w, &opt_h) != 2 || opt_w <= 0 || opt_h <= 0)
                usage();
            break;
        case 'l': opt_listen = optarg; break;
        case 'p': opt_port = atoi(optarg); break;
        case 'r': opt_fps = atoi(optarg); break;
        case 'c': opt_coarse_pct = atoi(optarg); break;
        case 'i': opt_skip = atoi(optarg); break;
        case 'm': opt_mmap = 1; break;
        case 'M': opt_mousekeys = 1; break;
        case 'P': opt_padkeys = 1; break;
        case 'v': opt_viewonly = 1; break;
        case 'd': opt_debug = 1; break;
        default: usage();
        }
    }
    if (opt_fps < 1 || opt_fps > 60 || opt_skip < 1 || opt_skip > TILE || opt_port < 1 || opt_port > 65535)
        usage();
    signal(SIGPIPE, SIG_IGN);

    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(opt_port)};
    if (inet_pton(AF_INET, opt_listen, &sa.sin_addr) != 1)
        usage();
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(ls, 1) < 0)
        die("listen");
    fprintf(stderr, "fbvnc: %s on %s:%d\n", opt_dev, opt_listen, opt_port);

    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            die("accept");
        }
        if (opt_debug)
            fprintf(stderr, "fbvnc: client connected\n");
        serve(fd);
        close(fd);
        if (opt_debug)
            fprintf(stderr, "fbvnc: client gone\n");
    }
}
