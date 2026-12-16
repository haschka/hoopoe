/* sixel.c - sixel image encoding and terminal probing */
#include "config.h"
#include "sixel.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#ifdef HAVE_MAGICKWAND
# ifdef HAVE_MAGICKWAND7
#  include <MagickWand/MagickWand.h>
# else
#  include <wand/MagickWand.h>
# endif
#endif

int sixel_cell_size(int *cw, int *ch)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_xpixel && ws.ws_ypixel &&
        ws.ws_col && ws.ws_row) {
        *cw = ws.ws_xpixel / ws.ws_col;
        *ch = ws.ws_ypixel / ws.ws_row;
        return *cw > 0 && *ch > 0;
    }
    return 0;
}

/* read terminal responses until all expected terminators arrived */
static size_t read_reply(int fd, char *buf, size_t cap, int timeout_ms)
{
    size_t n = 0;
    int got_da = 0;
    while (n + 1 < cap && !got_da) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int r = poll(&p, 1, timeout_ms);
        if (r <= 0) break;
        ssize_t k = read(fd, buf + n, cap - 1 - n);
        if (k <= 0) break;
        n += (size_t)k;
        buf[n] = 0;
        /* DA1 is answered last since we send it last */
        const char *da = strstr(buf, "\033[?");
        if (da && strchr(da, 'c')) got_da = 1;
    }
    buf[n] = 0;
    return n;
}

void sixel_probe(int *supported, int *cell_w, int *cell_h)
{
    *supported = 0;
    *cell_w = *cell_h = 0;
    sixel_cell_size(cell_w, cell_h);

    int fd = open("/dev/tty", O_RDWR | O_NOCTTY);
    if (fd < 0) return;
    struct termios old, raw;
    if (tcgetattr(fd, &old) < 0) {
        close(fd);
        return;
    }
    raw = old;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSANOW, &raw);
    /* XTWINOPS 16: cell size in pixels, then DA1 */
    const char *q = "\033[16t\033[c";
    if (write(fd, q, strlen(q)) < 0) {
        tcsetattr(fd, TCSANOW, &old);
        close(fd);
        return;
    }
    char buf[256];
    read_reply(fd, buf, sizeof(buf), 400);
    tcsetattr(fd, TCSANOW, &old);
    close(fd);

    const char *cs = strstr(buf, "\033[6;");
    if (cs) {
        int h, w;
        if (sscanf(cs, "\033[6;%d;%dt", &h, &w) == 2 && w > 0 && h > 0) {
            *cell_w = w;
            *cell_h = h;
        }
    }
    const char *da = strstr(buf, "\033[?");
    if (da) {
        da += 3;
        /* attributes separated by ';', terminated by 'c' */
        while (*da && *da != 'c') {
            char *end;
            long v = strtol(da, &end, 10);
            if (end == da) break;
            if (v == 4) *supported = 1;
            da = end;
            if (*da == ';') da++;
        }
    }
    /* some terminals support sixel without advertising it */
    const char *term = getenv("TERM_PROGRAM");
    if (term && (str_ieq(term, "WezTerm") || str_ieq(term, "iTerm.app"))) *supported = 1;
    if (*cell_w <= 0 || *cell_h <= 0) {
        *cell_w = 10;
        *cell_h = 20;
    }
}

/* ======================================================================
 * Decoding untrusted images
 *
 * Images come from mail, so the decoder is attack surface. Defences:
 *  - only PNG, JPEG, GIF and WebP are accepted, recognised by their
 *    signature, and the decoder for exactly that format is used, so
 *    ImageMagick never reaches its script, vector or PostScript coders
 *    and their external delegates;
 *  - resource limits against decompression bombs;
 *  - decoding runs in a child process without network (new network
 *    namespace and/or Landlock), without permission to write files
 *    (Landlock), with memory and CPU limits; a crash or an exploit stays
 *    in that process;
 *  - the sixel stream it returns is checked to contain nothing but
 *    sixel data before it may reach the terminal.
 * ==================================================================== */

static const char *image_format(const unsigned char *d, size_t n)
{
    if (n >= 8 && !memcmp(d, "\x89PNG\r\n\x1a\n", 8)) return "PNG";
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return "JPEG";
    if (n >= 6 && (!memcmp(d, "GIF87a", 6) || !memcmp(d, "GIF89a", 6))) return "GIF";
    if (n >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) return "WEBP";
    return NULL;
}

/* only "ESC P ... q <sixel data> ESC \" with printable data */
static int sixel_valid(const char *s, size_t n)
{
    if (n < 5 || s[0] != '\033' || s[1] != 'P') return 0;
    if (s[n - 2] != '\033' || s[n - 1] != '\\') return 0;
    int in_data = 0;
    for (size_t i = 2; i < n - 2; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!in_data) {
            if (c == 'q') in_data = 1;
            else if (!(isdigit(c) || c == ';')) return 0;
            continue;
        }
        if (c == '\r' || c == '\n') continue;
        if (c < 0x20 || c > 0x7E) return 0;
    }
    return in_data;
}

#ifdef HAVE_MAGICKWAND
static char *encode_inproc(const unsigned char *data, size_t len, const char *fmt, int max_w,
                           int max_h, size_t *outlen, int *w, int *h)
{
    MagickWandGenesis();
    MagickSetResourceLimit(WidthResource, 16384);
    MagickSetResourceLimit(HeightResource, 16384);
    MagickSetResourceLimit(AreaResource, 128UL * 1024 * 1024);
    MagickSetResourceLimit(MemoryResource, 256UL * 1024 * 1024);
    MagickSetResourceLimit(MapResource, 512UL * 1024 * 1024);
    MagickSetResourceLimit(DiskResource, 0);
    MagickSetResourceLimit(TimeResource, 10);
    MagickWand *mw = NewMagickWand();
    /* decode with exactly this coder, never by guessing */
    MagickSetFormat(mw, fmt);
    if (MagickReadImageBlob(mw, data, len) == MagickFalse) {
        DestroyMagickWand(mw);
        return NULL;
    }
    /* animated images: first frame only */
    MagickResetIterator(mw);
    MagickNextImage(mw);
    MagickWand *one = MagickGetImage(mw);
    DestroyMagickWand(mw);
    if (!one) return NULL;
    mw = one;
    size_t iw = MagickGetImageWidth(mw), ih = MagickGetImageHeight(mw);
    if (!iw || !ih) {
        DestroyMagickWand(mw);
        return NULL;
    }
    double sc = 1.0;
    if ((double)iw * sc > max_w) sc = (double)max_w / (double)iw;
    if ((double)ih * sc > max_h) sc = (double)max_h / (double)ih;
    size_t nw = (size_t)((double)iw * sc), nh = (size_t)((double)ih * sc);
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    if (nw != iw || nh != ih) MagickResizeImage(mw, nw, nh, LanczosFilter);
    PixelWand *bg = NewPixelWand();
    PixelSetColor(bg, "#00000000");
    MagickSetImageBackgroundColor(mw, bg);
    DestroyPixelWand(bg);
    MagickSetFormat(mw, "SIXEL");
    MagickSetImageFormat(mw, "SIXEL");
    size_t blen = 0;
    unsigned char *blob = MagickGetImageBlob(mw, &blen);
    DestroyMagickWand(mw);
    if (!blob || !blen) {
        if (blob) MagickRelinquishMemory(blob);
        return NULL;
    }
    char *out = xmalloc(blen + 1);
    memcpy(out, blob, blen);
    out[blen] = 0;
    MagickRelinquishMemory(blob);
    *outlen = blen;
    *w = (int)nw;
    *h = (int)nh;
    return out;
}
#else
static char *encode_inproc(const unsigned char *data, size_t len, const char *fmt, int max_w,
                           int max_h, size_t *outlen, int *w, int *h)
{
    /* ImageMagick command line with the same explicit decoder */
    char *cmd = xasprintf("magick -limit width 16384 -limit height 16384 -limit memory 256MiB "
                          "-limit disk 0 -limit time 10 '%s:-[0]' -resize '%dx%d>' "
                          "-print '%%w %%h\\n' sixel:- 2>/dev/null",
                          fmt, max_w, max_h);
    size_t n = 0;
    char *out = run_filter(cmd, (const char *)data, len, &n);
    free(cmd);
    if (!out || !n) {
        free(out);
        return NULL;
    }
    *w = max_w;
    *h = max_h;
    char *esc = strchr(out, '\033');
    if (!esc) {
        free(out);
        return NULL;
    }
    if (esc != out) {
        sscanf(out, "%d %d", w, h);
        size_t off = (size_t)(esc - out);
        memmove(out, esc, n - off + 1);
        n -= off;
    }
    *outlen = n;
    return out;
}
#endif

#ifdef __linux__
#include <linux/landlock.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

/* no file may be written or created, no TCP connection made */
static void landlock_restrict(void)
{
#ifdef LANDLOCK_CREATE_RULESET_VERSION
    long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) return;
    struct landlock_ruleset_attr ra;
    memset(&ra, 0, sizeof(ra));
    ra.handled_access_fs = LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR |
                           LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
                           LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
                           LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO |
                           LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) ra.handled_access_fs |= LANDLOCK_ACCESS_FS_REFER;
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) ra.handled_access_fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
#ifdef LANDLOCK_ACCESS_NET_CONNECT_TCP
    if (abi >= 4)
        ra.handled_access_net = LANDLOCK_ACCESS_NET_CONNECT_TCP | LANDLOCK_ACCESS_NET_BIND_TCP;
#endif
    size_t sz = abi >= 4 ? sizeof(ra) : offsetof(struct landlock_ruleset_attr, handled_access_net);
    int fd = (int)syscall(SYS_landlock_create_ruleset, &ra, sz, 0);
    if (fd < 0) return;
    if (syscall(SYS_landlock_restrict_self, fd, 0) != 0) { /* best effort */ }
    close(fd);
#endif
}
#endif

static void sandbox_child(void)
{
    struct rlimit rl;
    rl.rlim_cur = rl.rlim_max = 1024UL * 1024 * 1024; /* address space */
    setrlimit(RLIMIT_AS, &rl);
    rl.rlim_cur = rl.rlim_max = 15; /* seconds of CPU */
    setrlimit(RLIMIT_CPU, &rl);
    rl.rlim_cur = rl.rlim_max = 0; /* no core files */
    setrlimit(RLIMIT_CORE, &rl);
    rl.rlim_cur = rl.rlim_max = 0; /* no files may grow */
    setrlimit(RLIMIT_FSIZE, &rl);
#ifdef __linux__
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    /* an empty network namespace (no way to reach anything) and a
     * private mount namespace in which every file system is read-only */
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWNS) == 0 ||
        unshare(CLONE_NEWUSER | CLONE_NEWNET) == 0) {
#ifdef SYS_mount_setattr
        struct {
            unsigned long long attr_set, attr_clr, propagation, userns_fd;
        } ma = {0x00000001 /* MOUNT_ATTR_RDONLY */, 0, 0, 0};
        if (syscall(SYS_mount_setattr, -100 /* AT_FDCWD */, "/", 0x8000 /* AT_RECURSIVE */, &ma,
                    sizeof(ma)) != 0) { /* older kernel: Landlock below */ }
#endif
    }
    landlock_restrict();
#endif
}

static int write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

char *sixel_encode(const unsigned char *data, size_t len, int max_w, int max_h,
                   size_t *outlen, int *w, int *h)
{
    const char *fmt = image_format(data, len);
    if (!fmt || max_w < 1 || max_h < 1) return NULL;
    int pfd[2];
    if (pipe(pfd) != 0) return NULL;
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        close(pfd[0]);
        /* nothing but the pipe: no terminal, no sockets */
        int keep = pfd[1];
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
        }
        for (int fd = 3; fd < 1024; fd++)
            if (fd != keep) close(fd);
        sandbox_child();
        size_t n = 0;
        int iw = 0, ih = 0;
        char *six = encode_inproc(data, len, fmt, max_w, max_h, &n, &iw, &ih);
        if (six) {
            char hdr[64];
            int hl = snprintf(hdr, sizeof(hdr), "%d %d %zu\n", iw, ih, n);
            if (write_all(keep, hdr, (size_t)hl) == 0) write_all(keep, six, n);
        }
        _exit(six ? 0 : 1);
    }
    close(pfd[1]);
    strbuf b;
    sb_init(&b);
    const size_t cap = 64UL * 1024 * 1024;
    long long deadline = 20000; /* ms */
    int ok = 1;
    char buf[65536];
    while (ok) {
        struct pollfd p = {pfd[0], POLLIN, 0};
        int r = poll(&p, 1, 250);
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) {
            deadline -= 250;
            if (deadline <= 0) ok = 0;
            continue;
        }
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sb_addn(&b, buf, (size_t)n);
        if (b.len > cap) ok = 0;
    }
    close(pfd[0]);
    if (!ok) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!ok || !WIFEXITED(st) || WEXITSTATUS(st) != 0 || !b.len) {
        sb_free(&b);
        return NULL;
    }
    int iw = 0, ih = 0;
    size_t n = 0;
    char *nl = memchr(b.s, '\n', b.len);
    if (!nl || sscanf(b.s, "%d %d %zu", &iw, &ih, &n) != 3) {
        sb_free(&b);
        return NULL;
    }
    size_t off = (size_t)(nl + 1 - b.s);
    if (off + n != b.len || iw < 1 || ih < 1 || iw > max_w || ih > max_h ||
        !sixel_valid(b.s + off, n)) {
        sb_free(&b);
        return NULL;
    }
    char *out = xmalloc(n + 1);
    memcpy(out, b.s + off, n);
    out[n] = 0;
    sb_free(&b);
    *outlen = n;
    *w = iw;
    *h = ih;
    return out;
}

/* ======================================================================
 * cropping: a message image that is only partly in view is shown cut to
 * the visible cell rows, so it scrolls smoothly instead of popping in and
 * out.  The sixel we made is decoded once into palette indices, and the
 * visible rows are encoded again on demand (no ImageMagick round trip).
 * ====================================================================== */

#define SIX_NONE 0xFFFF   /* a pixel no sixel painted: stays transparent */
#define SIX_MAXREG 1024   /* colour registers we keep */

struct sixel_img {
    int w, h;
    uint16_t *px;        /* w * h palette indices or SIX_NONE */
    char *intro;         /* "ESC P ... q" */
    char *palette;       /* the colour definitions, verbatim */
    int ncolors;         /* 1 + highest register used */
};

static int six_num(const char *s, size_t n, size_t *i)
{
    long v = 0;
    while (*i < n && isdigit((unsigned char)s[*i])) {
        if (v < 100000) v = v * 10 + (s[*i] - '0');
        (*i)++;
    }
    return (int)v;
}

/* one pass over the data; with px == NULL it only measures */
static int six_scan(const char *s, size_t n, size_t start, struct sixel_img *im, strbuf *pal)
{
    int x = 0, band = 0, color = 0, maxx = 0, maxy = 0;
    for (size_t i = start; i < n;) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\033') break;
        if (c == '"') { /* raster attributes: Pan;Pad;Ph;Pv */
            int v[4] = {0, 0, 0, 0}, k = 0;
            i++;
            for (;;) {
                v[k] = six_num(s, n, &i);
                if (i < n && s[i] == ';' && k < 3) { k++; i++; }
                else break;
            }
            if (v[2] > maxx) maxx = v[2];
            if (v[3] > maxy) maxy = v[3];
            continue;
        }
        if (c == '#') {
            size_t at = i++;
            int reg = six_num(s, n, &i);
            if (i < n && s[i] == ';') { /* a definition: #reg;sys;a;b;c */
                while (i < n && (s[i] == ';' || isdigit((unsigned char)s[i]))) i++;
                if (pal && reg < SIX_MAXREG) sb_addn(pal, s + at, i - at);
            }
            color = reg;
            if (reg < SIX_MAXREG && reg + 1 > im->ncolors) im->ncolors = reg + 1;
            continue;
        }
        if (c == '$') { x = 0; i++; continue; }
        if (c == '-') { x = 0; band++; i++; continue; }
        int rep = 1;
        if (c == '!') {
            i++;
            rep = six_num(s, n, &i);
            if (i >= n) break;
            c = (unsigned char)s[i];
        }
        i++;
        if (c < '?' || c > '~') continue;
        int bits = c - '?';
        if (rep < 1) rep = 1;
        if (im->px && bits && color < SIX_MAXREG) {
            for (int k = 0; k < 6; k++) {
                if (!(bits & (1 << k))) continue;
                int y = band * 6 + k;
                if (y >= im->h) break;
                uint16_t *row = im->px + (size_t)y * (size_t)im->w;
                for (int r = 0; r < rep && x + r < im->w; r++) row[x + r] = (uint16_t)color;
            }
        }
        if (bits) {
            int top = band * 6 + 6;
            for (int k = 5; k >= 0; k--, top--)
                if (bits & (1 << k)) break;
            if (top > maxy) maxy = top;
        }
        x += rep;
        if (x > maxx) maxx = x;
        if (x > 16384 || band > 16384 / 6) return -1;
    }
    if (!im->px) {
        im->w = maxx;
        im->h = maxy;
    }
    return 0;
}

sixel_img *sixel_decode(const char *s, size_t n)
{
    if (!s || n < 5 || s[0] != '\033' || s[1] != 'P') return NULL;
    const char *q = memchr(s, 'q', n);
    if (!q) return NULL;
    size_t start = (size_t)(q + 1 - s);
    sixel_img *im = xcalloc(1, sizeof(*im));
    if (six_scan(s, n, start, im, NULL) < 0 || im->w < 1 || im->h < 1 ||
        (long)im->w * im->h > 64L * 1024 * 1024) {
        free(im);
        return NULL;
    }
    im->px = xmalloc((size_t)im->w * (size_t)im->h * sizeof(uint16_t));
    for (size_t k = 0; k < (size_t)im->w * (size_t)im->h; k++) im->px[k] = SIX_NONE;
    strbuf pal;
    sb_init(&pal);
    sb_add(&pal, "");
    im->ncolors = 0;
    six_scan(s, n, start, im, &pal);
    im->palette = pal.s;
    im->intro = xstrndup(s, start);
    return im;
}

void sixel_img_free(sixel_img *im)
{
    if (!im) return;
    free(im->px);
    free(im->intro);
    free(im->palette);
    free(im);
}

int sixel_img_height(const sixel_img *im) { return im ? im->h : 0; }

static void six_run(strbuf *b, int ch, int n)
{
    if (n <= 0) return;
    if (n > 3) {
        sb_printf(b, "!%d%c", n, ch);
        return;
    }
    char c = (char)ch;
    while (n--) sb_addn(b, &c, 1);
}

char *sixel_crop(const sixel_img *im, int y0, int h, size_t *outlen)
{
    if (!im || y0 < 0 || y0 >= im->h || h < 1) return NULL;
    if (y0 + h > im->h) h = im->h - y0;
    int w = im->w, nc = im->ncolors ? im->ncolors : 1;
    strbuf b;
    sb_init(&b);
    sb_add(&b, im->intro);
    sb_printf(&b, "\"1;1;%d;%d", w, h);
    sb_add(&b, im->palette);
    /* per band: the six bits of each column, for every colour present */
    unsigned char *bits = xcalloc((size_t)nc, (size_t)w);
    int *used = xmalloc((size_t)nc * sizeof(int));
    char *seen = xcalloc((size_t)nc, 1);
    for (int by = 0; by < h; by += 6) {
        int nused = 0;
        for (int k = 0; k < 6 && by + k < h; k++) {
            const uint16_t *row = im->px + (size_t)(y0 + by + k) * (size_t)w;
            for (int x = 0; x < w; x++) {
                uint16_t c = row[x];
                if (c == SIX_NONE || c >= nc) continue;
                if (!seen[c]) {
                    seen[c] = 1;
                    used[nused++] = c;
                }
                bits[(size_t)c * (size_t)w + (size_t)x] |= (unsigned char)(1 << k);
            }
        }
        for (int u = 0; u < nused; u++) {
            int c = used[u];
            unsigned char *r = bits + (size_t)c * (size_t)w;
            sb_printf(&b, "#%d", c);
            int last = w;
            while (last > 0 && !r[last - 1]) last--;
            for (int x = 0; x < last;) {
                int e = x;
                while (e < last && r[e] == r[x]) e++;
                six_run(&b, '?' + r[x], e - x);
                x = e;
            }
            if (u + 1 < nused) sb_add(&b, "$");
            memset(r, 0, (size_t)w);
            seen[c] = 0;
        }
        if (by + 6 < h) sb_add(&b, "-");
    }
    free(bits);
    free(used);
    free(seen);
    sb_add(&b, "\033\\");
    *outlen = b.len;
    return b.s;
}
