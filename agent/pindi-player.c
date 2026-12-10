/*
 * pindi-player - PiNDI splash screen + NDI receiver, one per display output.
 *
 * Owns the HDMI outputs through DRM/KMS from early boot. For every output:
 *   - shows the splash image with the IP (bottom left) and serial (bottom right)
 *   - finds its NDI stream (output 1: OUT_<serial>, output 2: OUT_<serial>_2, ...)
 *   - displays it full screen through the hardware scaler
 *   - falls back to the splash whenever the stream is lost, and reconnects
 *
 * Threads: one NDI receiver per output; the main thread does all KMS work with
 * non-blocking atomic commits, so outputs never wait on each other's vsync.
 * Works on the Pi 3 (vc4), Pi 4 and Pi 5: the video pixel format is chosen from
 * what each output's plane supports (UYVY, else NV16, else RGB).
 *
 * Settings come from the environment (see /etc/default/pindi).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <jpeglib.h>

#include <alsa/asoundlib.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include <dlfcn.h>
#include <linux/cec.h>
#include <linux/videodev2.h>
#include <Processing.NDI.Lib.h>
#include <Processing.NDI.DynamicLoad.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#define LOG(...) do { printf(__VA_ARGS__); putchar('\n'); } while (0)

/* Text height cap: 16pt at 96 dpi. */
#define FONT_PT_PX 21
#define MAX_OUT 4
#define NBUF 8 /* per output; outputs showing its source hold some of them (decode once) */
#define RUN_DIR "/run/pindi"     /* status, previews (this program and pindi-sender write here) */
#define CTL_DIR "/run/pindi-ctl" /* live switches, Identify: written by the web interface only (root) */
#define CEC_REMOTE_FILE "/etc/pindi/cec-remote.v1" /* the remote's button mappings, written by the web UI */
enum { HOLD_NONE, HOLD_BLANK, HOLD_SPLASH }; /* the remote's Blank and Splash: video held back */
#define WEB_RUN "/run/pindi-web" /* preview requests from the web front end */

static const NDIlib_v6 *ndi;
static bool hx_decode; /* the SDK can decode NDI|HX, so a sender may use either codec */
static void (*ndi_request_keyframe)(NDIlib_recv_instance_t); /* Advanced SDK only */
static volatile sig_atomic_t running = 1;
static void on_signal(int sig) { (void)sig; running = 0; }

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *cfg(const char *key, const char *def)
{
    const char *v = getenv(key);
    return (v && *v) ? v : def;
}

/* Per-output setting: PINDI_OUT<n>_<KEY>, and for output 1 also the older PINDI_<KEY>. */
static const char *ocfg(int n, const char *key, const char *def)
{
    char k[64];
    snprintf(k, sizeof k, "PINDI_OUT%d_%s", n, key);
    const char *v = getenv(k);
    if (v && *v)
        return v;
    if (n == 1) {
        snprintf(k, sizeof k, "PINDI_%s", key);
        v = getenv(k);
        if (v && *v)
            return v;
    }
    return def;
}

/* ------------------------------------------------------------------ device info */

static char serial[64];

static void read_serial(char *out, size_t n)
{
    FILE *f = fopen("/sys/firmware/devicetree/base/serial-number", "rb");
    size_t len = 0;
    out[0] = 0;
    if (f) {
        len = fread(out, 1, n - 1, f);
        fclose(f);
    }
    out[len] = 0;
    /* Strip NULs / whitespace. */
    size_t j = 0;
    for (size_t i = 0; i < len; i++)
        if (isalnum((unsigned char)out[i]))
            out[j++] = out[i];
    out[j] = 0;

    if (!out[0]) {
        char line[256];
        f = fopen("/proc/cpuinfo", "r");
        while (f && fgets(line, sizeof line, f))
            if (sscanf(line, "Serial : %63s", out) == 1 || sscanf(line, "Serial\t: %63s", out) == 1)
                break;
        if (f)
            fclose(f);
    }
    if (!out[0])
        snprintf(out, n, "unknown");
}

static void read_ip(char *out, size_t n)
{
    struct ifaddrs *ifa, *p;
    int best = 0;
    snprintf(out, n, "no network");
    if (getifaddrs(&ifa))
        return;
    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
            continue;
        if ((p->ifa_flags & IFF_LOOPBACK) || !(p->ifa_flags & IFF_UP))
            continue;
        int score = strcmp(p->ifa_name, "eth0") == 0 ? 2 : 1;
        if (score > best) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, out, n);
            best = score;
        }
    }
    freeifaddrs(ifa);
}

static void write_file_atomic(const char *path, const char *data)
{
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fputs(data, f);
    fclose(f);
    rename(tmp, path);
}

/* ------------------------------------------------------------------ splash image */

struct image { int w, h; uint32_t *px; }; /* XRGB8888 */

struct jerr { struct jpeg_error_mgr pub; jmp_buf jb; };
static void jpeg_fail(j_common_ptr c) { longjmp(((struct jerr *)c->err)->jb, 1); }

static bool load_jpeg(const char *path, struct image *im)
{
    struct jpeg_decompress_struct cinfo;
    struct jerr err;
    FILE *f = fopen(path, "rb");
    if (!f) {
        LOG("splash: cannot open %s: %s", path, strerror(errno));
        return false;
    }
    cinfo.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = jpeg_fail;
    if (setjmp(err.jb)) {
        LOG("splash: cannot decode %s", path);
        jpeg_destroy_decompress(&cinfo);
        fclose(f);
        free(im->px);
        im->px = NULL;
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, f);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_EXT_BGRX; /* == little-endian XRGB8888 */
    jpeg_start_decompress(&cinfo);
    im->w = cinfo.output_width;
    im->h = cinfo.output_height;
    im->px = im->w <= 16384 && im->h <= 16384 ? malloc((size_t)im->w * im->h * 4) : NULL;
    if (!im->px) {
        LOG("splash: %s is too big (%dx%d)", path, im->w, im->h);
        jpeg_destroy_decompress(&cinfo);
        fclose(f);
        return false;
    }
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = (JSAMPROW)(im->px + (size_t)cinfo.output_scanline * im->w);
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(f);
    return true;
}

/* Background colour: average of 8x8 patches 5% in from each corner (edges can have artefacts). */
static uint32_t image_bg(const struct image *im)
{
    unsigned sum[3] = { 0 }, n = 0;
    int ix = im->w / 20, iy = im->h / 20;
    int xs[2] = { ix, im->w - ix - 8 }, ys[2] = { iy, im->h - iy - 8 };
    for (int c = 0; c < 4; c++)
        for (int y = ys[c / 2]; y < ys[c / 2] + 8; y++)
            for (int x = xs[c % 2]; x < xs[c % 2] + 8; x++) {
                if (x < 0 || y < 0 || x >= im->w || y >= im->h)
                    continue;
                uint32_t p = im->px[(size_t)y * im->w + x];
                sum[0] += p & 255;
                sum[1] += (p >> 8) & 255;
                sum[2] += (p >> 16) & 255;
                n++;
            }
    if (!n)
        return im->px[0];
    return (sum[0] / n) | (sum[1] / n) << 8 | (sum[2] / n) << 16;
}

static bool near_bg(uint32_t p, uint32_t bg)
{
    for (int sh = 0; sh < 24; sh += 8)
        if (abs((int)((p >> sh) & 255) - (int)((bg >> sh) & 255)) > 12)
            return false;
    return true;
}

/* True if most of a row/column (stepping by step) differs from the background. */
static bool edge_is_line(const struct image *im, size_t first, size_t step, int n, uint32_t bg)
{
    int off = 0;
    for (int i = 0; i < n; i++)
        off += !near_bg(im->px[first + i * step], bg);
    return off > n / 2;
}

/* Crop up to 4 px of border lines (e.g. a light frame) that don't match the background. */
static void trim_edges(struct image *im, uint32_t bg)
{
    int top = 0, bot = 0, left = 0, right = 0;
    while (top < 4 && edge_is_line(im, (size_t)top * im->w, 1, im->w, bg)) top++;
    while (bot < 4 && edge_is_line(im, (size_t)(im->h - 1 - bot) * im->w, 1, im->w, bg)) bot++;
    while (left < 4 && edge_is_line(im, left, im->w, im->h, bg)) left++;
    while (right < 4 && edge_is_line(im, im->w - 1 - right, im->w, im->h, bg)) right++;
    if (!(top | bot | left | right))
        return;
    int nw = im->w - left - right, nh = im->h - top - bot;
    for (int y = 0; y < nh; y++)
        memmove(im->px + (size_t)y * nw, im->px + (size_t)(y + top) * im->w + left, (size_t)nw * 4);
    im->w = nw;
    im->h = nh;
}

/* Scale the image to fit (keeping aspect), centred on its own background colour. */
static void render_fit(uint32_t *dst, int W, int H, const struct image *im)
{
    if (!im->px) {
        memset(dst, 0, (size_t)W * H * 4);
        return;
    }
    uint32_t bg = image_bg(im);
    for (size_t i = 0; i < (size_t)W * H; i++)
        dst[i] = bg;

    double s = fmin((double)W / im->w, (double)H / im->h);
    int dw = (int)(im->w * s + 0.5), dh = (int)(im->h * s + 0.5);
    int ox = (W - dw) / 2, oy = (H - dh) / 2;
    int *x0 = malloc(dw * sizeof(int)), *x1 = malloc(dw * sizeof(int)), *wx = malloc(dw * sizeof(int));

    for (int x = 0; x < dw; x++) {
        double fx = (x + 0.5) / s - 0.5;
        if (fx < 0) fx = 0;
        int i0 = (int)fx;
        if (i0 > im->w - 1) i0 = im->w - 1;
        x0[x] = i0;
        x1[x] = i0 + 1 < im->w ? i0 + 1 : i0;
        wx[x] = (int)((fx - i0) * 256);
    }
    for (int y = 0; y < dh; y++) {
        double fy = (y + 0.5) / s - 0.5;
        if (fy < 0) fy = 0;
        int y0 = (int)fy;
        if (y0 > im->h - 1) y0 = im->h - 1;
        int y1 = y0 + 1 < im->h ? y0 + 1 : y0;
        int wy = (int)((fy - y0) * 256);
        const uint32_t *r0 = im->px + (size_t)y0 * im->w, *r1 = im->px + (size_t)y1 * im->w;
        uint32_t *d = dst + (size_t)(oy + y) * W + ox;
        for (int x = 0; x < dw; x++) {
            uint32_t a = r0[x0[x]], b = r0[x1[x]], c = r1[x0[x]], e = r1[x1[x]];
            uint32_t out = 0;
            for (int sh = 0; sh < 24; sh += 8) {
                int top = (((a >> sh) & 255) * (256 - wx[x]) + ((b >> sh) & 255) * wx[x]) >> 8;
                int bot = (((c >> sh) & 255) * (256 - wx[x]) + ((e >> sh) & 255) * wx[x]) >> 8;
                out |= (uint32_t)((top * (256 - wy) + bot * wy) >> 8) << sh;
            }
            d[x] = out;
        }
    }
    free(x0);
    free(x1);
    free(wx);
}

/* ------------------------------------------------------------------ text (main thread only) */

static FT_Library ft;
static FT_Face face;
static bool font_ok;
static bool splash_info = true; /* PINDI_SPLASH_INFO=0: plain splash, no IP/serial/status */

/* Next code point of UTF-8 text (stream and device names can be anything); bad bytes as U+FFFD. */
static uint32_t utf8_next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    uint32_t c = *s++;
    int extra = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (c >= 0x80 && !extra) {
        *ps = (const char *)s;
        return 0xFFFD;
    }
    c &= extra ? 0x3F >> extra : 0x7F;
    for (int i = 0; i < extra; i++, s++) {
        if ((*s & 0xC0) != 0x80) {
            *ps = (const char *)s;
            return 0xFFFD;
        }
        c = c << 6 | (*s & 0x3F);
    }
    *ps = (const char *)s;
    return c;
}

/* Text in face f (each thread its own: FreeType is not thread safe), at its current size. */
static int text_width_f(FT_Face f, const char *s)
{
    int w = 0;
    while (*s)
        if (!FT_Load_Char(f, utf8_next(&s), FT_LOAD_DEFAULT))
            w += f->glyph->advance.x >> 6;
    return w;
}

static void draw_text_f(FT_Face f, uint32_t *px, int W, int H, int x, int base, const char *s, uint32_t rgb)
{
    while (*s) {
        if (FT_Load_Char(f, utf8_next(&s), FT_LOAD_RENDER))
            continue;
        FT_GlyphSlot g = f->glyph;
        int gx = x + g->bitmap_left, gy = base - g->bitmap_top;
        for (int r = 0; r < (int)g->bitmap.rows; r++) {
            int y = gy + r;
            if (y < 0 || y >= H)
                continue;
            const uint8_t *row = g->bitmap.buffer + r * g->bitmap.pitch;
            for (int c = 0; c < (int)g->bitmap.width; c++) {
                int xx = gx + c;
                unsigned a = row[c];
                if (!a || xx < 0 || xx >= W)
                    continue;
                uint32_t *d = &px[(size_t)y * W + xx], o = 0;
                for (int sh = 0; sh < 24; sh += 8)
                    o |= ((((*d >> sh) & 255) * (255 - a) + ((rgb >> sh) & 255) * a) / 255) << sh;
                *d = o;
            }
        }
        x += g->advance.x >> 6;
    }
}

static int text_width(const char *s) { return text_width_f(face, s); }

static void draw_text(uint32_t *px, int W, int H, int x, int base, const char *s, uint32_t rgb)
{
    draw_text_f(face, px, W, H, x, base, s, rgb);
}

/* ------------------------------------------------------------------ buffers */

static int drm_fd = -1;
static int wake_pipe[2] = { -1, -1 };

struct buf {
    uint32_t fb, handle, pitch, fmt;
    int w, h;
    uint64_t size, uv_off; /* uv_off: CbCr plane offset for NV16 / NV12 */
    uint8_t *map;
};

/* XRGB8888 / XBGR8888 / UYVY (one plane) or NV16 / NV12 (Y plane then CbCr plane, one allocation).
 * NV12 is what the hardware H.264 decoder writes: its planes are 16 lines aligned. */
static int nv12_rows(int h) { return (h + 15) & ~15; }

static bool buf_create(int w, int h, uint32_t fmt, struct buf *b)
{
    bool nv16 = fmt == DRM_FORMAT_NV16, nv12 = fmt == DRM_FORMAT_NV12;
    int bpp = nv16 || nv12 ? 8 : fmt == DRM_FORMAT_UYVY ? 16 : 32;
    struct drm_mode_create_dumb c = { .width = w, .height = nv16 ? h * 2 : nv12 ? nv12_rows(h) * 3 / 2 : h,
                                      .bpp = bpp };
    struct drm_mode_map_dumb m = { 0 };
    memset(b, 0, sizeof *b);
    if (drmIoctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) {
        LOG("display: cannot allocate %dx%d buffer: %s", w, h, strerror(errno));
        return false;
    }
    b->handle = c.handle;
    b->pitch = c.pitch;
    b->size = c.size;
    b->w = w;
    b->h = h;
    b->fmt = fmt;
    b->uv_off = nv16 ? (uint64_t)c.pitch * h : nv12 ? (uint64_t)c.pitch * nv12_rows(h) : 0;
    uint32_t handles[4] = { c.handle, nv16 || nv12 ? c.handle : 0 };
    uint32_t pitches[4] = { c.pitch, nv16 || nv12 ? c.pitch : 0 };
    uint32_t offsets[4] = { 0, (uint32_t)b->uv_off };
    if (drmModeAddFB2(drm_fd, w, h, fmt, handles, pitches, offsets, &b->fb, 0))
        goto fail;
    m.handle = c.handle;
    if (drmIoctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &m))
        goto fail;
    b->map = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, m.offset);
    if (b->map == MAP_FAILED) {
        b->map = NULL;
        goto fail;
    }
    return true;
fail:
    LOG("display: cannot create %dx%d buffer: %s", w, h, strerror(errno));
    if (b->fb)
        drmModeRmFB(drm_fd, b->fb);
    struct drm_mode_destroy_dumb d = { .handle = c.handle };
    drmIoctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    memset(b, 0, sizeof *b);
    return false;
}

static void buf_destroy(struct buf *b)
{
    if (!b->handle)
        return;
    if (b->map)
        munmap(b->map, b->size);
    if (b->fb)
        drmModeRmFB(drm_fd, b->fb);
    struct drm_mode_destroy_dumb d = { .handle = b->handle };
    drmIoctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    memset(b, 0, sizeof *b);
}

/* The Pi 3/4 HVS has no packed 4:2:2 format, so split UYVY into NV16 (Y plane + CbCr plane). */
static void uyvy_to_nv16(const uint8_t *s, uint8_t *y, uint8_t *uv, int w)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 32 <= w; x += 32) {
        uint8x16x4_t p = vld4q_u8(s + x * 2); /* U Y0 V Y1 */
        uint8x16x2_t luma = { { p.val[1], p.val[3] } };
        uint8x16x2_t chroma = { { p.val[0], p.val[2] } };
        vst2q_u8(y + x, luma);
        vst2q_u8(uv + x, chroma);
    }
#endif
    for (; x + 2 <= w; x += 2) {
        const uint8_t *p = s + x * 2;
        uv[x] = p[0];
        y[x] = p[1];
        uv[x + 1] = p[2];
        y[x + 1] = p[3];
    }
}

/* ------------------------------------------------------------------ outputs */

enum { B_NONE = -1, B_FREE, B_WRITING, B_READY, B_QUEUED, B_SCANOUT };
enum { P_NONE, P_SPLASH, P_VIDEO, P_EXT, P_OVERLAY }; /* P_OVERLAY: only the overlay plane changes */
#define OV_NBUF 3 /* overlay pictures: on screen, queued with a commit, being written / ready */

struct output {
    int n; /* 1-based, as shown in the web UI */
    char conn_name[32];
    uint32_t conn_id, crtc_id, plane_id;
    bool has_uyvy, has_nv16, has_nv12;
    struct { uint32_t fb, crtc, sx, sy, sw, sh, cx, cy, cw, ch, rot, enc; } pp;
    uint64_t enc_601, enc_709; /* COLOR_ENCODING values (pp.enc 0: not supported) */
    uint32_t p_mode, p_active, p_conn_crtc;

    /* Main thread only. */
    bool connected, active;
    drmModeModeInfo mode;
    uint32_t mode_blob;
    int W, H;
    struct buf splash;
    uint32_t *base, *comp;
    char shown_ip[64], shown_msg[192];
    bool identify, restore_video; /* web UI "Identify": big text on the splash, video held back */
    char ident[256];              /* its lines, '\n' separated */
    int last_video;               /* buffer last on screen, to put back after identifying */
    int pending; /* P_*: a commit is in flight */
    uint64_t rotation;
    bool rot_logged, commit_logged, mode_failed;
    uint64_t enable_retry_at;
    uint64_t splash_since; /* splash on screen since (0 = video) */
    bool standby;          /* display switched off after standby_min without video */

    /* Shared with the receiver thread (lock). */
    pthread_mutex_t lock;
    bool usable; /* display up: the receiver may post frames */
    struct buf vid[NBUF];
    int vstate[NBUF];
    double vaspect[NBUF];
    int64_t vsent[NBUF];  /* when the frame was captured (or sent), 100 ns UTC, or INT64_MAX: frame_pts() */
    uint64_t vrecv[NBUF]; /* when this Pi got the frame from NDI, monotonic us */
    int pw, ph;
    uint32_t pfmt; /* format of the current buffer pool */
    int ww, wh;
    uint32_t wfmt; /* format the receiver needs */
    bool want_realloc, want_splash, on_splash;
    int ready, ready2, queued, scanout; /* ready, ready2: the next frames to show, oldest first */
    int backlog;          /* refreshes in a row that found two frames waiting (lock) */
    char splash_msg[192]; /* what the receiver is doing, shown on the splash */
    bool thumb_reading;   /* the preview thread is reading a buffer: don't free any */
    bool cant_display;    /* no buffers for the current frame size (pw x ph) */
    bool wake_request;    /* receiver: our stream is there, turn the display back on */
    const char *probe_codec; /* codec_name() the format check found for probe_src (lock) */
    char probe_src[256];
    bool probing;            /* a format check is running (lock) */
    uint64_t probe_ms;       /* when the last one started (lock) */

    /* Configuration. */
    bool disabled; /* PINDI_OUT<n>_ENABLED=0: no NDI, HDMI signal off (e.g. encoder-only units) */
    int mix_role;  /* MIX_*: what this output shows in mixer mode (PINDI_OUT<n>_MIXER); MIX_NONE: its own stream */
    char target[160], alt[160], source_ip[64];
    char backup[160]; /* PINDI_OUT<n>_BACKUP_STREAM: played while the main stream is unavailable */
    uint64_t source_stale; /* out<n>.source's time stamp at start: a switch from before then is ignored */
    const char *rot_s, *mirror_s;
    const char *audio_s; /* PINDI_OUT<n>_AUDIO: hdmi, analog or off */
    int audio_delay_ms;  /* PINDI_OUT<n>_AUDIO_DELAY_MS: audio buffer = lip-sync delay */
    bool pacing;         /* PINDI_OUT<n>_PACING=smooth (experimental): frames on screen at an even cadence */
    bool low_delay;      /* PINDI_OUT<n>_LOW_DELAY=1: in the room with the performers - Full NDI and fast pacing,
                            whatever the other settings say */
    int standby_min;     /* PINDI_OUT<n>_STANDBY_MIN: display off after this long without video (0 = never) */
    bool cec;            /* PINDI_OUT<n>_CEC=1: also put the TV in standby / wake it over HDMI-CEC */
    int brightness;      /* PINDI_OUT<n>_BRIGHTNESS: -50..50, 0 = unchanged (the display's gamma table) */

    /* Remote control over HDMI-CEC (experimental, PINDI_OUT<n>_CEC_REMOTE=1): the TV remote's buttons,
     * mapped to actions in the web UI (CEC_REMOTE_FILE). The CEC thread owns the device. */
    bool cec_remote;
    int cec_tx;          /* CEC_TX_*: standby / wake for the CEC thread to send (atomic), 0 = none */
    pthread_t cec_thr;
    bool cec_thr_started;
    int shown_hold;      /* main thread: the hold the splash buffer was drawn for */
    /* o->lock: */
    int hold;            /* HOLD_*: the remote's Blank (black) or Splash, video held back */
    char cur_stream[160], cur_ip[64]; /* the stream (o->target) and source IP being looked for */
    char home_stream[160], home_ip[64], home_backup[160]; /* the saved source (or the web UI's last switch) */
    bool rc_pending;     /* a switch asked for by the remote, taken by the receiver thread (switch_poll) */
    char rc_stream[160], rc_ip[64], rc_backup[160];

    /* Overlay (PINDI_OUT<n>_OVERLAY): a second NDI stream with transparency (an alpha channel), on its own
     * plane above the video and blended there by the display hardware, per pixel. Not a chroma key: the
     * sender says how transparent each pixel is. Shown over video only (not the splash). */
    char ov_target[160], ov_ip[64];
    int crtc_idx;
    uint32_t ov_plane;   /* 0 = none (no overlay set, or no free plane) */
    struct { uint32_t fb, crtc, sx, sy, sw, sh, cx, cy, cw, ch, rot, blend, zpos; } op;
    uint64_t ov_coverage, ov_zpos; /* blend mode for straight (not premultiplied) alpha; zpos above the video */
    bool ov_premult;     /* no such blend mode: premultiply the pictures instead */
    bool ov_broken;      /* the display refused the overlay plane: no overlay (atomic) */
    bool ov_mute;        /* the mixer's overlay is off: it stays received but is not shown (atomic) */
    pthread_t ov_thr;
    bool ov_thr_started;
    char ov_st[448];     /* overlay receiver: its status as last written */
    /* o->lock: */
    struct buf ov[OV_NBUF];
    int ovstate[OV_NBUF];
    double ovaspect[OV_NBUF];
    int ov_pw, ov_ph;           /* size of the overlay pool (0: none yet) */
    int ov_ww, ov_wh;           /* size the overlay receiver needs */
    bool ov_want_realloc;
    bool ov_on;                 /* the overlay stream delivers pictures: show them over video */
    int ov_ready, ov_queued, ov_scanout;
    int ov_next;                /* main thread: what the commit in flight puts on the overlay plane (-1 off) */
    bool ov_touched;            /* main thread: the commit in flight changes the overlay plane */

    /* Audio playback (receiver thread only). */
    struct {
        snd_pcm_t *pcm;
        int rate;
        snd_pcm_uframes_t target, slack;
        uint64_t retry_at, last_frame;
        int16_t *buf;
        size_t cap;
        char info[160];
        uint64_t in, dropped, xruns, frames; /* samples received / not played, underruns, NDI frames */
        uint64_t max_gap, win_start;            /* longest wait between NDI audio frames (ms) */
        int64_t last_sent;                      /* the previous frame's NDI timestamp (100 ns UTC) */
        int extra_ms;                           /* added after underruns (jittery sender), kept per source */
        int logged_rate;
        snd_pcm_uframes_t win_min, pending_drop; /* lowest queue level in this 2 s window */
    } au;

    /* Latency of frames that reached the screen (main thread), published every 5 s. */
    struct { double pi_sum, pi_min, pi_max, tot_sum, tot_min, tot_max; int n, tot_n; uint64_t since; } lat;
    /* Frame pacing (o->lock): every frame goes on screen at its capture time + one delay, on the refresh
     * that time falls before, so a 30 fps source on 60 Hz shows each frame for exactly two refreshes
     * whatever the network and decoder jitter. The delay covers the slowest recent capture-to-ready time
     * and puts the due times mid-refresh, away from the boundary where jitter would flip frames between
     * neighbouring refreshes. It changes only when a frame was too slow (later), when a whole refresh is
     * to spare (one refresh earlier: same position) and when the source's and the display's clocks have
     * drifted the due times to a boundary (back to the middle: one planned 1- or 3-refresh frame). */
    struct {
        uint64_t vbl_us;  /* a recent vblank (monotonic us), from flips and vblank events */
        bool vbl_wait;    /* a vblank event is requested (main thread) */
        bool on;          /* timing known */
        bool center;      /* put the due times mid-refresh at the next chance */
        double lag_peak;  /* us: slowest recent capture -> ready time, decaying */
        double delay;     /* us from capture to on screen */
        double dev;       /* smoothed position of due times within a refresh, -0.5 .. 0.5 (0 = middle) */
        double last_pts;  /* monotonic us */
        uint64_t last_us;
        uint32_t held, late, moves; /* refreshes a frame waited for its time, frames shown late, delay moves */
        uint32_t full;                /* frames dropped because two were already waiting */
        double gap_min, gap_max;      /* us between consecutive capture times */
        double lag_min, lag_max;      /* us capture -> ready */
    } pace;
    /* How many refreshes each video frame stayed on screen (cadence; [4] = 4 or more), main thread. */
    struct { uint64_t shown_us, log_since; uint32_t hist[5], log_hist[5]; } cad;

    /* Decode once (share_mu): outputs showing the same source use one receiver, the leader's, and put
     * its decoded buffers on their own planes - no copy; rotation, mirror, size and brightness stay
     * per output. vuse[b]: how many other outputs have this output's buffer b ready, queued or on
     * screen (it is not written to until 0). ext_*: a leader's buffer this output shows, and whose. */
    struct output *leader;  /* following this output's receiver, NULL = none */
    char share_src[256];    /* leader: the source its receiver is connected to, "" = not leading */
    char share_url[128], share_video[64];
    char share_ip[64];      /* leader: the source IP it accepts (RTP, SRT), "" = any */
    int share_bw;
    bool share_lost;        /* leader: no picture now (RTP, SRT: it waits on); followers show their splash */
    bool share_flush;       /* the owner reallocates its buffers: get its buffers off screen */
    int vuse[NBUF];
    int ext_ready, ext_ready2, ext_queued, ext_scanout;
    struct output *ext_ready_of, *ext_ready2_of, *ext_queued_of, *ext_scanout_of;

    /* Receiver thread. */
    pthread_t thr;
    bool thr_started;
    struct { char state[32], source[256], url[128], video[64], target[160]; } st;
};

static struct output outs[MAX_OUT];
static int nout;
static pthread_mutex_t share_mu = PTHREAD_MUTEX_INITIALIZER; /* taken after an output's lock, never before */
static struct image splash_img;

static void wake(void)
{
    char c = 1;
    if (write(wake_pipe[1], &c, 1) < 0) { /* pipe full: main thread is awake anyway */ }
}

/* share_mu held: o no longer uses buffer idx of owner. */
static void ext_release(struct output *owner, int idx)
{
    if (owner && idx >= 0 && owner->vuse[idx] > 0)
        owner->vuse[idx]--;
}

/* Two frames waiting at this many refreshes in a row is not a burst but a standing backlog (a sender
 * at exactly the display rate never drains it): one frame is skipped, saving a refresh of delay. */
#define BACKLOG_DROP 30

/* o->lock held: frame idx is complete. Up to two frames wait to be shown, so a frame that arrives
 * right after another (decoders work in bursts) waits one refresh instead of replacing it; with
 * both waiting, the oldest is dropped (at most one refresh of delay). */
static void ready_push(struct output *o, int idx)
{
    if (o->ready < 0) {
        o->ready = idx;
    } else if (o->ready2 < 0) {
        o->ready2 = idx;
    } else {
        o->vstate[o->ready] = B_FREE;
        o->ready = o->ready2;
        o->ready2 = idx;
        o->pace.full++;
    }
    o->vstate[idx] = B_READY;
}

/* o->lock held: drop the frames waiting to be shown. */
static void ready_clear(struct output *o)
{
    if (o->ready >= 0)
        o->vstate[o->ready] = B_FREE;
    if (o->ready2 >= 0)
        o->vstate[o->ready2] = B_FREE;
    o->ready = o->ready2 = -1;
}

/* share_mu held: the same for an output showing a leader's frames. */
static void ext_push(struct output *f, struct output *L, int idx)
{
    if (f->ext_ready >= 0 && f->ext_ready2 >= 0) {
        ext_release(f->ext_ready_of, f->ext_ready);
        f->ext_ready = f->ext_ready2;
        f->ext_ready_of = f->ext_ready2_of;
        f->ext_ready2 = -1;
        f->ext_ready2_of = NULL;
    }
    if (f->ext_ready < 0) {
        f->ext_ready = idx;
        f->ext_ready_of = L;
    } else {
        f->ext_ready2 = idx;
        f->ext_ready2_of = L;
    }
    L->vuse[idx]++;
}

static void ext_clear_ready(struct output *f)
{
    ext_release(f->ext_ready_of, f->ext_ready);
    ext_release(f->ext_ready2_of, f->ext_ready2);
    f->ext_ready = f->ext_ready2 = -1;
    f->ext_ready_of = f->ext_ready2_of = NULL;
}

/* Leader thread: buffer idx of L is its newest frame - make it the next one on its followers too. */
static void share_publish(struct output *L, int idx)
{
    bool any = false;
    pthread_mutex_lock(&L->lock);
    pthread_mutex_lock(&share_mu);
    int st = L->vstate[idx];
    if (st == B_READY || st == B_QUEUED || st == B_SCANOUT)
        for (int i = 0; i < nout; i++) {
            struct output *f = &outs[i];
            if (f->leader != L)
                continue;
            ext_push(f, L, idx);
            any = true;
        }
    pthread_mutex_unlock(&share_mu);
    pthread_mutex_unlock(&L->lock);
    if (any)
        wake();
}

/* share_mu held: o stops leading; its followers search on their own. */
static void share_drop_followers(struct output *o)
{
    o->share_src[0] = 0;
    for (int i = 0; i < nout; i++)
        if (outs[i].leader == o) {
            outs[i].leader = NULL;
            ext_clear_ready(&outs[i]);
        }
}

/* Receiver thread: o's receiver is gone. */
static void share_release(struct output *o)
{
    pthread_mutex_lock(&share_mu);
    share_drop_followers(o);
    pthread_mutex_unlock(&share_mu);
}

/* Receiver thread: stop following. */
static void share_leave(struct output *o)
{
    pthread_mutex_lock(&share_mu);
    o->leader = NULL;
    ext_clear_ready(o);
    pthread_mutex_unlock(&share_mu);
}

/* Receiver thread: about to connect to source name (accepted from ip only, "" = any): the output already
 * receiving it (then follow it), or NULL after claiming the source for o (then connect). */
static struct output *share_claim(struct output *o, const char *name, const char *url, const char *ip, int bw)
{
    struct output *L = NULL;
    pthread_mutex_lock(&share_mu);
    share_drop_followers(o); /* they followed what o received before */
    for (int i = 0; i < nout && !L; i++)
        if (&outs[i] != o && outs[i].share_bw == bw && !strcmp(outs[i].share_src, name) &&
            !strcmp(outs[i].share_ip, ip) && outs[i].has_uyvy == o->has_uyvy && outs[i].has_nv16 == o->has_nv16 &&
            outs[i].has_nv12 == o->has_nv12)
            L = &outs[i];
    if (L) {
        o->leader = L;
    } else {
        snprintf(o->share_src, sizeof o->share_src, "%s", name);
        snprintf(o->share_url, sizeof o->share_url, "%s", url);
        snprintf(o->share_ip, sizeof o->share_ip, "%s", ip);
        o->share_video[0] = 0;
        o->share_bw = bw;
        o->share_lost = false;
    }
    pthread_mutex_unlock(&share_mu);
    return L;
}

/* Receiver thread, RTP or SRT (it waits on for a stream that stops): o has no picture now. Outputs following
 * it show their splash until it has again. */
static void share_set_lost(struct output *o, bool lost)
{
    pthread_mutex_lock(&share_mu);
    o->share_lost = lost;
    pthread_mutex_unlock(&share_mu);
}

/* Main thread: o's buffers go away (display off, reallocation): forget them wherever they are shown,
 * and give back the other outputs' buffers o itself held. */
static void share_forget(struct output *o)
{
    pthread_mutex_lock(&share_mu);
    ext_clear_ready(o);
    ext_release(o->ext_queued_of, o->ext_queued);
    ext_release(o->ext_scanout_of, o->ext_scanout);
    o->ext_queued = o->ext_scanout = -1;
    o->ext_queued_of = o->ext_scanout_of = NULL;
    for (int i = 0; i < nout; i++) {
        struct output *f = &outs[i];
        if (f->ext_ready_of == o)
            f->ext_ready = -1, f->ext_ready_of = NULL;
        if (f->ext_ready2_of == o)
            f->ext_ready2 = -1, f->ext_ready2_of = NULL;
        if (f->ext_ready < 0 && f->ext_ready2 >= 0) {
            f->ext_ready = f->ext_ready2, f->ext_ready_of = f->ext_ready2_of;
            f->ext_ready2 = -1, f->ext_ready2_of = NULL;
        }
        if (f->ext_queued_of == o)
            f->ext_queued = -1, f->ext_queued_of = NULL;
        if (f->ext_scanout_of == o)
            f->ext_scanout = -1, f->ext_scanout_of = NULL;
    }
    memset(o->vuse, 0, sizeof o->vuse);
    o->share_flush = false;
    pthread_mutex_unlock(&share_mu);
}

static uint32_t prop_id(uint32_t obj, uint32_t type, const char *name)
{
    uint32_t id = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, type);
    for (uint32_t k = 0; props && k < props->count_props && !id; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            id = p->prop_id;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

/* The value of enum property name's entry val_name (0 if there is none). */
static uint64_t prop_enum(uint32_t obj, uint32_t type, const char *name, const char *val_name)
{
    uint64_t val = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, type);
    for (uint32_t k = 0; props && k < props->count_props; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            for (int e = 0; e < p->count_enums; e++)
                if (!strcmp(p->enums[e].name, val_name))
                    val = p->enums[e].value;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return val;
}

static uint64_t prop_value(uint32_t obj, uint32_t type, const char *name)
{
    uint64_t val = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, type);
    for (uint32_t k = 0; props && k < props->count_props; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            val = props->prop_values[k];
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return val;
}

/* Open the KMS device. Only vc4 for the first 10 s, then accept any KMS driver.
 * (Pi 4/5: card0 is the 3D GPU, the display controller is a separate card.) */
static bool display_open(bool any_driver)
{
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;
        drmVersion *v = drmGetVersion(fd);
        bool want = v && (any_driver || strcmp(v->name, "vc4") == 0);
        drmModeRes *res = want ? drmModeGetResources(fd) : NULL;
        if (res && res->count_connectors > 0 && res->count_crtcs > 0 &&
            !drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) &&
            !drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) {
            LOG("display: using %s (%s)", path, v->name);
            drmModeFreeResources(res);
            drmFreeVersion(v);
            drm_fd = fd;
            return true;
        }
        if (res)
            drmModeFreeResources(res);
        if (v)
            drmFreeVersion(v);
        close(fd);
    }
    return false;
}

static int conn_cmp(const void *a, const void *b)
{
    return strcmp(((const struct output *)a)->conn_name, ((const struct output *)b)->conn_name);
}

struct ov_used { uint32_t id[MAX_OUT]; int n; };

/* Whether plane property name can be set (immutable ones are reported, not set). */
static bool prop_mutable(uint32_t obj, const char *name)
{
    bool ok = false;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, DRM_MODE_OBJECT_PLANE);
    for (uint32_t k = 0; props && k < props->count_props; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            ok = !(p->flags & DRM_MODE_PROP_IMMUTABLE);
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return ok;
}

/* An overlay plane for o's CRTC that scans out ARGB8888, not taken by another output's overlay. */
static void ov_discover(struct output *o, drmModePlaneRes *pr, struct ov_used *used)
{
    for (uint32_t p = 0; p < pr->count_planes && !o->ov_plane; p++) {
        drmModePlane *pl = drmModeGetPlane(drm_fd, pr->planes[p]);
        bool taken = false;
        for (int i = 0; pl && i < used->n; i++)
            taken |= used->id[i] == pl->plane_id;
        bool argb = false;
        for (uint32_t f = 0; pl && f < pl->count_formats; f++)
            argb |= pl->formats[f] == DRM_FORMAT_ARGB8888;
        if (pl && !taken && argb && (pl->possible_crtcs & (1u << o->crtc_idx)) &&
            prop_value(pl->plane_id, DRM_MODE_OBJECT_PLANE, "type") == DRM_PLANE_TYPE_OVERLAY)
            o->ov_plane = pl->plane_id;
        drmModeFreePlane(pl);
    }
    if (!o->ov_plane) {
        LOG("overlay: output %d: no free display plane for it", o->n);
        return;
    }
    used->id[used->n++] = o->ov_plane;
    uint32_t pl = o->ov_plane;
    o->op.fb = prop_id(pl, DRM_MODE_OBJECT_PLANE, "FB_ID");
    o->op.crtc = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
    o->op.sx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_X");
    o->op.sy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_Y");
    o->op.sw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_W");
    o->op.sh = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_H");
    o->op.cx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_X");
    o->op.cy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
    o->op.cw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_W");
    o->op.ch = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_H");
    o->op.rot = prop_id(pl, DRM_MODE_OBJECT_PLANE, "rotation");
    /* NDI's alpha is straight (not premultiplied): the "Coverage" blend mode, else premultiply ourselves. */
    o->op.blend = prop_mutable(pl, "pixel blend mode") ? prop_id(pl, DRM_MODE_OBJECT_PLANE, "pixel blend mode") : 0;
    o->ov_coverage = o->op.blend ? prop_enum(pl, DRM_MODE_OBJECT_PLANE, "pixel blend mode", "Coverage") : 0;
    o->ov_premult = !o->ov_coverage;
    /* Above the video plane: where the stacking order can be set, one more than the video's. */
    uint64_t primary_z = prop_value(o->plane_id, DRM_MODE_OBJECT_PLANE, "zpos");
    o->op.zpos = prop_mutable(pl, "zpos") ? prop_id(pl, DRM_MODE_OBJECT_PLANE, "zpos") : 0;
    o->ov_zpos = primary_z + 1;
    LOG("overlay: output %d: plane %u (%s alpha%s)", o->n, pl, o->ov_premult ? "premultiplied" : "straight",
        o->op.zpos ? "" : ", fixed stacking order");
}

/* Find every display connector and give each its own CRTC and primary plane. */
static void discover_outputs(void)
{
    drmModeRes *res = drmModeGetResources(drm_fd);
    drmModePlaneRes *pr = drmModeGetPlaneResources(drm_fd);
    uint32_t used_crtcs = 0;
    struct ov_used used_ov = { 0 };
    if (!res || !pr)
        goto out;

    for (int i = 0; i < res->count_connectors && nout < MAX_OUT; i++) {
        drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, res->connectors[i]);
        if (!c)
            continue;
        if (c->connector_type == DRM_MODE_CONNECTOR_WRITEBACK || c->connector_type == DRM_MODE_CONNECTOR_VIRTUAL) {
            drmModeFreeConnector(c);
            continue;
        }
        struct output *o = &outs[nout];
        memset(o, 0, sizeof *o);
        const char *tn = drmModeGetConnectorTypeName(c->connector_type);
        snprintf(o->conn_name, sizeof o->conn_name, "%s-%u", tn ? tn : "Unknown", c->connector_type_id);
        o->conn_id = c->connector_id;

        /* CRTC: the one already driving it if any, else the first free compatible one. */
        uint32_t possible = 0;
        for (int e = 0; e < c->count_encoders; e++) {
            drmModeEncoder *enc = drmModeGetEncoder(drm_fd, c->encoders[e]);
            if (enc)
                possible |= enc->possible_crtcs;
            drmModeFreeEncoder(enc);
        }
        int crtc_idx = -1;
        for (int k = 0; k < res->count_crtcs && crtc_idx < 0; k++)
            if ((possible & (1u << k)) && !(used_crtcs & (1u << k)))
                crtc_idx = k;
        drmModeFreeConnector(c);
        if (crtc_idx < 0)
            continue;

        /* Primary plane for that CRTC, and what it can scan out. */
        for (uint32_t p = 0; p < pr->count_planes && !o->plane_id; p++) {
            drmModePlane *pl = drmModeGetPlane(drm_fd, pr->planes[p]);
            if (pl && (pl->possible_crtcs & (1u << crtc_idx)) &&
                prop_value(pl->plane_id, DRM_MODE_OBJECT_PLANE, "type") == DRM_PLANE_TYPE_PRIMARY) {
                o->plane_id = pl->plane_id;
                for (uint32_t f = 0; f < pl->count_formats; f++) {
                    o->has_uyvy |= pl->formats[f] == DRM_FORMAT_UYVY;
                    o->has_nv16 |= pl->formats[f] == DRM_FORMAT_NV16;
                    o->has_nv12 |= pl->formats[f] == DRM_FORMAT_NV12;
                }
            }
            drmModeFreePlane(pl);
        }
        if (!o->plane_id)
            continue;

        used_crtcs |= 1u << crtc_idx;
        o->crtc_idx = crtc_idx;
        o->crtc_id = res->crtcs[crtc_idx];
        uint32_t pl = o->plane_id;
        o->pp.fb = prop_id(pl, DRM_MODE_OBJECT_PLANE, "FB_ID");
        o->pp.crtc = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
        o->pp.sx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_X");
        o->pp.sy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_Y");
        o->pp.sw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_W");
        o->pp.sh = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_H");
        o->pp.cx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_X");
        o->pp.cy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
        o->pp.cw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_W");
        o->pp.ch = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        o->pp.rot = prop_id(pl, DRM_MODE_OBJECT_PLANE, "rotation");
        o->pp.enc = prop_id(pl, DRM_MODE_OBJECT_PLANE, "COLOR_ENCODING");
        o->enc_601 = prop_enum(pl, DRM_MODE_OBJECT_PLANE, "COLOR_ENCODING", "ITU-R BT.601 YCbCr");
        o->enc_709 = prop_enum(pl, DRM_MODE_OBJECT_PLANE, "COLOR_ENCODING", "ITU-R BT.709 YCbCr");
        o->p_mode = prop_id(o->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
        o->p_active = prop_id(o->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
        o->p_conn_crtc = prop_id(o->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
        nout++;
    }
    qsort(outs, nout, sizeof outs[0], conn_cmp);
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        o->n = i + 1;
        o->ext_ready = o->ext_ready2 = o->ext_queued = o->ext_scanout = -1;
        pthread_mutex_init(&o->lock, NULL);
        o->ready = o->ready2 = o->queued = o->scanout = o->last_video = -1;
        for (int b = 0; b < NBUF; b++)
            o->vstate[b] = B_NONE;
        o->ov_ready = o->ov_queued = o->ov_scanout = o->ov_next = -1;
        for (int b = 0; b < OV_NBUF; b++)
            o->ovstate[b] = B_NONE;
        LOG("display: output %d = %s (video as %s)", o->n, o->conn_name,
            o->has_uyvy ? "UYVY" : o->has_nv16 ? "NV16" : "RGB");
        /* Its own overlay, or the mixer's overlay on a program output (configure_mixer sets that up later). */
        bool mix_ovl = !strcmp(cfg("PINDI_MIXER", ""), "1") && *cfg("PINDI_MIXER_OVERLAY", "") &&
                       !strcmp(ocfg(o->n, "MIXER", ""), "program");
        if ((*ocfg(o->n, "OVERLAY", "") || mix_ovl) && strcmp(ocfg(o->n, "ENABLED", "1"), "0"))
            ov_discover(o, pr, &used_ov);
    }
out:
    drmModeFreePlaneResources(pr);
    drmModeFreeResources(res);
}

/* PINDI_OUT<n>_ROTATE (0/180) and _MIRROR (none/horizontal/vertical). The HVS can't do 90/270. */
static uint64_t rotation_value(struct output *o)
{
    uint64_t v = !strcmp(o->rot_s, "180") ? DRM_MODE_ROTATE_180 : DRM_MODE_ROTATE_0;
    if (!strcasecmp(o->mirror_s, "horizontal"))
        v |= DRM_MODE_REFLECT_X;
    else if (!strcasecmp(o->mirror_s, "vertical"))
        v |= DRM_MODE_REFLECT_Y;
    return v;
}

/* Brightness through the display's gamma table: free (the HVS applies it to every pixel) and black
 * stays black. +50 lifts the mid-tones like a gamma of 2, -50 darkens them the same amount. Always
 * set, so going back to 0 undoes an earlier setting. */
static void set_brightness(struct output *o)
{
    drmModeCrtc *c = drmModeGetCrtc(drm_fd, o->crtc_id);
    int size = c ? c->gamma_size : 0;
    drmModeFreeCrtc(c);
    if (size < 2) {
        if (o->brightness)
            LOG("display: output %d: no gamma table here, brightness ignored", o->n);
        return;
    }
    uint16_t *lut = malloc(sizeof *lut * size);
    if (!lut)
        return;
    double inv = pow(2.0, -o->brightness / 50.0);
    for (int i = 0; i < size; i++)
        lut[i] = (uint16_t)lround(pow((double)i / (size - 1), inv) * 65535.0);
    if (drmModeCrtcSetGamma(drm_fd, o->crtc_id, size, lut, lut, lut))
        LOG("display: output %d: brightness: %s", o->n, strerror(errno));
    else if (o->brightness)
        LOG("display: output %d: brightness %+d", o->n, o->brightness);
    free(lut);
}

static void add_plane(drmModeAtomicReq *req, struct output *o, struct buf *b, int dx, int dy, int dw, int dh)
{
    uint32_t pl = o->plane_id;
    drmModeAtomicAddProperty(req, pl, o->pp.fb, b ? b->fb : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.crtc, b ? o->crtc_id : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sx, 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sy, 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sw, b ? (uint64_t)b->w << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sh, b ? (uint64_t)b->h << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.cx, dx);
    drmModeAtomicAddProperty(req, pl, o->pp.cy, dy);
    drmModeAtomicAddProperty(req, pl, o->pp.cw, dw);
    drmModeAtomicAddProperty(req, pl, o->pp.ch, dh);
    if (o->pp.rot && b)
        drmModeAtomicAddProperty(req, pl, o->pp.rot, o->rotation);
    /* YCbCr: HD video (NDI, H.264) uses the BT.709 colours, SD BT.601; the plane's default is 601. */
    if (o->pp.enc && b && (b->fmt == DRM_FORMAT_UYVY || b->fmt == DRM_FORMAT_NV16 || b->fmt == DRM_FORMAT_NV12))
        drmModeAtomicAddProperty(req, pl, o->pp.enc, b->h >= 720 ? o->enc_709 : o->enc_601);
}

/* The largest w x h rectangle of aspect ar (0 = the whole screen) centred on output o. */
static void fit_rect(const struct output *o, double ar, int *x, int *y, int *w, int *h)
{
    int dw = o->W, dh = o->H;
    if (ar > 0) {
        dh = (int)(o->W / ar + 0.5);
        if (dh > o->H) {
            dh = o->H;
            dw = (int)(o->H * ar + 0.5);
        }
    }
    *x = (o->W - dw) / 2;
    *y = (o->H - dh) / 2;
    *w = dw;
    *h = dh;
}

/* Main thread: what the next commit puts on the overlay plane, and claim it (ov_next, ov_touched): the newest
 * overlay picture over video (show), else nothing. Returns false if the plane stays as it is. */
static bool ov_pick(struct output *o, bool show)
{
    o->ov_touched = false;
    if (!o->ov_plane)
        return false;
    pthread_mutex_lock(&o->lock);
    show = show && o->ov_on && !o->ov_want_realloc && !o->ov_broken && !__atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED);
    int idx = -1;
    if (show && o->ov_ready >= 0) {
        idx = o->ov_ready;
        o->ov_ready = -1;
        o->ovstate[idx] = B_QUEUED;
        o->ov_queued = idx;
    } else if (show) {
        idx = o->ov_scanout; /* nothing newer: the same picture stays */
    }
    pthread_mutex_unlock(&o->lock);
    if (idx == o->ov_scanout)
        return false;
    o->ov_next = idx;
    o->ov_touched = true;
    return true;
}

/* The overlay plane's part of a commit (ov_pick said what). */
static void ov_add(drmModeAtomicReq *req, struct output *o)
{
    uint32_t pl = o->ov_plane;
    struct buf *b = o->ov_next >= 0 ? &o->ov[o->ov_next] : NULL;
    int x = 0, y = 0, w = 0, h = 0;
    if (b)
        fit_rect(o, o->ovaspect[o->ov_next], &x, &y, &w, &h);
    drmModeAtomicAddProperty(req, pl, o->op.fb, b ? b->fb : 0);
    drmModeAtomicAddProperty(req, pl, o->op.crtc, b ? o->crtc_id : 0);
    drmModeAtomicAddProperty(req, pl, o->op.sx, 0);
    drmModeAtomicAddProperty(req, pl, o->op.sy, 0);
    drmModeAtomicAddProperty(req, pl, o->op.sw, b ? (uint64_t)b->w << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->op.sh, b ? (uint64_t)b->h << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->op.cx, x);
    drmModeAtomicAddProperty(req, pl, o->op.cy, y);
    drmModeAtomicAddProperty(req, pl, o->op.cw, w);
    drmModeAtomicAddProperty(req, pl, o->op.ch, h);
    if (b && o->op.rot)
        drmModeAtomicAddProperty(req, pl, o->op.rot, o->rotation);
    if (b && o->op.blend && o->ov_coverage)
        drmModeAtomicAddProperty(req, pl, o->op.blend, o->ov_coverage);
    if (b && o->op.zpos)
        drmModeAtomicAddProperty(req, pl, o->op.zpos, o->ov_zpos);
}

/* Main thread: the commit that ov_pick claimed for failed: its picture waits for the next one. */
static void ov_unpick(struct output *o)
{
    if (!o->ov_touched)
        return;
    o->ov_touched = false;
    pthread_mutex_lock(&o->lock);
    int q = o->ov_queued;
    o->ov_queued = -1;
    if (q >= 0 && o->ovstate[q] == B_QUEUED) {
        if (o->ov_ready < 0) {
            o->ovstate[q] = B_READY;
            o->ov_ready = q;
        } else {
            o->ovstate[q] = B_FREE;
        }
    }
    pthread_mutex_unlock(&o->lock);
}

/* o->lock held, page flip: the overlay plane now shows ov_next. */
static void ov_flipped(struct output *o)
{
    if (!o->ov_touched)
        return;
    o->ov_touched = false;
    if (o->ov_scanout >= 0 && o->ov_scanout != o->ov_next && o->ovstate[o->ov_scanout] == B_SCANOUT)
        o->ovstate[o->ov_scanout] = B_FREE;
    o->ov_scanout = o->ov_next;
    if (o->ov_scanout >= 0)
        o->ovstate[o->ov_scanout] = B_SCANOUT;
    o->ov_queued = -1;
}

/* Main thread: the display refused the overlay plane's settings: no overlay on this output from now on. */
static void ov_refused(struct output *o)
{
    if (__atomic_load_n(&o->ov_broken, __ATOMIC_RELAXED)) { /* even switching it off: stop trying */
        pthread_mutex_lock(&o->lock);
        o->ov_scanout = -1;
        pthread_mutex_unlock(&o->lock);
        return;
    }
    LOG("overlay: output %d: the display refused the overlay plane (%s): overlay off", o->n, strerror(EINVAL));
    __atomic_store_n(&o->ov_broken, true, __ATOMIC_RELAXED); /* the next commit takes it off the screen */
}

/* Main thread: only the overlay plane changes (a new overlay picture over unchanged video, or it goes). */
static bool ov_commit(struct output *o, bool show)
{
    if (!ov_pick(o, show))
        return false;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    ov_add(req, o);
    int r = drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, o);
    drmModeAtomicFree(req);
    if (!r) {
        o->pending = P_OVERLAY;
        return true;
    }
    int err = errno;
    ov_unpick(o);
    if (err == EINVAL)
        ov_refused(o);
    else if (err != EBUSY && !o->commit_logged) {
        LOG("overlay: output %d: commit failed: %s", o->n, strerror(err));
        o->commit_logged = true;
    }
    return false;
}

/* Show buffer b on output o, letterboxed to aspect ar (0 = fill). Non-blocking, page-flip event. The overlay
 * goes with it: its newest picture over video, off over the splash. */
static bool commit_buf(struct output *o, struct buf *b, double ar, int kind)
{
    int dx, dy, dw, dh;
    fit_rect(o, ar, &dx, &dy, &dw, &dh);
    bool ov = ov_pick(o, kind == P_VIDEO || kind == P_EXT), ov_failed = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        add_plane(req, o, b, dx, dy, dw, dh);
        if (ov)
            ov_add(req, o);
        int r = drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, o);
        drmModeAtomicFree(req);
        if (!r) {
            o->pending = kind;
            if (ov_failed) /* fine without it: the overlay was what the display refused */
                ov_refused(o);
            return true;
        }
        if (errno == EINVAL && ov) { /* never let the overlay take the video down with it */
            ov_unpick(o);
            ov = false;
            ov_failed = true;
            continue;
        }
        if (errno == EINVAL && o->rotation != DRM_MODE_ROTATE_0) {
            if (!o->rot_logged)
                LOG("display: output %d: rotate %s / mirror %s not supported here, ignoring",
                    o->n, o->rot_s, o->mirror_s);
            o->rot_logged = true;
            o->rotation = DRM_MODE_ROTATE_0;
            continue;
        }
        if (errno != EBUSY && !o->commit_logged) {
            LOG("display: output %d: commit failed: %s", o->n, strerror(errno));
            o->commit_logged = true;
        }
        break;
    }
    if (ov)
        ov_unpick(o);
    return false;
}

/* The monitor's modes for the web UI, one "WxH@R" per line (preferred first, marked "*"), no duplicates. */
static void modes_publish(struct output *o, drmModeConnector *c)
{
    char buf[4096] = "\n", m[32], ms[32], path[64]; /* leading newline: entries are "\n...\n" for lookups */
    size_t len = 1;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < c->count_modes; i++) {
            drmModeModeInfo *mi = &c->modes[i];
            if ((mi->flags & DRM_MODE_FLAG_INTERLACE) || (!(mi->type & DRM_MODE_TYPE_PREFERRED)) != pass)
                continue;
            snprintf(m, sizeof m, "\n%dx%d@%d\n", mi->hdisplay, mi->vdisplay, mi->vrefresh);
            snprintf(ms, sizeof ms, "\n%dx%d@%d*\n", mi->hdisplay, mi->vdisplay, mi->vrefresh);
            if (!strstr(buf, m) && !strstr(buf, ms) && len + strlen(ms) < sizeof buf)
                len += snprintf(buf + len, sizeof buf - len, "%s", (pass ? m : ms) + 1);
        }
    snprintf(path, sizeof path, RUN_DIR "/out%d.modes", o->n);
    write_file_atomic(path, buf + 1);
}

static bool pick_mode(struct output *o, drmModeConnector *c, drmModeModeInfo *out)
{
    int w = 0, h = 0, r = 0;
    const char *want = o->mode_failed ? "" : ocfg(o->n, "MODE", "");
    if (*want && sscanf(want, "%dx%d@%d", &w, &h, &r) >= 2) {
        for (int i = 0; i < c->count_modes; i++) {
            drmModeModeInfo *m = &c->modes[i];
            if (m->hdisplay == w && m->vdisplay == h && !(m->flags & DRM_MODE_FLAG_INTERLACE) &&
                (!r || (int)m->vrefresh == r)) {
                *out = *m;
                return true;
            }
        }
        LOG("display: output %d: mode %s not offered by the monitor", o->n, want);
    }
    /* The monitor's preferred mode, unless it is bigger than 1080p (4K TVs often prefer
     * 4K30, which would halve the frame rate): then the best mode up to 1080p. */
    for (int i = 0; i < c->count_modes; i++)
        if ((c->modes[i].type & DRM_MODE_TYPE_PREFERRED) && c->modes[i].hdisplay <= 1920 &&
            c->modes[i].vdisplay <= 1080) {
            *out = c->modes[i];
            return true;
        }
    int best = -1;
    for (int i = 0; i < c->count_modes; i++) {
        drmModeModeInfo *m = &c->modes[i];
        if ((m->flags & DRM_MODE_FLAG_INTERLACE) || m->hdisplay > 1920 || m->vdisplay > 1080)
            continue;
        if (best < 0 || m->hdisplay * m->vdisplay > c->modes[best].hdisplay * c->modes[best].vdisplay ||
            (m->hdisplay * m->vdisplay == c->modes[best].hdisplay * c->modes[best].vdisplay &&
             m->vrefresh > c->modes[best].vrefresh))
            best = i;
    }
    if (best < 0 && c->count_modes > 0)
        best = 0;
    if (best < 0)
        return false;
    *out = c->modes[best];
    return true;
}

/* Identify: the first line very large, the others large, centred on a darkened band. */
static void draw_identify(struct output *o)
{
    char text[sizeof o->ident], *lines[6];
    int n = 0;
    snprintf(text, sizeof text, "%s", o->ident);
    for (char *p = strtok(text, "\n"); p && n < 6; p = strtok(NULL, "\n"))
        lines[n++] = p;
    if (!n)
        return;
    int big = o->H / 7, small = o->H / 18, gap = small / 2;
    int total = big + (n - 1) * (small + gap) + gap * 2;
    int top = (o->H - total) / 2;
    for (int y = top - gap; y < top + total + gap && y < o->H; y++)
        for (int x = 0; y >= 0 && x < o->W; x++) {
            uint32_t *d = &o->comp[(size_t)y * o->W + x];
            *d = (*d >> 2) & 0x3F3F3F; /* a quarter of the brightness */
        }
    int base = top + gap;
    for (int i = 0; i < n; i++) {
        int px = i ? small : big;
        FT_Set_Pixel_Sizes(face, 0, px);
        base += i ? small + gap : big;
        int w = text_width(lines[i]);
        int x = (o->W - w) / 2;
        draw_text(o->comp, o->W, o->H, x + px / 24 + 1, base + px / 24 + 1, lines[i], 0x000000);
        draw_text(o->comp, o->W, o->H, x, base, lines[i], i ? 0xE0E0E0 : 0x2BB3A3);
    }
}

static void splash_update_text(struct output *o, const char *ip, bool force)
{
    char msg[192];
    pthread_mutex_lock(&o->lock);
    snprintf(msg, sizeof msg, "%s", o->splash_msg);
    int hold = o->hold;
    pthread_mutex_unlock(&o->lock);
    if (o->identify)
        snprintf(msg, sizeof msg, "%s", "");
    if (!o->active || (!force && !strcmp(ip, o->shown_ip) && !strcmp(msg, o->shown_msg) && hold == o->shown_hold))
        return;
    snprintf(o->shown_ip, sizeof o->shown_ip, "%s", ip);
    snprintf(o->shown_msg, sizeof o->shown_msg, "%s", msg);
    o->shown_hold = hold;
    bool black = hold == HOLD_BLANK && !o->identify; /* the remote's Blank: the splash buffer is all black */
    if (black)
        memset(o->comp, 0, (size_t)o->W * o->H * 4);
    else
        memcpy(o->comp, o->base, (size_t)o->W * o->H * 4);

    if (font_ok && splash_info && !black) {
        /* Font size: the smaller of 2% of the screen height and 16pt. */
        int px = (int)lround(o->H * 0.02);
        if (px > FONT_PT_PX) px = FONT_PT_PX;
        if (px < 8) px = 8;
        FT_Set_Pixel_Sizes(face, 0, px);
        int margin = px;
        int base = o->H - margin + (int)(face->size->metrics.descender >> 6);
        int shadow = px >= 16 ? 2 : 1;
        char left[96], right[96];
        snprintf(left, sizeof left, "IP: %s", ip);
        snprintf(right, sizeof right, "Serial: %s", serial);
        int rx = o->W - margin - text_width(right);
        draw_text(o->comp, o->W, o->H, margin + shadow, base + shadow, left, 0x000000);
        draw_text(o->comp, o->W, o->H, rx + shadow, base + shadow, right, 0x000000);
        draw_text(o->comp, o->W, o->H, margin, base, left, 0xD0D0D0);
        draw_text(o->comp, o->W, o->H, rx, base, right, 0xD0D0D0);
        if (*msg) {
            /* Status centred one line above, so it never runs into the IP or serial. */
            int line = (int)(face->size->metrics.height >> 6);
            int mx = (o->W - text_width(msg)) / 2;
            if (mx < margin)
                mx = margin;
            draw_text(o->comp, o->W, o->H, mx + shadow, base - line + shadow, msg, 0x000000);
            draw_text(o->comp, o->W, o->H, mx, base - line, msg, 0xD0D0D0);
        }
    }
    if (font_ok && o->identify)
        draw_identify(o);
    for (int y = 0; y < o->H; y++)
        memcpy(o->splash.map + (size_t)y * o->splash.pitch, o->comp + (size_t)y * o->W, (size_t)o->W * 4);
}

/* Free the video buffers. Caller holds o->lock and has made sure none is on screen. */
static void pool_free(struct output *o)
{
    share_forget(o);
    for (int b = 0; b < NBUF; b++) {
        buf_destroy(&o->vid[b]);
        o->vstate[b] = B_NONE;
    }
    o->pw = o->ph = 0;
    o->pfmt = 0;
    o->ready = o->ready2 = o->queued = o->scanout = o->last_video = -1;
}

/* The overlay plane off, in a commit that switches the output off. */
static void ov_off(drmModeAtomicReq *req, struct output *o)
{
    if (!o->ov_plane)
        return;
    drmModeAtomicAddProperty(req, o->ov_plane, o->op.fb, 0);
    drmModeAtomicAddProperty(req, o->ov_plane, o->op.crtc, 0);
}

static void output_disable(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->usable = false;
    pthread_mutex_unlock(&o->lock);
    /* Let a receiver (or the preview) finish with a frame before its buffer goes away. */
    for (int tries = 0; tries < 100; tries++) {
        bool writing = o->thumb_reading;
        pthread_mutex_lock(&o->lock);
        for (int b = 0; b < NBUF; b++)
            writing |= o->vstate[b] == B_WRITING;
        for (int b = 0; b < OV_NBUF; b++)
            writing |= o->ovstate[b] == B_WRITING;
        pthread_mutex_unlock(&o->lock);
        if (!writing)
            break;
        usleep(10000);
    }
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    add_plane(req, o, NULL, 0, 0, 0, 0);
    ov_off(req, o);
    drmModeAtomicAddProperty(req, o->conn_id, o->p_conn_crtc, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_active, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_mode, 0);
    if (drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL))
        LOG("display: output %d: disable failed: %s", o->n, strerror(errno));
    drmModeAtomicFree(req);
    pthread_mutex_lock(&o->lock);
    pool_free(o);
    o->want_realloc = false;
    for (int b = 0; b < OV_NBUF; b++) {
        buf_destroy(&o->ov[b]);
        o->ovstate[b] = B_NONE;
    }
    o->ov_ready = o->ov_queued = o->ov_scanout = o->ov_next = -1;
    o->ov_pw = o->ov_ph = 0;
    o->ov_touched = false;
    pthread_mutex_unlock(&o->lock);
    buf_destroy(&o->splash);
    free(o->base);
    free(o->comp);
    o->base = o->comp = NULL;
    if (o->mode_blob)
        drmModeDestroyPropertyBlob(drm_fd, o->mode_blob);
    o->mode_blob = 0;
    o->active = false;
    o->pending = P_NONE;
    o->shown_ip[0] = 0;
}

/* Turn a disabled output's signal off (the kernel console may have lit it up at boot). */
static void output_off(struct output *o)
{
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    add_plane(req, o, NULL, 0, 0, 0, 0);
    ov_off(req, o);
    drmModeAtomicAddProperty(req, o->conn_id, o->p_conn_crtc, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_active, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_mode, 0);
    if (drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL))
        LOG("display: output %d: cannot switch off: %s", o->n, strerror(errno));
    else
        LOG("display: output %d (%s): disabled", o->n, o->conn_name);
    drmModeAtomicFree(req);
}

/* Mode-set a connected output and put the splash on it (blocking). */
static bool output_enable(struct output *o)
{
    drmModeConnector *c = drmModeGetConnector(drm_fd, o->conn_id); /* probes EDID */
    bool ok = false;
    if (!c || c->connection != DRM_MODE_CONNECTED)
        goto out;
    modes_publish(o, c);
    if (!pick_mode(o, c, &o->mode))
        goto out;
    o->W = o->mode.hdisplay;
    o->H = o->mode.vdisplay;
    if (drmModeCreatePropertyBlob(drm_fd, &o->mode, sizeof o->mode, &o->mode_blob))
        goto out;
    if (!buf_create(o->W, o->H, DRM_FORMAT_XRGB8888, &o->splash))
        goto out;
    o->base = malloc((size_t)o->W * o->H * 4);
    o->comp = malloc((size_t)o->W * o->H * 4);
    render_fit(o->base, o->W, o->H, &splash_img);
    o->active = true;
    char ip[64];
    read_ip(ip, sizeof ip);
    splash_update_text(o, ip, true);
    o->rotation = rotation_value(o);

    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, o->conn_id, o->p_conn_crtc, o->crtc_id);
        drmModeAtomicAddProperty(req, o->crtc_id, o->p_mode, o->mode_blob);
        drmModeAtomicAddProperty(req, o->crtc_id, o->p_active, 1);
        add_plane(req, o, &o->splash, 0, 0, o->W, o->H);
        ov_off(req, o);
        ok = !drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
        drmModeAtomicFree(req);
        if (!ok && o->rotation != DRM_MODE_ROTATE_0) {
            LOG("display: output %d: rotate %s / mirror %s not supported here, ignoring",
                o->n, o->rot_s, o->mirror_s);
            o->rotation = DRM_MODE_ROTATE_0;
        } else if (!ok) {
            break;
        }
    }
    if (!ok) {
        LOG("display: output %d: mode set %dx%d@%d failed: %s", o->n, o->W, o->H, o->mode.vrefresh, strerror(errno));
        if (!o->mode_failed && *ocfg(o->n, "MODE", "")) {
            LOG("display: output %d: falling back to the automatic mode", o->n);
            o->mode_failed = true; /* the next hotplug poll (1 s) retries without it */
        }
        o->active = false;
        buf_destroy(&o->splash);
        free(o->base);
        free(o->comp);
        o->base = o->comp = NULL;
        drmModeDestroyPropertyBlob(drm_fd, o->mode_blob);
        o->mode_blob = 0;
        goto out;
    }
    if (o->rotation != DRM_MODE_ROTATE_0)
        LOG("display: output %d: rotate %s, mirror %s", o->n, o->rot_s, o->mirror_s);
    LOG("display: output %d (%s): %dx%d@%d", o->n, o->conn_name, o->W, o->H, o->mode.vrefresh);
    set_brightness(o);
    pthread_mutex_lock(&o->lock);
    o->on_splash = true;
    o->want_splash = false;
    o->usable = true;
    pthread_mutex_unlock(&o->lock);
    o->splash_since = now_ms();
    o->pending = P_NONE;
    o->commit_logged = false;
out:
    drmModeFreeConnector(c);
    return ok;
}

static uint64_t clock_us(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* The display's refresh period, from the mode's timings (exact, unlike vrefresh). */
static double refresh_us(const struct output *o)
{
    return o->mode.clock && o->mode.htotal && o->mode.vtotal
               ? (double)o->mode.htotal * o->mode.vtotal * 1000.0 / o->mode.clock
               : 1e6 / 60;
}

#define PACE_MARGIN_US 4000.0 /* on top of the slowest recent frame */

/* An NDI frame's capture time: PiNDI senders put it in the timecode (100 ns UTC); other senders'
 * timecodes are not times, so then the time the frame was sent. */
static int64_t frame_pts(const NDIlib_video_frame_v2_t *v)
{
    int64_t d = v->timecode - v->timestamp;
    return v->timecode > 0 && d > -50000000 && d < 50000000 ? v->timecode : v->timestamp;
}

/* 100 ns UTC -> monotonic us (the realtime clock's offset now). */
static double pts_mono_us(int64_t pts)
{
    struct timespec rt, mt;
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &mt);
    double off = (double)(rt.tv_sec - mt.tv_sec) * 1e6 + (double)(rt.tv_nsec - mt.tv_nsec) / 1e3;
    return (double)pts / 10.0 - off;
}

/* o->lock held: frame idx just became ready to show - update the pacing delay. */
static void pace_note(struct output *o, int idx)
{
    if (!o->pacing || o->vsent[idx] == INT64_MAX)
        return;
    uint64_t now = clock_us(CLOCK_MONOTONIC);
    double pts = pts_mono_us(o->vsent[idx]), lag = (double)now - pts, per = refresh_us(o);
    if (!o->pace.on || fabs(pts - o->pace.last_pts) > 1e6 || lag < -1e6 || lag > 5e6) {
        o->pace.on = lag > -1e6 && lag < 5e6; /* a new stream, or the sender restarted */
        o->pace.lag_peak = lag;
        o->pace.delay = lag + PACE_MARGIN_US;
        o->pace.dev = 0;
        o->pace.center = true;
    } else {
        double gap = pts - o->pace.last_pts;
        if (!o->pace.gap_max || gap < o->pace.gap_min)
            o->pace.gap_min = gap;
        if (gap > o->pace.gap_max)
            o->pace.gap_max = gap;
        if (!o->pace.lag_max || lag < o->pace.lag_min)
            o->pace.lag_min = lag;
        if (lag > o->pace.lag_max)
            o->pace.lag_max = lag;
        /* Slowly forget a slow frame (2 ms/s), at once take a slower one. */
        o->pace.lag_peak -= (double)(now - o->pace.last_us) * 0.002;
        if (lag > o->pace.lag_peak)
            o->pace.lag_peak = lag;
    }
    o->pace.last_pts = pts;
    o->pace.last_us = now;
    double need = o->pace.lag_peak + PACE_MARGIN_US;
    if (need > o->pace.delay) { /* this frame was too slow for the delay */
        o->pace.delay = need;
        o->pace.center = true;
    } else if (need < o->pace.delay - per * 1.5) { /* a refresh to spare: one earlier, same position */
        o->pace.delay -= per;
        o->pace.moves++;
    }
    if (!o->pace.vbl_us)
        return;
    double x = (pts + o->pace.delay - (double)o->pace.vbl_us) / per;
    double d = x - floor(x) - 0.5; /* where this due time falls in its refresh: 0 = the middle */
    if (o->pace.center) {
        o->pace.dev = d;
    } else {
        double step = d - o->pace.dev;
        step -= floor(step + 0.5); /* the short way round (positions wrap at a refresh) */
        o->pace.dev += step * 0.05;
        o->pace.dev -= floor(o->pace.dev + 0.5);
    }
    if (o->pace.center || fabs(o->pace.dev) > 0.3) {
        o->pace.delay -= o->pace.dev * per;
        if (o->pace.delay < need)
            o->pace.delay += per;
        o->pace.dev = 0;
        o->pace.moves += !o->pace.center;
        o->pace.center = false;
    }
}

/* o->lock held: when frame idx should be on screen (monotonic us). */
static double pace_due(struct output *o, int idx)
{
    return pts_mono_us(o->vsent[idx]) + o->pace.delay;
}

/* A vblank without a flip (requested while a frame waits for its time). */
static void on_vblank(int fd, uint64_t seq, uint64_t ns, uint64_t data)
{
    (void)fd; (void)seq;
    struct output *o = (struct output *)(uintptr_t)data;
    pthread_mutex_lock(&o->lock);
    o->pace.vbl_us = ns / 1000;
    pthread_mutex_unlock(&o->lock);
    o->pace.vbl_wait = false;
}

/* A new video frame reached the screen at flip_us: count how long the one before it stayed up. */
static void cadence_add(struct output *o, uint64_t flip_us)
{
    if (o->cad.shown_us) {
        long k = lrint((double)(flip_us - o->cad.shown_us) / refresh_us(o));
        k = k < 1 ? 1 : k > 4 ? 4 : k;
        o->cad.hist[k]++;
        o->cad.log_hist[k]++;
    }
    o->cad.shown_us = flip_us;
}

/* A video frame reached the screen at flip_us (monotonic, from the vblank event). */
static void latency_add(struct output *o, int64_t sent, uint64_t recv_us, uint64_t flip_us)
{
    if (!o->lat.n && !o->lat.tot_n) {
        o->lat.pi_min = o->lat.tot_min = 1e9;
        o->lat.pi_max = o->lat.tot_max = -1e9;
    }
    double pi = (double)(int64_t)(flip_us - recv_us) / 1000.0;
    o->lat.pi_sum += pi;
    o->lat.pi_min = fmin(o->lat.pi_min, pi);
    o->lat.pi_max = fmax(o->lat.pi_max, pi);
    o->lat.n++;
    if (sent != INT64_MAX) {
        /* Sender time is UTC: move the flip time from the monotonic to the realtime clock. */
        int64_t offset_us = (int64_t)clock_us(CLOCK_REALTIME) - (int64_t)clock_us(CLOCK_MONOTONIC);
        double tot = ((double)((int64_t)flip_us + offset_us) * 10.0 - (double)sent) / 10000.0;
        o->lat.tot_sum += tot;
        o->lat.tot_min = fmin(o->lat.tot_min, tot);
        o->lat.tot_max = fmax(o->lat.tot_max, tot);
        o->lat.tot_n++;
    }
}

/* Every 5 s: write the averages for the web UI (empty file when no video is shown). */
static void latency_publish(struct output *o, uint64_t now)
{
    if (now - o->lat.since < 5000)
        return;
    char path[64], buf[384] = "";
    snprintf(path, sizeof path, RUN_DIR "/out%d.latency", o->n);
    if (o->lat.n)
        snprintf(buf, sizeof buf, "pi_avg=%.1f\npi_min=%.1f\npi_max=%.1f\n", o->lat.pi_sum / o->lat.n,
                 o->lat.pi_min, o->lat.pi_max);
    if (o->lat.tot_n)
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "total_avg=%.1f\ntotal_min=%.1f\ntotal_max=%.1f\n",
                 o->lat.tot_sum / o->lat.tot_n, o->lat.tot_min, o->lat.tot_max);
    if (o->lat.n)
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "frames=%d\n", o->lat.n);
    if (o->lat.n && o->lat.since) /* new video frames that reached the screen per second */
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "fps=%.2f\n",
                 o->lat.n * 1000.0 / (double)(now - o->lat.since));
    uint32_t *h = o->cad.hist;
    if (h[1] + h[2] + h[3] + h[4]) /* frames on screen for 1, 2, 3, 4+ refreshes */
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "cadence=%u %u %u %u\nrefresh=%.3f\n", h[1], h[2],
                 h[3], h[4], 1e6 / refresh_us(o));
    write_file_atomic(path, buf);
    memset(&o->lat, 0, sizeof o->lat);
    memset(o->cad.hist, 0, sizeof o->cad.hist);
    o->lat.since = now;
    h = o->cad.log_hist;
    if (!o->cad.log_since)
        o->cad.log_since = now;
    if (now - o->cad.log_since >= 60000) {
        if (h[1] + h[2] + h[3] + h[4])
            LOG("video: output %d: frames on screen for 1/2/3/4+ refreshes: %u/%u/%u/%u (%.3f Hz)%s", o->n, h[1],
                h[2], h[3], h[4], 1e6 / refresh_us(o), o->pacing ? "" : ", pacing off");
        if (o->pacing && o->pace.on) {
            pthread_mutex_lock(&o->lock);
            LOG("video: output %d: pacing: on screen %.0f ms after capture, %u refreshes waited, %u frames late, "
                "%u delay moves", o->n, o->pace.delay / 1000, o->pace.held, o->pace.late, o->pace.moves);
            LOG("video: output %d: pacing: capture times %.1f-%.1f ms apart, ready %.0f-%.0f ms after capture, "
                "%u dropped (queue full)", o->n, o->pace.gap_min / 1000, o->pace.gap_max / 1000,
                o->pace.lag_min / 1000, o->pace.lag_max / 1000, o->pace.full);
            o->pace.held = o->pace.late = o->pace.moves = o->pace.full = 0;
            o->pace.gap_min = o->pace.gap_max = o->pace.lag_min = o->pace.lag_max = 0;
            pthread_mutex_unlock(&o->lock);
        }
        memset(o->cad.log_hist, 0, sizeof o->cad.log_hist);
        o->cad.log_since = now;
    }
}

static void on_flip(int fd, unsigned seq, unsigned sec, unsigned usec, unsigned crtc, void *data)
{
    (void)fd; (void)seq; (void)crtc;
    struct output *o = data;
    uint64_t flip_us = (uint64_t)sec * 1000000 + usec;
    pthread_mutex_lock(&o->lock);
    o->pace.vbl_us = flip_us;
    ov_flipped(o);
    if (o->pending == P_OVERLAY) { /* only the overlay changed: the video plane shows what it showed */
        pthread_mutex_unlock(&o->lock);
        o->pending = P_NONE;
        return;
    }
    /* Whatever is on screen now replaces a leader's buffer shown before. */
    pthread_mutex_lock(&share_mu);
    ext_release(o->ext_scanout_of, o->ext_scanout);
    o->ext_scanout = -1;
    o->ext_scanout_of = NULL;
    if (o->pending == P_EXT) {
        o->ext_scanout = o->ext_queued;
        o->ext_scanout_of = o->ext_queued_of;
        o->ext_queued = -1;
        o->ext_queued_of = NULL;
    } else {
        ext_release(o->ext_queued_of, o->ext_queued); /* a commit that didn't show it */
        o->ext_queued = -1;
        o->ext_queued_of = NULL;
    }
    struct output *L = o->ext_scanout_of;
    int li = o->ext_scanout;
    pthread_mutex_unlock(&share_mu);
    if (o->pending == P_VIDEO || o->pending == P_EXT) {
        if (o->scanout >= 0)
            o->vstate[o->scanout] = B_FREE;
        o->scanout = o->pending == P_VIDEO ? o->queued : -1;
        if (o->scanout >= 0) {
            o->last_video = o->scanout;
            o->vstate[o->scanout] = B_SCANOUT;
            latency_add(o, o->vsent[o->scanout], o->vrecv[o->scanout], flip_us);
            cadence_add(o, flip_us);
        } else if (L) { /* the leader's buffer is held for us (vuse): its times stay put */
            latency_add(o, L->vsent[li], L->vrecv[li], flip_us);
            cadence_add(o, flip_us);
        }
        o->queued = -1;
        o->on_splash = false;
        o->splash_since = 0;
    } else if (o->pending == P_SPLASH) {
        if (!o->on_splash)
            o->splash_since = now_ms();
        if (o->scanout >= 0)
            o->vstate[o->scanout] = B_FREE;
        o->scanout = -1;
        o->on_splash = true;
        o->cad.shown_us = 0;
    }
    pthread_mutex_unlock(&o->lock);
    o->pending = P_NONE;
}

static void ov_realloc(struct output *o);

/* Main thread: push the next thing to the screen if the output is idle. */
static void output_service(struct output *o)
{
    if (!o->active || o->pending != P_NONE)
        return;
    pthread_mutex_lock(&o->lock);

    if (o->want_realloc) {
        bool writing = o->thumb_reading;
        for (int b = 0; b < NBUF; b++)
            writing |= o->vstate[b] == B_WRITING;
        pthread_mutex_lock(&share_mu);
        for (int b = 0; b < NBUF; b++)
            if (o->vuse[b]) { /* shown by other outputs: they put their splash up first */
                writing = true;
                o->share_flush = true;
            }
        pthread_mutex_unlock(&share_mu);
        if (!o->on_splash) {
            pthread_mutex_unlock(&o->lock);
            commit_buf(o, &o->splash, 0, P_SPLASH); /* get the old buffers off screen first */
            return;
        }
        if (writing) {
            pthread_mutex_unlock(&o->lock);
            return;
        }
        pool_free(o);
        o->pw = o->ww;
        o->ph = o->wh;
        o->pfmt = o->wfmt;
        o->want_realloc = false;
        int ok = 0;
        for (int b = 0; b < NBUF; b++)
            if (buf_create(o->pw, o->ph, o->pfmt, &o->vid[b])) {
                o->vstate[b] = B_FREE;
                ok++;
            }
        o->cant_display = ok < 2; /* one buffer would freeze on the first frame: treat as failure */
        if (o->cant_display) {
            LOG("video: output %d: cannot display %dx%d (not enough video memory) - try receive quality "
                "\"low-bandwidth preview\"", o->n, o->pw, o->ph);
            int w = o->pw, h = o->ph;
            uint32_t f = o->pfmt;
            pool_free(o);
            o->pw = w; /* remembered, so frames of this size are refused instead of retried */
            o->ph = h;
            o->pfmt = f;
        } else {
            LOG("video: output %d: %dx%d %.4s", o->n, o->pw, o->ph, (const char *)&o->pfmt);
        }
        pthread_mutex_unlock(&o->lock);
        return;
    }

    if (o->identify || o->hold) { /* Identify, or the remote's Blank / Splash: the splash buffer, no video */
        ready_clear(o);
        bool show = !o->on_splash;
        pthread_mutex_unlock(&o->lock);
        if (show)
            commit_buf(o, &o->splash, 0, P_SPLASH);
        return;
    }

    /* After identifying: put the last picture back if the source sends nothing new (screen
     * captures only send on change). Its buffer is untouched while it is still free. */
    if (o->restore_video) {
        o->restore_video = false;
        int idx = o->last_video;
        if (o->ready < 0 && idx >= 0 && o->vstate[idx] == B_FREE && !o->want_splash) {
            o->vstate[idx] = B_READY;
            o->ready = idx;
        }
    }

    /* A frame of the receiver this output follows (or a flush: its buffers are needed back). */
    pthread_mutex_lock(&share_mu);
    struct output *L = o->ext_ready_of;
    int li = o->ext_ready;
    bool flush = (o->ext_scanout_of && o->ext_scanout_of->share_flush) ||
                 (o->ext_ready_of && o->ext_ready_of->share_flush);
    if (flush) {
        ext_clear_ready(o);
        L = NULL;
    } else if (L && o->ready < 0 && !o->identify && !o->hold) {
        if (o->ext_ready2 < 0) {
            o->backlog = 0;
        } else if (++o->backlog >= BACKLOG_DROP) { /* a standing backlog: skip a frame to lose it */
            ext_release(L, li);
            L = o->ext_ready2_of;
            li = o->ext_ready2;
            o->ext_ready2 = -1;
            o->ext_ready2_of = NULL;
            o->backlog = 0;
        }
        o->ext_queued = li;
        o->ext_queued_of = L;
        o->ext_ready = o->ext_ready2;
        o->ext_ready_of = o->ext_ready2_of;
        o->ext_ready2 = -1;
        o->ext_ready2_of = NULL;
    } else {
        L = NULL;
    }
    pthread_mutex_unlock(&share_mu);
    if (flush && !o->on_splash) {
        pthread_mutex_unlock(&o->lock);
        commit_buf(o, &o->splash, 0, P_SPLASH);
        return;
    }
    if (L) {
        o->want_splash = false;
        pthread_mutex_unlock(&o->lock);
        pthread_mutex_lock(&L->lock); /* aspect: written before the frame was published */
        double ar = L->vaspect[li];
        pthread_mutex_unlock(&L->lock);
        if (!commit_buf(o, &L->vid[li], ar, P_EXT)) {
            pthread_mutex_lock(&share_mu);
            ext_release(o->ext_queued_of, o->ext_queued);
            o->ext_queued = -1;
            o->ext_queued_of = NULL;
            pthread_mutex_unlock(&share_mu);
        }
        return;
    }

    if (o->ready >= 0 && o->pacing && o->pace.on && o->pace.vbl_us && o->vsent[o->ready] != INT64_MAX) {
        double per = refresh_us(o), now = (double)clock_us(CLOCK_MONOTONIC);
        double next = (double)o->pace.vbl_us + per * (floor((now - (double)o->pace.vbl_us) / per) + 1);
        if (o->ready2 >= 0 && pace_due(o, o->ready2) <= next) { /* both due: the older one is late */
            o->vstate[o->ready] = B_FREE;
            o->ready = o->ready2;
            o->ready2 = -1;
            o->pace.late++;
        }
        if (pace_due(o, o->ready) > next) { /* not yet: look again at the next refresh */
            o->pace.held++;
            pthread_mutex_unlock(&o->lock);
            if (!o->pace.vbl_wait) {
                if (drmCrtcQueueSequence(drm_fd, o->crtc_id,
                                         DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS, 1, NULL,
                                         (uint64_t)(uintptr_t)o) == 0) {
                    o->pace.vbl_wait = true;
                } else {
                    LOG("video: output %d: no vblank events (%s): frame pacing off", o->n, strerror(errno));
                    o->pacing = false;
                }
            }
            return;
        }
    }
    if (o->ready >= 0) {
        if (o->ready2 < 0 || (o->pacing && o->pace.on)) {
            o->backlog = 0;
        } else if (++o->backlog >= BACKLOG_DROP) { /* a standing backlog: skip a frame to lose it */
            o->vstate[o->ready] = B_FREE;
            o->ready = o->ready2;
            o->ready2 = -1;
            o->backlog = 0;
        }
        int idx = o->ready;
        double ar = o->vaspect[idx];
        o->ready = o->ready2;
        o->ready2 = -1;
        o->vstate[idx] = B_QUEUED;
        o->queued = idx;
        pthread_mutex_unlock(&o->lock);
        if (!commit_buf(o, &o->vid[idx], ar, P_VIDEO)) {
            pthread_mutex_lock(&o->lock);
            if (o->vstate[idx] == B_QUEUED)
                o->vstate[idx] = B_FREE;
            o->queued = -1;
            pthread_mutex_unlock(&o->lock);
        }
        return;
    }

    if (o->want_splash && !o->on_splash) {
        pthread_mutex_unlock(&o->lock);
        commit_buf(o, &o->splash, 0, P_SPLASH);
        return;
    }

    /* The overlay on its own: a new picture over unchanged video (senders of graphics send on change only),
     * or off (its stream went, its size changed). A new pool once its pictures are off the screen. */
    if (o->ov_plane) {
        if (o->ov_want_realloc && o->ov_scanout < 0 && o->ov_queued < 0)
            ov_realloc(o);
        bool want = !o->on_splash && o->ov_on && !o->ov_want_realloc && !o->ov_broken &&
                    !__atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED);
        if ((want && o->ov_ready >= 0) || (!want && o->ov_scanout >= 0)) {
            pthread_mutex_unlock(&o->lock);
            ov_commit(o, !o->on_splash);
            return;
        }
    }
    pthread_mutex_unlock(&o->lock);
}

/* o->lock held, overlay off the screen: buffers for the overlay receiver's picture size. */
static void ov_realloc(struct output *o)
{
    for (int b = 0; b < OV_NBUF; b++)
        if (o->ovstate[b] == B_WRITING)
            return; /* the receiver finishes its picture first */
    for (int b = 0; b < OV_NBUF; b++) {
        buf_destroy(&o->ov[b]);
        o->ovstate[b] = B_NONE;
    }
    o->ov_ready = o->ov_queued = o->ov_scanout = -1;
    o->ov_pw = o->ov_ph = 0;
    o->ov_want_realloc = false;
    if (!o->ov_ww || !o->ov_wh)
        return;
    int ok = 0;
    for (int b = 0; b < OV_NBUF; b++)
        if (buf_create(o->ov_ww, o->ov_wh, DRM_FORMAT_ARGB8888, &o->ov[b])) {
            o->ovstate[b] = B_FREE;
            ok++;
        }
    if (ok < 2) {
        LOG("overlay: output %d: cannot display %dx%d (not enough video memory)", o->n, o->ov_ww, o->ov_wh);
        for (int b = 0; b < OV_NBUF; b++) {
            buf_destroy(&o->ov[b]);
            o->ovstate[b] = B_NONE;
        }
        __atomic_store_n(&o->ov_broken, true, __ATOMIC_RELAXED);
        return;
    }
    o->ov_pw = o->ov_ww;
    o->ov_ph = o->ov_wh;
    LOG("overlay: output %d: %dx%d with alpha", o->n, o->ov_pw, o->ov_ph);
}

/* Receiver thread: a free video buffer of w x h fmt to write a frame into (state B_WRITING), or -1:
 * none free (drop the frame), a new buffer pool was requested, or no display. *too_big: frames
 * of this size can't be shown (not enough video memory). */
static int frame_begin(struct output *o, int w, int h, uint32_t fmt, bool *too_big)
{
    *too_big = false;
    pthread_mutex_lock(&o->lock);
    if (!o->usable) {
        pthread_mutex_unlock(&o->lock);
        return -1;
    }
    if (o->cant_display && o->pw == w && o->ph == h && o->pfmt == fmt) {
        pthread_mutex_unlock(&o->lock);
        *too_big = true;
        return -1;
    }
    if (o->pw != w || o->ph != h || o->pfmt != fmt) {
        if (!o->want_realloc || o->ww != w || o->wh != h || o->wfmt != fmt) {
            o->ww = w;
            o->wh = h;
            o->wfmt = fmt;
            o->want_realloc = true;
            o->want_splash = false;
        }
        pthread_mutex_unlock(&o->lock);
        wake();
        return -1;
    }
    int idx = -1;
    pthread_mutex_lock(&share_mu); /* buffers other outputs show are not written to */
    for (int b = 0; b < NBUF && idx < 0; b++)
        if (o->vstate[b] == B_FREE && !o->vuse[b])
            idx = b;
    if (idx < 0 && o->ready2 >= 0 && !o->vuse[o->ready2]) { /* replace the newest not-yet-shown frame */
        idx = o->ready2;
        o->ready2 = -1;
    } else if (idx < 0 && o->ready >= 0 && o->ready2 < 0 && !o->vuse[o->ready]) {
        idx = o->ready;
        o->ready = -1;
    }
    pthread_mutex_unlock(&share_mu);
    if (idx >= 0) {
        o->vstate[idx] = B_WRITING;
        o->want_splash = false;
    }
    pthread_mutex_unlock(&o->lock);
    return idx;
}

/* The frame in buffer idx is complete: next on screen. sent: NDI timestamp (100 ns UTC) or INT64_MAX. */
static void frame_end(struct output *o, int idx, double aspect, int64_t sent, uint64_t recv_us)
{
    pthread_mutex_lock(&o->lock);
    if (o->vstate[idx] == B_WRITING) {
        ready_push(o, idx);
        o->vaspect[idx] = aspect;
        o->vsent[idx] = sent;
        o->vrecv[idx] = recv_us;
        pace_note(o, idx);
    }
    pthread_mutex_unlock(&o->lock);
    wake();
    share_publish(o, idx);
}

/* Receiver thread: hand a frame to the display. Drops it if no buffer is free. */
static bool post_frame(struct output *o, const NDIlib_video_frame_v2_t *v, uint64_t recv_us)
{
    uint32_t fmt;
    switch (v->FourCC) {
    case NDIlib_FourCC_video_type_UYVY:
    case NDIlib_FourCC_video_type_UYVA: /* alpha plane follows, ignored */
        fmt = o->has_uyvy ? DRM_FORMAT_UYVY : DRM_FORMAT_NV16; break;
    case NDIlib_FourCC_video_type_BGRA:
    case NDIlib_FourCC_video_type_BGRX:
        fmt = DRM_FORMAT_XRGB8888; break;
    case NDIlib_FourCC_video_type_RGBA:
    case NDIlib_FourCC_video_type_RGBX:
        fmt = DRM_FORMAT_XBGR8888; break;
    default:
        return true;
    }
    bool too_big;
    int idx = frame_begin(o, v->xres, v->yres, fmt, &too_big);
    if (idx < 0)
        return !too_big;
    struct buf *b = &o->vid[idx];
    for (int y = 0; y < v->yres; y++) {
        const uint8_t *src = v->p_data + (size_t)y * v->line_stride_in_bytes;
        uint8_t *dst = b->map + (size_t)y * b->pitch;
        if (fmt == DRM_FORMAT_NV16)
            uyvy_to_nv16(src, dst, b->map + b->uv_off + (size_t)y * b->pitch, v->xres);
        else
            memcpy(dst, src, (size_t)v->xres * (fmt == DRM_FORMAT_UYVY ? 2 : 4));
    }
    frame_end(o, idx, v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres,
              frame_pts(v), recv_us);
    return true;
}

/* U and V rows -> one interleaved CbCr row (NV16 / NV12). n = chroma samples. */
static void uv_interleave(const uint8_t *u, const uint8_t *v, uint8_t *d, int n)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 16 <= n; x += 16) {
        uint8x16x2_t p = { { vld1q_u8(u + x), vld1q_u8(v + x) } };
        vst2q_u8(d + x * 2, p);
    }
#endif
    for (; x < n; x++) {
        d[x * 2] = u[x];
        d[x * 2 + 1] = v[x];
    }
}

/* Planar 4:2:2 row -> UYVY row. */
static void yuv422p_to_uyvy(const uint8_t *y, const uint8_t *u, const uint8_t *v, uint8_t *d, int w)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 32 <= w; x += 32) {
        uint8x16x2_t yy = vld2q_u8(y + x);
        uint8x16x4_t p = { { vld1q_u8(u + x / 2), yy.val[0], vld1q_u8(v + x / 2), yy.val[1] } };
        vst4q_u8(d + x * 2, p);
    }
#endif
    for (; x + 2 <= w; x += 2) {
        d[x * 2] = u[x / 2];
        d[x * 2 + 1] = y[x];
        d[x * 2 + 2] = v[x / 2];
        d[x * 2 + 3] = y[x + 1];
    }
}

/* Receiver thread: a planar 4:2:2 or 4:2:0 picture (this device's own capture input, or software-decoded
 * H.264); ys, cs: bytes per luma and chroma row. False if this display can't show it. */
static bool post_planar(struct output *o, const uint8_t *y, const uint8_t *u, const uint8_t *v, int ys, int cs,
                        int w, int h, bool is420, int64_t sent, uint64_t recv_us)
{
    uint32_t fmt = is420 ? (o->has_nv12 ? DRM_FORMAT_NV12 : 0)
                         : (o->has_nv16 ? DRM_FORMAT_NV16 : o->has_uyvy ? DRM_FORMAT_UYVY : 0);
    if (!fmt)
        return false;
    bool too_big;
    int idx = frame_begin(o, w, h, fmt, &too_big);
    if (idx < 0)
        return !too_big;
    struct buf *b = &o->vid[idx];
    int cw = w / 2;
    for (int r = 0; r < h; r++) {
        const uint8_t *yr = y + (size_t)r * ys;
        uint8_t *dst = b->map + (size_t)r * b->pitch;
        if (fmt == DRM_FORMAT_UYVY) {
            yuv422p_to_uyvy(yr, u + (size_t)r * cs, v + (size_t)r * cs, dst, w);
            continue;
        }
        memcpy(dst, yr, (size_t)w);
        if (fmt == DRM_FORMAT_NV16)
            uv_interleave(u + (size_t)r * cs, v + (size_t)r * cs, b->map + b->uv_off + (size_t)r * b->pitch, cw);
        else if (!(r & 1))
            uv_interleave(u + (size_t)(r / 2) * cs, v + (size_t)(r / 2) * cs,
                          b->map + b->uv_off + (size_t)(r / 2) * b->pitch, cw);
    }
    frame_end(o, idx, (double)w / h, sent, recv_us);
    return true;
}

static void request_splash(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->want_splash = true;
    ready_clear(o);
    pthread_mutex_unlock(&o->lock);
    wake();
}

/* ------------------------------------------------------------------ hardware H.264 decoding */

/* The NDI library decodes NDI|HX in software on one core: a Pi 3 manages a few frames per second
 * at 1080p. The Pi 3/4 have a hardware H.264 decoder (bcm2835-codec, a V4L2 memory-to-memory
 * device). For H.264 streams the receiver asks NDI for the compressed frames and feeds them to it;
 * the decoder writes the pictures straight into the output's NV12 buffers (DMABUF), which are then
 * shown like any other frame. Buffer states: B_WRITING = queued in the decoder. */

#define HW_IN_BUFS 4
#define HW_IN_SIZE (2 << 20)

/* NDIlib_compressed_packet_t (Processing.NDI.Advanced.h): it precedes each compressed frame. */
struct ndi_packet {
    int32_t version; /* structure size: the frame data starts this many bytes in */
    uint32_t fourcc;
    int64_t pts, dts;
    uint64_t reserved;
    uint32_t flags; /* 1 = keyframe */
    uint32_t data_size, extra_data_size; /* extra data (SPS/PPS) follows the frame data */
};

struct hwdec {
    int fd;
    struct { uint8_t *map; size_t len; bool queued; } in[HW_IN_BUFS];
    bool cap_on;          /* capture queue set up with the output's buffers */
    bool want_cap;        /* the decoder knows the stream format: set the capture queue up */
    int cw, ch, vw, vh;   /* coded and visible size */
    int dmabuf[NBUF];
    bool need_key;        /* skip to the next keyframe (start, or after a dropped frame) */
    uint32_t seq;
    struct { int64_t sent; uint64_t recv; } meta[16];
    double aspect;
    uint64_t decoded, fed;
};

static char hw_dev[32]; /* the decoder's /dev/videoN, "" if there is none (set before the receivers start) */

/* The hardware decoder's device node into dev ("" if there is none). */
static void hwdec_scan(char *dev, size_t n)
{
    *dev = 0;
    for (int i = 0; i < 64 && !*dev; i++) {
        char path[64], name[64] = "";
        snprintf(path, sizeof path, "/sys/class/video4linux/video%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(name, sizeof name, f) && !strncmp(name, "bcm2835-codec-decode", 20))
            snprintf(dev, n, "/dev/video%d", i);
        fclose(f);
    }
}

static void hwdec_find(void)
{
    hwdec_scan(hw_dev, sizeof hw_dev);
    LOG("video: hardware H.264 decoder %s", *hw_dev ? hw_dev : "not available");
}

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do
        r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r;
}

/* Give the capture buffers back to the output (stream off returns them all). */
static void hwdec_cap_stop(struct output *o, struct hwdec *d)
{
    if (!d->cap_on)
        return;
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(d->fd, VIDIOC_STREAMOFF, &type);
    struct v4l2_requestbuffers rb = { .count = 0, .type = type, .memory = V4L2_MEMORY_DMABUF };
    xioctl(d->fd, VIDIOC_REQBUFS, &rb);
    pthread_mutex_lock(&o->lock);
    for (int b = 0; b < NBUF; b++)
        if (o->vstate[b] == B_WRITING)
            o->vstate[b] = B_FREE;
    pthread_mutex_unlock(&o->lock);
    for (int b = 0; b < NBUF; b++) {
        if (d->dmabuf[b] >= 0)
            close(d->dmabuf[b]);
        d->dmabuf[b] = -1;
    }
    d->cap_on = false;
}

static void hwdec_close(struct output *o, struct hwdec *d)
{
    if (d->fd < 0)
        return;
    hwdec_cap_stop(o, d);
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(d->fd, VIDIOC_STREAMOFF, &type);
    for (int i = 0; i < HW_IN_BUFS; i++)
        if (d->in[i].map)
            munmap(d->in[i].map, d->in[i].len);
    close(d->fd);
    LOG("video: output %d: hardware decoder closed (%llu of %llu frames decoded)", o->n,
        (unsigned long long)d->decoded, (unsigned long long)d->fed);
    memset(d, 0, sizeof *d);
    d->fd = -1;
}

/* dev: the decoder (hw_dev). w x h: the stream's size (NDI, or the SPS). */
static bool hwdec_open(struct output *o, struct hwdec *d, const char *dev, int w, int h)
{
    memset(d, 0, sizeof *d);
    for (int b = 0; b < NBUF; b++)
        d->dmabuf[b] = -1;
    d->need_key = true;
    d->fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (d->fd < 0) {
        LOG("video: output %d: cannot open %s: %s", o->n, dev, strerror(errno));
        return false;
    }
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
    f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    f.fmt.pix_mp.width = w;
    f.fmt.pix_mp.height = h;
    f.fmt.pix_mp.num_planes = 1;
    f.fmt.pix_mp.plane_fmt[0].sizeimage = HW_IN_SIZE;
    struct v4l2_requestbuffers rb = { .count = HW_IN_BUFS, .type = f.type, .memory = V4L2_MEMORY_MMAP };
    struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
    if (xioctl(d->fd, VIDIOC_S_FMT, &f) || xioctl(d->fd, VIDIOC_REQBUFS, &rb) || rb.count < 1 ||
        xioctl(d->fd, VIDIOC_SUBSCRIBE_EVENT, &sub))
        goto fail;
    for (uint32_t i = 0; i < rb.count && i < HW_IN_BUFS; i++) {
        struct v4l2_plane pl = { 0 };
        struct v4l2_buffer b = { .index = i, .type = f.type, .memory = V4L2_MEMORY_MMAP, .m.planes = &pl,
                                 .length = 1 };
        if (xioctl(d->fd, VIDIOC_QUERYBUF, &b))
            goto fail;
        d->in[i].len = pl.length;
        d->in[i].map = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, pl.m.mem_offset);
        if (d->in[i].map == MAP_FAILED) {
            d->in[i].map = NULL;
            goto fail;
        }
    }
    int type = f.type;
    if (xioctl(d->fd, VIDIOC_STREAMON, &type))
        goto fail;
    /* The size is known: set the capture side up now. The decoder reports a format change
     * (source change event) only if the stream turns out different. */
    d->vw = d->cw = w;
    d->vh = h;
    d->ch = nv12_rows(h);
    d->want_cap = true;
    LOG("video: output %d: hardware H.264 decoding (%s)", o->n, dev);
    return true;
fail:
    LOG("video: output %d: hardware decoder setup failed: %s", o->n, strerror(errno));
    hwdec_close(o, d);
    return false;
}

/* The decoder found the stream's size: get NV12 buffers of that size from the main thread, then
 * hand them to the decoder. Returns false while still waiting for the buffers. */
static bool hwdec_cap_start(struct output *o, struct hwdec *d)
{
    pthread_mutex_lock(&o->lock);
    bool fits = o->usable && !o->want_realloc && o->pfmt == DRM_FORMAT_NV12 && o->pw == d->vw && o->ph == d->vh;
    bool idle = fits;
    for (int b = 0; b < NBUF && fits; b++)
        idle &= o->vstate[b] == B_FREE || o->vstate[b] == B_SCANOUT || o->vstate[b] == B_QUEUED ||
                o->vstate[b] == B_READY;
    if (!fits && o->usable && !o->cant_display &&
        (!o->want_realloc || o->ww != d->vw || o->wh != d->vh || o->wfmt != DRM_FORMAT_NV12)) {
        o->ww = d->vw;
        o->wh = d->vh;
        o->wfmt = DRM_FORMAT_NV12;
        o->want_realloc = true;
        o->want_splash = false;
    }
    uint32_t pitch = o->vid[0].pitch;
    uint64_t size = o->vid[0].size;
    uint32_t handle[NBUF];
    for (int b = 0; b < NBUF; b++)
        handle[b] = o->vid[b].handle;
    pthread_mutex_unlock(&o->lock);
    if (!fits) {
        wake();
        return false;
    }
    if (!idle)
        return false;

    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
    f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    f.fmt.pix_mp.width = d->cw;
    f.fmt.pix_mp.height = d->ch;
    f.fmt.pix_mp.num_planes = 1;
    f.fmt.pix_mp.plane_fmt[0].bytesperline = pitch;
    if (xioctl(d->fd, VIDIOC_S_FMT, &f)) {
        LOG("video: output %d: decoder capture format: %s", o->n, strerror(errno));
        return false;
    }
    if (f.fmt.pix_mp.plane_fmt[0].bytesperline != pitch || f.fmt.pix_mp.plane_fmt[0].sizeimage > size ||
        f.fmt.pix_mp.height != (uint32_t)nv12_rows(d->vh)) {
        LOG("video: output %d: decoder wants %ux%u, %u bytes per line, %u bytes; display buffers have %u, %llu",
            o->n, f.fmt.pix_mp.width, f.fmt.pix_mp.height, f.fmt.pix_mp.plane_fmt[0].bytesperline,
            f.fmt.pix_mp.plane_fmt[0].sizeimage, pitch, (unsigned long long)size);
        return false;
    }
    struct v4l2_requestbuffers rb = { .count = NBUF, .type = f.type, .memory = V4L2_MEMORY_DMABUF };
    if (xioctl(d->fd, VIDIOC_REQBUFS, &rb) || rb.count < NBUF) {
        LOG("video: output %d: decoder buffers: %s", o->n, strerror(errno));
        return false;
    }
    for (int b = 0; b < NBUF; b++)
        if (drmPrimeHandleToFD(drm_fd, handle[b], DRM_CLOEXEC | DRM_RDWR, &d->dmabuf[b])) {
            LOG("video: output %d: cannot export display buffer: %s", o->n, strerror(errno));
            d->cap_on = true; /* so that stop cleans up */
            hwdec_cap_stop(o, d);
            return false;
        }
    int type = f.type;
    if (xioctl(d->fd, VIDIOC_STREAMON, &type)) {
        LOG("video: output %d: decoder start: %s", o->n, strerror(errno));
        d->cap_on = true;
        hwdec_cap_stop(o, d);
        return false;
    }
    d->cap_on = true;
    d->want_cap = false;
    LOG("video: output %d: decoding %dx%d into the display buffers", o->n, d->vw, d->vh);
    return true;
}

/* Queue every free display buffer to the decoder. */
static void hwdec_refill(struct output *o, struct hwdec *d)
{
    if (!d->cap_on)
        return;
    for (int b = 0; b < NBUF; b++) {
        pthread_mutex_lock(&o->lock);
        pthread_mutex_lock(&share_mu);
        bool take = o->vstate[b] == B_FREE && b != o->last_video && !o->vuse[b];
        pthread_mutex_unlock(&share_mu);
        if (take)
            o->vstate[b] = B_WRITING;
        pthread_mutex_unlock(&o->lock);
        if (!take)
            continue;
        struct v4l2_plane pl = { .m.fd = d->dmabuf[b], .length = (uint32_t)o->vid[b].size };
        struct v4l2_buffer vb = { .index = b, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                                  .memory = V4L2_MEMORY_DMABUF, .m.planes = &pl, .length = 1 };
        if (xioctl(d->fd, VIDIOC_QBUF, &vb)) {
            pthread_mutex_lock(&o->lock);
            o->vstate[b] = B_FREE;
            pthread_mutex_unlock(&o->lock);
        }
    }
}

/* Events, finished input buffers and decoded pictures; waits up to wait_ms for a picture. */
static void hwdec_poll(struct output *o, struct hwdec *d, int wait_ms)
{
    uint64_t until = now_ms() + wait_ms;
    for (;;) {
        struct v4l2_event ev;
        while (!xioctl(d->fd, VIDIOC_DQEVENT, &ev))
            if (ev.type == V4L2_EVENT_SOURCE_CHANGE) {
                struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
                struct v4l2_selection sel = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
                if (xioctl(d->fd, VIDIOC_G_FMT, &f))
                    continue;
                d->cw = f.fmt.pix_mp.width;
                d->ch = f.fmt.pix_mp.height;
                d->vw = d->cw;
                d->vh = d->ch;
                if (!xioctl(d->fd, VIDIOC_G_SELECTION, &sel) && sel.r.width && sel.r.height) {
                    d->vw = sel.r.width;
                    d->vh = sel.r.height;
                }
                LOG("video: output %d: decoder: %dx%d (coded %dx%d)", o->n, d->vw, d->vh, d->cw, d->ch);
                hwdec_cap_stop(o, d);
                d->want_cap = true;
            }
        if (d->want_cap && hwdec_cap_start(o, d)) {
            d->need_key = true; /* the frames since the format change were not decoded */
        }
        hwdec_refill(o, d);

        for (;;) { /* input buffers the decoder is done with */
            struct v4l2_plane pl = { 0 };
            struct v4l2_buffer vb = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                      .m.planes = &pl, .length = 1 };
            if (xioctl(d->fd, VIDIOC_DQBUF, &vb))
                break;
            d->in[vb.index].queued = false;
        }
        bool got = false;
        while (d->cap_on) { /* decoded pictures */
            struct v4l2_plane pl = { 0 };
            struct v4l2_buffer vb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_DMABUF,
                                      .m.planes = &pl, .length = 1 };
            if (xioctl(d->fd, VIDIOC_DQBUF, &vb))
                break;
            int idx = vb.index;
            bool ok = !(vb.flags & V4L2_BUF_FLAG_ERROR) && pl.bytesused > 0 && idx < NBUF;
            uint32_t m = (uint32_t)vb.timestamp.tv_usec % 16;
            pthread_mutex_lock(&o->lock);
            if (idx < NBUF && o->vstate[idx] == B_WRITING) {
                if (ok) {
                    ready_push(o, idx);
                    o->vaspect[idx] = d->aspect > 0 ? d->aspect : (double)d->vw / d->vh;
                    o->vsent[idx] = d->meta[m].sent;
                    o->vrecv[idx] = d->meta[m].recv;
                    pace_note(o, idx);
                    o->want_splash = false;
                } else {
                    o->vstate[idx] = B_FREE;
                }
            }
            pthread_mutex_unlock(&o->lock);
            if (ok) {
                d->decoded++;
                got = true;
                wake();
                share_publish(o, idx);
            }
            hwdec_refill(o, d);
        }
        if (got || now_ms() >= until)
            return;
        struct pollfd p = { .fd = d->fd, .events = POLLIN | POLLPRI };
        int left = (int)(until - now_ms());
        if (poll(&p, 1, left > 0 ? left : 0) <= 0)
            return;
    }
}

/* One H.264 picture (Annex B): pre (parameter sets, may be empty), then data. sent: its capture time
 * (100 ns UTC) or INT64_MAX. False: the decoder failed. */
static bool hwdec_queue(struct output *o, struct hwdec *d, const uint8_t *pre, size_t pre_len, const uint8_t *data,
                        size_t len, bool key, int64_t sent, uint64_t recv_us)
{
    pthread_mutex_lock(&o->lock);
    bool usable = o->usable && !o->cant_display;
    pthread_mutex_unlock(&o->lock);
    if (!usable) {
        hwdec_cap_stop(o, d); /* the output is going away or being reallocated */
        if (d->cw)
            d->want_cap = true;
        d->need_key = true;
        return true;
    }
    if (d->need_key && !key)
        return true;
    int i = 0;
    while (i < HW_IN_BUFS && (d->in[i].queued || !d->in[i].map))
        i++;
    if (i == HW_IN_BUFS || pre_len + len > d->in[i].len) {
        d->need_key = true; /* decoder busy: drop, and restart cleanly at the next keyframe */
        return true;
    }
    if (pre_len)
        memcpy(d->in[i].map, pre, pre_len);
    memcpy(d->in[i].map + pre_len, data, len);
    len += pre_len;
    uint32_t m = d->seq++ % 16;
    d->meta[m].sent = sent;
    d->meta[m].recv = recv_us;
    struct v4l2_plane pl = { .bytesused = (uint32_t)len, .length = (uint32_t)d->in[i].len };
    struct v4l2_buffer vb = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                              .m.planes = &pl, .length = 1 };
    vb.timestamp.tv_usec = m;
    if (xioctl(d->fd, VIDIOC_QBUF, &vb)) {
        LOG("video: output %d: decoder input: %s", o->n, strerror(errno));
        return false;
    }
    d->in[i].queued = true;
    d->need_key = false;
    d->fed++;
    return true;
}

/* One compressed H.264 frame from NDI. False: the decoder failed (fall back to the NDI library). */
static bool hwdec_feed(struct output *o, struct hwdec *d, const NDIlib_video_frame_v2_t *v, uint64_t recv_us)
{
    const struct ndi_packet *pk = (const struct ndi_packet *)v->p_data;
    /* version is the header's size: 44 bytes (sizeof here is 48, padded to 8 for the int64s). */
    const int32_t hdr = (int32_t)(offsetof(struct ndi_packet, extra_data_size) + sizeof pk->extra_data_size);
    if (!v->p_data || v->data_size_in_bytes < hdr || pk->version < hdr ||
        (int64_t)pk->version + pk->data_size + pk->extra_data_size > v->data_size_in_bytes)
        return true;
    bool key = pk->flags & 1;
    d->aspect = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres;
    const uint8_t *data = (const uint8_t *)pk + pk->version;
    /* On keyframes the parameter sets (SPS/PPS, the extra data after the frame) go first. */
    return hwdec_queue(o, d, data + pk->data_size, key ? pk->extra_data_size : 0, data, pk->data_size, key,
                       frame_pts(v), recv_us);
}

/* ------------------------------------------------------------------ status for the web UI */

/* A stream as shown (status, splash, logs): an SRT address without its passphrase. */
static void stream_shown(const char *s, char *buf, size_t n)
{
    const char *q = strchr(s, '?');
    if (strncasecmp(s, "srt://", 6) || !q) {
        snprintf(buf, n, "%s", s);
        return;
    }
    size_t k = (size_t)(q - s) < n ? (size_t)(q - s) : n - 1;
    memcpy(buf, s, k);
    buf[k] = 0;
    bool encrypted = false;
    char sep = '?';
    for (const char *p = q + 1; *p;) {
        const char *amp = strchr(p, '&');
        size_t l = amp ? (size_t)(amp - p) : strlen(p);
        if (l >= 11 && !strncasecmp(p, "passphrase=", 11)) {
            encrypted = true;
        } else if (l && k + l + 2 < n) {
            buf[k++] = sep;
            memcpy(buf + k, p, l);
            buf[k += l] = 0;
            sep = '&';
        }
        p += l + (amp ? 1 : 0);
    }
    if (encrypted && k + 13 < n)
        memcpy(buf + k, " (encrypted)", 13);
}

static void status_set(struct output *o, const char *state, const char *source, const char *url, const char *video)
{
    char buf[1024], path[64], target[sizeof o->target];
    if (!strcmp(o->st.state, state) && !strcmp(o->st.source, source) && !strcmp(o->st.url, url) &&
        !strcmp(o->st.video, video) && !strcmp(o->st.target, o->target))
        return;
    snprintf(o->st.target, sizeof o->st.target, "%s", o->target);
    snprintf(o->st.state, sizeof o->st.state, "%s", state);
    snprintf(o->st.source, sizeof o->st.source, "%s", source);
    snprintf(o->st.url, sizeof o->st.url, "%s", url);
    snprintf(o->st.video, sizeof o->st.video, "%s", video);
    stream_shown(o->target, target, sizeof target);
    snprintf(buf, sizeof buf, "state=%s\ntarget=%s\nsource=%s\nurl=%s\nvideo=%s\n",
             o->st.state, target, o->st.source, o->st.url, o->st.video);
    snprintf(path, sizeof path, RUN_DIR "/out%d.status", o->n);
    write_file_atomic(path, buf);

    /* The same, short, on the splash (also shown right after a stream is lost). */
    char msg[sizeof o->splash_msg], from[80] = "";
    if (*o->source_ip)
        snprintf(from, sizeof from, " from %s", o->source_ip);
    if (!strcmp(state, "waiting for network"))
        snprintf(msg, sizeof msg, "Waiting for the network");
    else if (!strcmp(state, "connecting"))
        snprintf(msg, sizeof msg, "Connecting to %s", source);
    else if (!strcmp(state, "connected, no frames"))
        snprintf(msg, sizeof msg, "%s: connected, no video", source);
    else if (!strncmp(state, "cannot display", 14))
        snprintf(msg, sizeof msg, "%s: %s is too big for this device - use the low-bandwidth preview", source,
                 video);
    else if (!strcmp(state, "searching") || !strncmp(state, "playing", 7))
        snprintf(msg, sizeof msg, "Waiting for %s stream %s%s",
                 !strncasecmp(o->target, "rtp://", 6) ? "H.264 RTP" : !strncasecmp(o->target, "srt://", 6) ? "SRT" : "NDI",
                 target, from);
    else if (!strncmp(state, "cannot", 6))
        snprintf(msg, sizeof msg, "%s: %s", target, state);
    else
        msg[0] = 0;
    pthread_mutex_lock(&o->lock);
    snprintf(o->splash_msg, sizeof o->splash_msg, "%s", msg);
    pthread_mutex_unlock(&o->lock);
    wake();
}

static void outputs_publish(void)
{
    static char last[1024];
    char buf[1024];
    size_t len = 0;
    buf[0] = 0;
    for (int i = 0; i < nout && len < sizeof buf; i++) {
        struct output *o = &outs[i];
        char mode[48] = "";
        if (o->active)
            snprintf(mode, sizeof mode, "%dx%d@%d", o->W, o->H, o->mode.vrefresh);
        len += snprintf(buf + len, sizeof buf - len, "%d\t%s\t%s\t%s\n", o->n, o->conn_name,
                        o->disabled ? "disabled" : o->active ? "connected" : o->standby ? "standby" : "disconnected",
                        mode);
    }
    if (!strcmp(buf, last))
        return;
    snprintf(last, sizeof last, "%s", buf);
    write_file_atomic(RUN_DIR "/outputs", buf);
}

/* Visible sources, one "name<TAB>url" per line; rewritten only when the list changes. */
static pthread_mutex_t sources_lock = PTHREAD_MUTEX_INITIALIZER;

static void sources_publish(const NDIlib_source_t *srcs, uint32_t count)
{
    static char last[16384];
    char buf[16384];
    size_t len = 0;
    buf[0] = 0;
    for (uint32_t i = 0; i < count && len < sizeof buf - 1; i++)
        len += snprintf(buf + len, sizeof buf - len, "%s\t%s\n",
                        srcs[i].p_ndi_name ? srcs[i].p_ndi_name : "",
                        srcs[i].p_url_address ? srcs[i].p_url_address : "");
    if (len >= sizeof buf)
        len = sizeof buf - 1;
    pthread_mutex_lock(&sources_lock);
    if (strcmp(buf, last)) {
        memcpy(last, buf, len + 1);
        write_file_atomic(RUN_DIR "/sources", buf);
    }
    pthread_mutex_unlock(&sources_lock);
}

/* The output that keeps the visible-sources list for the web UI: the lowest-numbered enabled one. */
static bool sources_owner(const struct output *o)
{
    for (int i = 0; i < nout; i++)
        if (!outs[i].disabled)
            return &outs[i] == o;
    return false;
}

/* ------------------------------------------------------------------ audio (receiver thread) */

static void audio_info(struct output *o, const char *fmt, ...)
{
    char buf[sizeof o->au.info], path[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!strcmp(buf, o->au.info))
        return;
    snprintf(o->au.info, sizeof o->au.info, "%s", buf);
    snprintf(path, sizeof path, RUN_DIR "/out%d.audio", o->n);
    char line[sizeof buf + 2];
    snprintf(line, sizeof line, "%s\n", buf);
    write_file_atomic(path, line);
}

static void audio_close(struct output *o)
{
    if (o->au.pcm) {
        snd_pcm_drop(o->au.pcm);
        snd_pcm_close(o->au.pcm);
        o->au.pcm = NULL;
    }
    o->au.rate = 0;
    o->au.win_start = 0;
    o->au.pending_drop = 0;
}

/* ALSA device for this output: its own HDMI port (Pi 4/5: vc4hdmi0/1, Pi 3: vc4hdmi), or the jack. */
static void audio_device(struct output *o, char *dev, size_t n)
{
    if (!strcasecmp(o->audio_s, "analog")) {
        snprintf(dev, n, "plughw:CARD=Headphones,DEV=0");
        return;
    }
    int port = 0;
    sscanf(o->conn_name, "HDMI-A-%d", &port);
    char card[32];
    snprintf(card, sizeof card, "vc4hdmi%d", port > 0 ? port - 1 : 0);
    if (snd_card_get_index(card) < 0)
        snprintf(card, sizeof card, "vc4hdmi");
    /* "hdmi:" wraps the IEC958 framing the vc4 HDMI audio needs. */
    snprintf(dev, n, "hdmi:CARD=%s,DEV=0", card);
}

/* After opening or an underrun: queue the target delay as silence, so frames that arrive
 * with some jitter (or in large chunks) find audio still playing. */
static void audio_prefill(struct output *o)
{
    static const int16_t zero[2 * 480] = { 0 };
    snd_pcm_uframes_t left = o->au.target;
    while (left > 0) {
        snd_pcm_sframes_t w = snd_pcm_writei(o->au.pcm, zero, left < 480 ? left : 480);
        if (w <= 0)
            break;
        left -= (snd_pcm_uframes_t)w;
    }
}

static bool audio_open(struct output *o, int rate)
{
    char dev[64];
    audio_device(o, dev, sizeof dev);
    const char *where = !strcasecmp(o->audio_s, "analog") ? "headphone jack" : "HDMI";
    snd_pcm_t *pcm = NULL;
    snd_pcm_uframes_t buffer = 0, period = 0;
    int target_ms = o->audio_delay_ms;
    int err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
    if (!err)
        /* Room for the target, the slack and a large NDI audio frame (some senders use 100 ms). */
        err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, rate, 1,
                                 (unsigned)(target_ms + 300) * 1000);
    if (!err)
        err = snd_pcm_get_params(pcm, &buffer, &period);
    if (!err) {
        /* Keep the level just before each write between target and target + slack (see audio_play). */
        snd_pcm_sw_params_t *sw;
        snd_pcm_sw_params_alloca(&sw);
        o->au.target = (snd_pcm_uframes_t)rate * (target_ms + o->au.extra_ms) / 1000;
        o->au.slack = (snd_pcm_uframes_t)rate * 25 / 1000;
        if (o->au.target + o->au.slack > buffer)
            o->au.target = buffer > o->au.slack ? buffer - o->au.slack : buffer / 2;
        err = snd_pcm_sw_params_current(pcm, sw);
        if (!err)
            err = snd_pcm_sw_params_set_start_threshold(pcm, sw, o->au.target);
        if (!err)
            err = snd_pcm_sw_params(pcm, sw);
    }
    if (err) {
        if (pcm)
            snd_pcm_close(pcm);
        LOG("audio: output %d: cannot play on %s (%s): %s", o->n, where, dev, snd_strerror(err));
        audio_info(o, "cannot play on the %s: %s", where, snd_strerror(err));
        o->au.retry_at = now_ms() + 10000;
        return false;
    }
    o->au.pcm = pcm;
    o->au.rate = rate;
    audio_prefill(o);
    if (rate != o->au.logged_rate) /* senders that pause their audio reopen often: log once */
        LOG("audio: output %d: %d Hz on %s (%s), %d ms delay", o->n, rate, where, dev, target_ms + o->au.extra_ms);
    o->au.logged_rate = rate;
    return true;
}

/* An underrun: the sender's audio arrives with more jitter than the delay covers. Add 20 ms
 * (up to 300 ms extra) for this source; the web UI shows the delay actually used. */
static void audio_grow(struct output *o)
{
    if (o->au.extra_ms >= 300)
        return;
    o->au.extra_ms += 20;
    snd_pcm_uframes_t add = (snd_pcm_uframes_t)o->au.rate * 20 / 1000, buffer, period;
    if (!snd_pcm_get_params(o->au.pcm, &buffer, &period) && o->au.target + add + o->au.slack <= buffer)
        o->au.target += add;
    LOG("audio: output %d: underrun, delay now %d ms", o->n, o->audio_delay_ms + o->au.extra_ms);
}

/* Play an NDI audio frame (planar float, any channel count) as 16 bit stereo. */
static void audio_play(struct output *o, const NDIlib_audio_frame_v3_t *a)
{
    uint64_t tnow = now_ms();
    if (o->au.last_frame && tnow - o->au.last_frame > o->au.max_gap && tnow - o->au.last_frame < 5000)
        o->au.max_gap = tnow - o->au.last_frame;
    /* A long wait for audio: say whether the sender sent late too (its timestamps have the same gap)
     * or sent on time and the audio was held up on the way (network, NDI). */
    if (o->au.last_frame && tnow - o->au.last_frame > 150 && tnow - o->au.last_frame < 60000 && o->au.last_sent)
        LOG("audio: output %d: no audio for %llu ms; the sender sent it %.0f ms apart", o->n,
            (unsigned long long)(tnow - o->au.last_frame), (double)(a->timestamp - o->au.last_sent) / 1e4);
    o->au.last_sent = a->timestamp;
    o->au.last_frame = tnow;
    o->au.frames++;
    o->au.in += a->no_samples > 0 ? a->no_samples : 0;
    if (a->FourCC != NDIlib_FourCC_audio_type_FLTP || a->no_samples <= 0 || a->no_channels <= 0 ||
        a->sample_rate <= 0)
        return;
    const char *where = !strcasecmp(o->audio_s, "analog") ? "headphone jack" : "HDMI";
    if (o->au.pcm && o->au.rate != a->sample_rate)
        audio_close(o);
    if (!o->au.pcm && (now_ms() < o->au.retry_at || !audio_open(o, a->sample_rate)))
        return;
    audio_info(o, "%g kHz, %d channel%s%s → %s, %d ms delay%s", a->sample_rate / 1000.0, a->no_channels,
               a->no_channels == 1 ? "" : "s", a->no_channels > 2 ? " (first 2 played)" : "", where,
               o->audio_delay_ms + o->au.extra_ms, o->au.extra_ms ? " (raised: the audio arrives unevenly)" : "");

    size_t n = (size_t)a->no_samples;
    if (o->au.cap < n * 2) {
        free(o->au.buf);
        o->au.cap = n * 2;
        o->au.buf = malloc(o->au.cap * sizeof(int16_t));
        if (!o->au.buf) {
            o->au.cap = 0;
            return;
        }
    }
    const float *l = (const float *)a->p_data;
    const float *r = a->no_channels > 1 ? (const float *)(a->p_data + a->channel_stride_in_bytes) : l;
    for (size_t i = 0; i < n; i++) {
        float lv = l[i] * 32767.0f, rv = r[i] * 32767.0f;
        o->au.buf[i * 2] = (int16_t)(lv > 32767.0f ? 32767 : lv < -32768.0f ? -32768 : lv);
        o->au.buf[i * 2 + 1] = (int16_t)(rv > 32767.0f ? 32767 : rv < -32768.0f ? -32768 : rv);
    }
    if (__atomic_load_n(&o->hold, __ATOMIC_RELAXED)) /* the remote's Blank or Splash: silence, timing kept */
        memset(o->au.buf, 0, n * 2 * sizeof(int16_t));

    /* Keep the queue just before a write near the target: if it has grown beyond target + slack
     * (sender clock faster than ours), drop the oldest part of this frame. An underrun restarts
     * with the target delay of silence. */
    const int16_t *p = o->au.buf;
    snd_pcm_sframes_t avail = snd_pcm_avail_update(o->au.pcm);
    snd_pcm_uframes_t buffer, period;
    if (avail == -EPIPE || avail == -ESTRPIPE) {
        o->au.xruns++;
        audio_grow(o);
        snd_pcm_prepare(o->au.pcm);
        audio_prefill(o);
        avail = snd_pcm_avail_update(o->au.pcm);
    }
    if (avail < 0 || snd_pcm_get_params(o->au.pcm, &buffer, &period)) {
        LOG("audio: output %d: device error (%s), reopening", o->n, snd_strerror((int)avail));
        audio_close(o);
        return;
    }
    snd_pcm_uframes_t queued = buffer > (snd_pcm_uframes_t)avail ? buffer - avail : 0;
    /* Senders deliver audio in bursts; only a queue that stays above target + slack for a whole
     * 2 s window means their clock runs faster than ours. Then trim the excess. */
    if (!o->au.win_start || queued < o->au.win_min)
        o->au.win_min = queued;
    if (!o->au.win_start)
        o->au.win_start = tnow;
    if (tnow - o->au.win_start >= 2000) {
        if (o->au.win_min > o->au.target + o->au.slack)
            o->au.pending_drop = o->au.win_min - o->au.target;
        o->au.win_start = tnow;
        o->au.win_min = queued;
    }
    if (o->au.pending_drop) {
        size_t drop = o->au.pending_drop;
        if (drop > n)
            drop = n;
        o->au.pending_drop -= drop;
        p += drop * 2;
        n -= drop;
        o->au.dropped += drop;
    }
    while (n > 0) {
        snd_pcm_sframes_t w = snd_pcm_writei(o->au.pcm, p, n);
        if (w == -EAGAIN) {
            o->au.dropped += n; /* full: drop the rest */
            break;
        }
        if (w < 0) {
            if (w == -EPIPE) {
                o->au.xruns++;
                audio_grow(o);
            }
            if (snd_pcm_recover(o->au.pcm, (int)w, 1) < 0) {
                LOG("audio: output %d: %s, reopening", o->n, snd_strerror((int)w));
                audio_close(o);
                return;
            }
            audio_prefill(o);
            continue;
        }
        p += w * 2;
        n -= (size_t)w;
    }
}

/* ------------------------------------------------------------------ NDI receiver (one thread per output) */

/* NDI names look like "HOST (STREAM)". Return a pointer into name for STREAM, length in *len. */
static const char *stream_part(const char *name, size_t *len)
{
    const char *p = strstr(name, " (");
    size_t n = strlen(name);
    if (!p || n < 2 || name[n - 1] != ')') {
        *len = n;
        return name;
    }
    p += 2;
    *len = (size_t)(name + n - 1 - p);
    return p;
}

static bool name_matches(const char *ndi_name, const char *target, const char *alt)
{
    size_t len;
    const char *s = stream_part(ndi_name, &len);
    return (strlen(target) == len && !strncasecmp(s, target, len)) ||
           (alt[0] && strlen(alt) == len && !strncasecmp(s, alt, len));
}

/* "192.168.1.5:5961" -> true if the host part equals ip. */
static bool url_has_ip(const char *url, const char *ip)
{
    size_t n = strlen(ip);
    return url && !strncmp(url, ip, n) && (url[n] == ':' || url[n] == 0);
}

static uint64_t start_ms;
static void set_target(struct output *o, const char *stream, const char *source_ip, const char *backup);
static int switch_to(struct output *o, const char *stream, const char *ip, const char *backup, const char *by);

/* Live source switching (web UI / API): out<n>.source holds "stream=", "source_ip=", "backup=" lines.
 * Also a switch asked for by the TV remote (HDMI-CEC). Returns 1 if the target changed, 2 if the source IP
 * changed too (discovery must restart). */
static int switch_poll(struct output *o, uint64_t *seen)
{
    char path[64], buf[1024], stream[160] = "", ip[64] = "", backup[160] = "";
    struct stat st;
    bool remote = false;
    pthread_mutex_lock(&o->lock);
    if (o->rc_pending) {
        o->rc_pending = false;
        remote = true;
        snprintf(stream, sizeof stream, "%s", o->rc_stream);
        snprintf(ip, sizeof ip, "%s", o->rc_ip);
        snprintf(backup, sizeof backup, "%s", o->rc_backup);
    }
    pthread_mutex_unlock(&o->lock);
    if (remote)
        return switch_to(o, stream, ip, backup, "remote control");
    snprintf(path, sizeof path, CTL_DIR "/out%d.source", o->n);
    if (stat(path, &st))
        return 0;
    uint64_t stamp = (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    if (stamp == *seen || stamp == o->source_stale)
        return 0;
    *seen = stamp;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    while (fgets(buf, sizeof buf, f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        if (!strncmp(buf, "stream=", 7))
            snprintf(stream, sizeof stream, "%.159s", buf + 7);
        else if (!strncmp(buf, "source_ip=", 10))
            snprintf(ip, sizeof ip, "%.63s", buf + 10);
        else if (!strncmp(buf, "backup=", 7))
            snprintf(backup, sizeof backup, "%.159s", buf + 7);
    }
    fclose(f);
    pthread_mutex_lock(&o->lock); /* the web UI's choice: also where the remote's Home goes from now on */
    snprintf(o->home_stream, sizeof o->home_stream, "%s", stream);
    snprintf(o->home_ip, sizeof o->home_ip, "%s", ip);
    snprintf(o->home_backup, sizeof o->home_backup, "%s", backup);
    pthread_mutex_unlock(&o->lock);
    return switch_to(o, stream, ip, backup, NULL);
}

/* Receiver thread: look for stream (from ip, with backup) from now on. by: who asked, for the log. */
static int switch_to(struct output *o, const char *stream, const char *ip, const char *backup, const char *by)
{
    char old_target[160], old_ip[64], old_backup[160];
    snprintf(old_target, sizeof old_target, "%s", o->target);
    snprintf(old_ip, sizeof old_ip, "%s", o->source_ip);
    snprintf(old_backup, sizeof old_backup, "%s", o->backup);
    set_target(o, stream, ip, backup);
    if (!strcmp(old_target, o->target) && !strcmp(old_ip, o->source_ip) && !strcmp(old_backup, o->backup))
        return 0;
    char shown[sizeof o->target];
    stream_shown(o->target, shown, sizeof shown);
    LOG("ndi: output %d: switching to %s from %s%s%s%s%s", o->n, shown, *o->source_ip ? o->source_ip : "any host",
        *o->backup ? ", backup " : "", o->backup, by ? " - " : "", by ? by : "");
    return strcmp(old_ip, o->source_ip) ? 2 : 1;
}

/* The output's main stream among the visible sources: first one that has not just failed, then an address
 * other than left_url (the one the stream was just found to have moved away from); else the first listed. */
static const NDIlib_source_t *find_primary(struct output *o, const NDIlib_source_t *srcs, uint32_t count,
                                           const char *failed_src, const char *left_url)
{
    const NDIlib_source_t *pick = NULL;
    int best = -1;
    for (uint32_t i = 0; i < count; i++) {
        if (!srcs[i].p_ndi_name || !name_matches(srcs[i].p_ndi_name, o->target, o->alt))
            continue;
        if (*o->source_ip && !url_has_ip(srcs[i].p_url_address, o->source_ip))
            continue;
        int score = (strcmp(srcs[i].p_ndi_name, failed_src) ? 2 : 0) +
                    (!*left_url || !srcs[i].p_url_address || strcmp(srcs[i].p_url_address, left_url) ? 1 : 0);
        if (score > best) {
            best = score;
            pick = &srcs[i];
        }
    }
    return pick;
}

/* Which codec a sender uses (SpeedHQ or NDI|HX) is hidden by the decoding receiver. With the
 * Advanced SDK, a second receiver asking for compressed frames gets them undecoded, and the
 * FourCC names the codec. It connects once per stream, reads one frame and goes away. */
struct codec_probe {
    struct output *o;
    NDIlib_recv_bandwidth_e bandwidth;
    char name[256], url[128];
};

static const char *codec_name(uint32_t cc)
{
    cc &= ~0x80808080u; /* protected variants set the top bit of each byte */
    char c[5] = { (char)toupper(cc & 0xff), (char)toupper(cc >> 8 & 0xff), (char)toupper(cc >> 16 & 0xff),
                  (char)toupper(cc >> 24 & 0xff), 0 };
    if (!strcmp(c, "SHQ0")) return "Full NDI (SpeedHQ 4:2:0)";
    if (!strcmp(c, "SHQ2")) return "Full NDI (SpeedHQ 4:2:2)";
    if (!strcmp(c, "SHQ7")) return "Full NDI (SpeedHQ 4:2:2:4)";
    if (!strcmp(c, "H264") || !strcmp(c, "A264")) return "NDI|HX (H.264)";
    if (!strcmp(c, "HEVC") || !strcmp(c, "AEVC")) return "NDI|HX (HEVC)";
    return NULL; /* uncompressed video (e.g. from the SDK's own decoder) tells nothing */
}

static bool codec_is_h264(uint32_t cc)
{
    const char *c = codec_name(cc);
    return c && !strcmp(c, "NDI|HX (H.264)");
}

/* ------------------------------------------------------------------ this device's own capture inputs */

/* pindi-sender publishes each input's pictures and audio in /run/pindi/in<n>.local. An output showing
 * one of them reads it from there: no NDI encoding and decoding on the same Pi (a Pi 3 can't do both
 * at 1080p60). Keep in sync with pindi-sender.c. */
#define LOCAL_MAGIC 0x4c444e50 /* "PNDL" */
#define LOCAL_SLOTS 4
#define LOCAL_AUDIO 32768
#define LOCAL_DATA 262144
enum { LOCAL_422P = 1, LOCAL_420P = 2 };

struct local_feed {
    uint32_t magic, version;
    char name[128];
    int32_t w, h, fps_n, fps_d;
    uint32_t fmt, slot_size;
    uint64_t seq;
    uint64_t slot_seq[LOCAL_SLOTS];
    int64_t slot_time[LOCAL_SLOTS];
    uint64_t writer_ms, reader_ms;
    uint64_t audio_wr;
    int16_t audio[LOCAL_AUDIO * 2];
};

#define LOAD(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define STORE(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)

/* Empty, 127.0.0.1 or one of this device's addresses. */
static bool ip_is_local(const char *ip)
{
    if (!*ip || !strcmp(ip, "127.0.0.1"))
        return true;
    struct ifaddrs *ifa, *p;
    bool local = false;
    if (getifaddrs(&ifa))
        return false;
    for (p = ifa; p && !local; p = p->ifa_next) {
        char a[INET_ADDRSTRLEN];
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET &&
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, a, sizeof a))
            local = !strcmp(a, ip);
    }
    freeifaddrs(ifa);
    return local;
}

/* The live local feed the output's stream names: its path in path, else false. */
static bool local_find(struct output *o, char *path, size_t n)
{
    if (!*o->target || !ip_is_local(o->source_ip))
        return false;
    for (int i = 1; i <= 8; i++) {
        char p[64], full[160];
        struct local_feed hdr;
        snprintf(p, sizeof p, RUN_DIR "/in%d.local", i);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t r = pread(fd, &hdr, offsetof(struct local_feed, audio), 0);
        close(fd);
        if (r != (ssize_t)offsetof(struct local_feed, audio) || hdr.magic != LOCAL_MAGIC || !hdr.writer_ms ||
            now_ms() - hdr.writer_ms > 3000)
            continue;
        hdr.name[sizeof hdr.name - 1] = 0;
        snprintf(full, sizeof full, "LOCAL (%s)", hdr.name);
        if (name_matches(full, o->target, o->alt)) {
            snprintf(path, n, "%s", p);
            return true;
        }
    }
    return false;
}

/* Show a local feed until the output's stream is switched (returns switch_poll's result), the
 * sender stops or the display goes away (0). */
static int local_play(struct output *o, const char *path, uint64_t *switch_seen, NDIlib_find_instance_t find,
                      bool audio_on, int stats_ms)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return 0;
    uint8_t *map = NULL;
    size_t len = 0;
    struct local_feed *lf = NULL;
    char src[200] = "";
    uint64_t start = now_ms(), last_seq = 0, last_switch = 0, last_sources = 0, last_stats = start, audio_rd = 0;
    unsigned long shown = 0, torn = 0;
    bool got = false;
    float *abuf = malloc(960 * 2 * sizeof(float));
    int ret = 0;
    while (running && abuf) {
        uint64_t now = now_ms();
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            break;
        if (now - last_switch >= 300) {
            last_switch = now;
            if ((ret = switch_poll(o, switch_seen)))
                break;
        }
        if (find && sources_owner(o) && now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            sources_publish(srcs, count);
            last_sources = now;
        }
        struct stat st;
        if (fstat(fd, &st))
            break;
        if ((size_t)st.st_size != len) { /* new capture mode: the sender resized the frame slots */
            if (map)
                munmap(map, len);
            len = (size_t)st.st_size;
            map = len >= LOCAL_DATA ? mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : NULL;
            if (map == MAP_FAILED)
                map = NULL;
            if (!map)
                break;
            lf = (struct local_feed *)map;
            if (!*src) {
                char name[sizeof lf->name];
                memcpy(name, lf->name, sizeof name);
                name[sizeof name - 1] = 0;
                snprintf(src, sizeof src, "this device (%s)", name);
                LOG("local: output %d: showing %s straight from the capture input (no NDI)", o->n, name);
            }
        }
        if (LOAD(lf->magic) != LOCAL_MAGIC)
            break;
        STORE(lf->reader_ms, now); /* the sender decodes only while someone reads */
        uint64_t wms = LOAD(lf->writer_ms);
        if (!wms || now - wms > 3000) {
            LOG("local: output %d: %s stopped", o->n, src);
            break;
        }

        uint64_t s = LOAD(lf->seq);
        if (s && s != last_seq) {
            last_seq = s;
            int slot = (int)(s % LOCAL_SLOTS);
            uint32_t ssz = LOAD(lf->slot_size);
            int w = lf->w, h = lf->h;
            bool is420 = lf->fmt == LOCAL_420P;
            if (LOAD(lf->slot_seq[slot]) == s && w > 0 && h > 0 && w <= 8192 && h <= 8192 &&
                ssz >= (uint32_t)w * h * 2 &&
                LOCAL_DATA + (size_t)ssz * LOCAL_SLOTS <= len) {
                const uint8_t *base = map + LOCAL_DATA + (size_t)slot * ssz;
                size_t ysz = (size_t)w * h, csz = is420 ? ysz / 4 : ysz / 2;
                bool ok = post_planar(o, base, base + ysz, base + ysz + csz, w, w / 2, w, h, is420,
                                      lf->slot_time[slot], clock_us(CLOCK_MONOTONIC));
                if (LOAD(lf->slot_seq[slot]) != s)
                    torn++; /* overwritten while copying (we fell 4 frames behind): a mixed picture */
                char vid[64];
                snprintf(vid, sizeof vid, "%dx%d %.2f fps", w, h, lf->fps_d ? (double)lf->fps_n / lf->fps_d : 0.0);
                status_set(o, ok ? "playing" : "cannot display (format)", src, "this device", vid);
                shown++;
                if (!got) {
                    char buf[512], cpath[64];
                    snprintf(buf, sizeof buf, "source=%s\ncodec=Direct from the capture input (no NDI)\n", src);
                    snprintf(cpath, sizeof cpath, RUN_DIR "/out%d.codec", o->n);
                    write_file_atomic(cpath, buf);
                    LOG("local: output %d: first frame after %llu ms (%dx%d)", o->n,
                        (unsigned long long)(now - start), w, h);
                    got = true;
                }
            }
        }

        if (audio_on) { /* the input's audio: 48 kHz stereo, played like an NDI stream's */
            uint64_t wr = LOAD(lf->audio_wr);
            if (!audio_rd || wr < audio_rd || wr - audio_rd > LOCAL_AUDIO / 2)
                audio_rd = wr; /* start (or resync) at the newest samples */
            while (audio_rd < wr) {
                size_t n = (size_t)(wr - audio_rd);
                if (n > 960)
                    n = 960;
                for (size_t i = 0; i < n; i++) {
                    size_t at = (size_t)((audio_rd + i) % LOCAL_AUDIO) * 2;
                    abuf[i] = lf->audio[at] / 32768.0f;
                    abuf[n + i] = lf->audio[at + 1] / 32768.0f;
                }
                NDIlib_audio_frame_v3_t a = {
                    .sample_rate = 48000, .no_channels = 2, .no_samples = (int)n,
                    .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)abuf,
                    .channel_stride_in_bytes = (int)(n * sizeof(float)),
                };
                audio_play(o, &a);
                audio_rd += n;
            }
            /* last_frame can be a millisecond after now (audio_play reads the clock itself), so no
             * now - last_frame here: it would wrap and close the audio after any frame. */
            if (got && o->au.last_frame + 3000 < now && now - start > 3000 && o->au.pcm) {
                audio_close(o);
                audio_info(o, "no audio in this stream");
            }
        }

        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            LOG("local: output %d: %lu frames in %.0f s from %s%s", o->n, shown, (now - last_stats) / 1000.0, src,
                torn ? " (some overwritten while copying)" : "");
            shown = torn = 0;
            last_stats = now;
        }
        usleep(2000);
    }
    audio_close(o);
    free(abuf);
    if (map)
        munmap(map, len);
    close(fd);
    return ret;
}

static void *codec_probe_thread(void *arg)
{
    struct codec_probe *p = arg;
    NDIlib_source_t src = { .p_ndi_name = p->name, .p_url_address = *p->url ? p->url : NULL };
    NDIlib_recv_create_v3_t rc = {
        .source_to_connect_to = src,
        .color_format = (NDIlib_recv_color_format_e)307, /* NDIlib_recv_color_format_compressed_v5 */
        .bandwidth = p->bandwidth,
        .allow_video_fields = false,
        .p_ndi_recv_name = "PiNDI format check",
    };
    NDIlib_recv_instance_t r = ndi->recv_create_v3(&rc);
    const char *codec = NULL;
    /* Its own connection waits for the sender's next keyframe: an HX sender (e.g. NDI Bridge re-encoding)
     * can take several seconds. */
    uint64_t until = now_ms() + 12000;
    while (r && running && !codec && now_ms() < until) {
        NDIlib_video_frame_v2_t v;
        if (ndi->recv_capture_v3(r, &v, NULL, NULL, 500) == NDIlib_frame_type_video) {
            codec = codec_name((uint32_t)v.FourCC);
            if (!codec)
                codec = "";
            ndi->recv_free_video_v2(r, &v);
        }
    }
    if (r)
        ndi->recv_destroy(r);
    if (codec && *codec) {
        char buf[512], path[64];
        snprintf(buf, sizeof buf, "source=%s\ncodec=%s\n", p->name, codec);
        snprintf(path, sizeof path, RUN_DIR "/out%d.codec", p->o->n);
        write_file_atomic(path, buf);
        LOG("ndi: output %d: %s sends %s", p->o->n, p->name, codec);
    }
    pthread_mutex_lock(&p->o->lock);
    if (codec) /* a picture came: the source is checked, even if its format told nothing (no retries) */
        snprintf(p->o->probe_src, sizeof p->o->probe_src, "%s", p->name);
    if (codec && *codec)
        p->o->probe_codec = codec;
    p->o->probing = false;
    pthread_mutex_unlock(&p->o->lock);
    free(p);
    return NULL;
}

/* One check at a time. min_gap_ms: skip it if the last one started more recently than that - the
 * check's own connection to the sender briefly takes the receiver's down when it ends (the NDI library
 * shares it), which would otherwise look like "the sender came back" and start the next one, endlessly,
 * cutting the audio each time. False: skipped for that reason (ask again later). */
static bool codec_probe_start(struct output *o, NDIlib_recv_bandwidth_e bandwidth, const char *name,
                              const char *url, uint64_t min_gap_ms)
{
    uint64_t now = now_ms();
    pthread_mutex_lock(&o->lock);
    bool running_now = o->probing, too_soon = !running_now && o->probe_ms && now - o->probe_ms < min_gap_ms;
    if (!running_now && !too_soon) {
        o->probing = true;
        o->probe_ms = now;
        o->probe_codec = NULL;
        o->probe_src[0] = 0; /* only a check that sees a picture marks the source as known (retries) */
    }
    pthread_mutex_unlock(&o->lock);
    if (running_now || too_soon)
        return !too_soon;
    struct codec_probe *p = calloc(1, sizeof *p);
    pthread_t t;
    if (!p) {
        pthread_mutex_lock(&o->lock);
        o->probing = false;
        pthread_mutex_unlock(&o->lock);
        return true;
    }
    p->o = o;
    p->bandwidth = bandwidth;
    snprintf(p->name, sizeof p->name, "%s", name);
    snprintf(p->url, sizeof p->url, "%s", url);
    if (pthread_create(&t, NULL, codec_probe_thread, p) == 0) {
        pthread_detach(t);
    } else {
        free(p);
        pthread_mutex_lock(&o->lock);
        o->probing = false;
        pthread_mutex_unlock(&o->lock);
    }
    return true;
}

/* Leader thread: an audio frame for the outputs following o (each plays it with its own settings). */
static void share_audio(struct output *o, const NDIlib_audio_frame_v3_t *a)
{
    pthread_mutex_lock(&share_mu);
    for (int i = 0; i < nout; i++)
        if (outs[i].leader == o && strcasecmp(outs[i].audio_s, "off"))
            audio_play(&outs[i], a);
    pthread_mutex_unlock(&share_mu);
}

/* ------------------------------------------------------------------ H.264 over RTP */

/* An output whose stream is "rtp://[group]:port" receives H.264 over RTP (RFC 6184) instead of NDI:
 * from another PiNDI's input sent as H.264 RTP, or any RTP sender (ffmpeg, GStreamer, OBS, hardware
 * encoders) using single NAL unit, STAP-A or FU-A packets and no B-frames. A multicast group is joined;
 * without one ("rtp://:5004") the stream is sent to this device's address. Audio: L16 on port + 2 (48 kHz
 * stereo, or the static 44.1 kHz payload types 10 and 11). RTCP sender reports on port + 1 give the
 * pictures' capture times, for the latency figure and smooth pacing. Decoding: the Pi 3/4 hardware
 * decoder, as for NDI|HX; boards without one (Pi 5) use FFmpeg's libavcodec, loaded at run time. There
 * is no back channel: after a lost packet the picture waits for the next keyframe (from PiNDI: at most a
 * second away). */

#define RTP_MAX_AU (4 << 20) /* largest picture accepted */
#define RTP_HEADROOM 1024    /* in front of a picture: room to put the parameter sets before a keyframe */
#define RTP_PAD 64           /* zeros after it (libavcodec reads ahead) */
#define RTP_LOST_MS 3000     /* no video for this long: the stream is gone */

/* "rtp://239.1.2.3:5004", "rtp://:5004" or "rtp://@:5004" (as VLC writes it). *group: the multicast
 * group (network order), 0 for unicast. Ports up to 65532: the next three carry RTCP and audio. */
static bool rtp_url(const char *s, uint32_t *group, int *port)
{
    if (strncasecmp(s, "rtp://", 6))
        return false;
    s += 6;
    if (*s == '@')
        s++;
    const char *colon = strrchr(s, ':');
    char host[32], *end;
    if (!colon || (size_t)(colon - s) >= sizeof host)
        return false;
    memcpy(host, s, (size_t)(colon - s));
    host[colon - s] = 0;
    long p = strtol(colon + 1, &end, 10);
    struct in_addr a = { 0 };
    if (*end || p < 1024 || p > 65532 || (*host && inet_pton(AF_INET, host, &a) != 1))
        return false;
    if (*host && (ntohl(a.s_addr) >> 28) != 14)
        a.s_addr = 0; /* a unicast address: it can only be this device's own */
    if (group)
        *group = a.s_addr;
    if (port)
        *port = (int)p;
    return true;
}

/* A UDP socket on port (joined to group if it is one), -1 on failure (errno). */
static int rtp_socket(uint32_t group, int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int one = 1, buf = 4 << 20; /* a 1080p keyframe arrives as one burst of 100+ packets */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf); /* up to net.core.rmem_max: Large network buffers */
    /* Bound to the group itself, so another group on the same port isn't received too. */
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = group };
    struct ip_mreq mr = { .imr_multiaddr.s_addr = group, .imr_interface.s_addr = INADDR_ANY };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) ||
        (group && setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr))) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

/* RTP packet header: the payload's offset and length; false if it isn't an RTP packet. */
static bool rtp_header(const uint8_t *p, size_t n, size_t *off, size_t *len)
{
    if (n < 12 || (p[0] >> 6) != 2)
        return false;
    size_t h = 12 + (size_t)(p[0] & 15) * 4;
    if (p[0] & 0x10) { /* header extension */
        if (n < h + 4)
            return false;
        h += 4 + ((size_t)p[h + 2] << 8 | p[h + 3]) * 4;
    }
    size_t pad = (p[0] & 0x20) ? p[n - 1] : 0;
    if (h + pad > n)
        return false;
    *off = h;
    *len = n - h - pad;
    return true;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Pictures put together from RTP packets, as Annex B. */
struct rtp_depack {
    uint8_t *buf, *au;   /* buf: headroom + picture + padding; au = buf + RTP_HEADROOM */
    size_t len;
    uint32_t ts, ssrc;
    uint16_t next_seq;
    bool seq_known, started, done;
    bool broken;         /* a packet of this picture is missing */
    bool resync;         /* something was lost: wait for a keyframe */
    bool fu;             /* in a fragmented NAL unit */
    bool key, has_ps;    /* the picture has an IDR slice; SPS and PPS */
    uint8_t sps[256], pps[256];
    size_t sps_len, pps_len;
    bool new_sps;        /* the SPS changed (size): checked by the caller */
    uint64_t lost;       /* packets */
};

enum { RTP_NONE, RTP_AU, RTP_AU_AGAIN }; /* AU_AGAIN: a picture is ready; pass the same packet again */

static void depack_append(struct rtp_depack *dp, const uint8_t *a, size_t an, const uint8_t *b, size_t bn)
{
    if (dp->len + an + bn > RTP_MAX_AU) {
        dp->broken = true;
        return;
    }
    memcpy(dp->au + dp->len, a, an);
    if (bn)
        memcpy(dp->au + dp->len + an, b, bn);
    dp->len += an + bn;
}

/* A complete NAL unit (single, or from a STAP-A) or the start of a fragmented one. */
static void depack_nal(struct rtp_depack *dp, const uint8_t *nal, size_t n, bool whole)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    int type = nal[0] & 0x1f;
    dp->key |= type == 5;
    if (whole && type == 7 && n <= sizeof dp->sps) {
        if (n != dp->sps_len || memcmp(dp->sps, nal, n))
            dp->new_sps = true;
        memcpy(dp->sps, nal, n);
        dp->sps_len = n;
        dp->has_ps = dp->pps_len > 0;
    } else if (whole && type == 8 && n <= sizeof dp->pps) {
        memcpy(dp->pps, nal, n);
        dp->pps_len = n;
        dp->has_ps = dp->sps_len > 0;
    }
    depack_append(dp, sc, sizeof sc, nal, n);
}

/* The picture is complete: is it worth decoding? */
static bool depack_finish(struct rtp_depack *dp)
{
    dp->started = false;
    dp->fu = false;
    bool ok = dp->len && !dp->broken && (dp->key || !dp->resync);
    if (dp->broken)
        dp->resync = true;
    else if (ok && dp->key)
        dp->resync = false;
    dp->done = true; /* reset when the next packet comes */
    if (!ok)
        return false;
    /* A keyframe without parameter sets of its own (they came out of band, or earlier): the last ones first. */
    if (dp->key && !dp->has_ps && dp->sps_len && dp->pps_len && dp->sps_len + dp->pps_len + 8 <= RTP_HEADROOM) {
        uint8_t *p = dp->au - (dp->sps_len + dp->pps_len + 8);
        memcpy(p, "\0\0\0\1", 4);
        memcpy(p + 4, dp->sps, dp->sps_len);
        memcpy(p + 4 + dp->sps_len, "\0\0\0\1", 4);
        memcpy(p + 8 + dp->sps_len, dp->pps, dp->pps_len);
        dp->len += dp->sps_len + dp->pps_len + 8;
        dp->au = p;
    }
    memset(dp->au + dp->len, 0, RTP_PAD);
    return true;
}

static void depack_restart(struct rtp_depack *dp)
{
    dp->done = dp->started = dp->fu = false;
    dp->au = dp->buf + RTP_HEADROOM;
    dp->len = 0;
    dp->broken = dp->key = dp->has_ps = false;
}

/* One video packet. RTP_AU: a picture is ready in dp->au / dp->len (dp->key: a keyframe), until the
 * next call. */
static int depack_packet(struct rtp_depack *dp, const uint8_t *p, size_t n)
{
    if (dp->done)
        depack_restart(dp);
    size_t off, len;
    if (!rtp_header(p, n, &off, &len) || !len)
        return RTP_NONE;
    uint16_t seq = (uint16_t)(p[2] << 8 | p[3]);
    uint32_t ts = get32(p + 4), ssrc = get32(p + 8);
    bool marker = p[1] & 0x80;
    if (dp->seq_known && ssrc != dp->ssrc) { /* another sender, or it restarted */
        depack_restart(dp);
        dp->seq_known = false;
        dp->resync = true;
    }
    int16_t gap = dp->seq_known ? (int16_t)(seq - dp->next_seq) : 0;
    if (gap < 0 && gap > -1000)
        return RTP_NONE; /* late or repeated: its picture has been dealt with */
    if (dp->started && ts != dp->ts) {
        /* A new picture before the last one's marked end: that end is what's missing - or the sender
         * doesn't mark ends, and with no gap the picture is complete. */
        if (gap)
            dp->broken = true;
        if (depack_finish(dp))
            return RTP_AU_AGAIN; /* this packet again, once that picture is dealt with */
        depack_restart(dp);
    }
    if (gap) {
        dp->lost += gap > 0 ? (uint64_t)gap : 1;
        dp->broken = dp->resync = true;
    }
    dp->seq_known = true;
    dp->ssrc = ssrc;
    dp->next_seq = (uint16_t)(seq + 1);
    dp->ts = ts;
    dp->started = true;

    const uint8_t *pl = p + off;
    int type = pl[0] & 0x1f;
    if (type >= 1 && type <= 23) {
        depack_nal(dp, pl, len, true);
    } else if (type == 24) { /* STAP-A: several units, each after its 16-bit size */
        size_t at = 1;
        while (at + 2 < len) {
            size_t s = (size_t)pl[at] << 8 | pl[at + 1];
            at += 2;
            if (!s || at + s > len) {
                dp->broken = true;
                break;
            }
            depack_nal(dp, pl + at, s, true);
            at += s;
        }
    } else if (type == 28 && len > 2) { /* FU-A: one unit in pieces */
        bool start = pl[1] & 0x80, end = pl[1] & 0x40;
        if (start) {
            uint8_t hdr = (uint8_t)((pl[0] & 0xe0) | (pl[1] & 0x1f));
            depack_nal(dp, &hdr, 1, false);
            depack_append(dp, pl + 2, len - 2, NULL, 0);
            dp->fu = !end;
        } else if (dp->fu) {
            depack_append(dp, pl + 2, len - 2, NULL, 0);
            dp->fu = !end;
        } else {
            dp->broken = true; /* its start is missing */
        }
    } else {
        dp->broken = true; /* FU-B, STAP-B, MTAP: not used for live streams */
    }
    if (marker && depack_finish(dp))
        return RTP_AU;
    return RTP_NONE;
}

/* Exp-Golomb bit reader over an RBSP (emulation prevention bytes removed). */
struct bits { const uint8_t *p; size_t n, i; bool bad; };

static unsigned bits_u(struct bits *b, int k)
{
    unsigned v = 0;
    while (k--) {
        if (b->i >= b->n * 8) {
            b->bad = true;
            return 0;
        }
        v = v << 1 | (b->p[b->i / 8] >> (7 - b->i % 8) & 1);
        b->i++;
    }
    return v;
}

static unsigned bits_ue(struct bits *b)
{
    int z = 0;
    while (!b->bad && !bits_u(b, 1) && z < 32)
        z++;
    return z >= 32 ? (b->bad = true, 0) : ((1u << z) - 1 + bits_u(b, z));
}

static int bits_se(struct bits *b)
{
    unsigned v = bits_ue(b);
    return v & 1 ? (int)((v + 1) / 2) : -(int)(v / 2);
}

/* The picture size an SPS describes (cropping applied). */
static bool sps_size(const uint8_t *nal, size_t len, int *w, int *h)
{
    uint8_t rbsp[256];
    size_t n = 0;
    int zeros = 0;
    for (size_t i = 1; i < len && n < sizeof rbsp; i++) { /* after the NAL header */
        if (zeros >= 2 && nal[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = nal[i] ? 0 : zeros + 1;
        rbsp[n++] = nal[i];
    }
    struct bits b = { rbsp, n, 0, false };
    unsigned profile = bits_u(&b, 8);
    bits_u(&b, 16); /* constraint flags, level */
    bits_ue(&b);    /* seq_parameter_set_id */
    unsigned chroma = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        chroma = bits_ue(&b);
        if (chroma == 3)
            bits_u(&b, 1); /* separate_colour_plane_flag */
        bits_ue(&b);       /* bit depths */
        bits_ue(&b);
        bits_u(&b, 1);     /* qpprime_y_zero_transform_bypass_flag */
        if (bits_u(&b, 1)) /* scaling matrices */
            for (int i = 0; i < (chroma == 3 ? 12 : 8) && !b.bad; i++)
                if (bits_u(&b, 1))
                    for (int j = 0, last = 8, next = 8; j < (i < 6 ? 16 : 64) && !b.bad; j++) {
                        if (next)
                            next = (last + bits_se(&b) + 256) % 256;
                        last = next ? next : last;
                    }
    }
    bits_ue(&b); /* log2_max_frame_num_minus4 */
    unsigned poc = bits_ue(&b);
    if (poc == 0) {
        bits_ue(&b);
    } else if (poc == 1) {
        bits_u(&b, 1);
        bits_se(&b);
        bits_se(&b);
        for (unsigned i = 0, k = bits_ue(&b); i < k && !b.bad; i++)
            bits_se(&b);
    }
    bits_ue(&b);   /* max_num_ref_frames */
    bits_u(&b, 1); /* gaps_in_frame_num_value_allowed_flag */
    unsigned mbw = bits_ue(&b) + 1, mbh = bits_ue(&b) + 1, frames_only = bits_u(&b, 1);
    if (!frames_only)
        bits_u(&b, 1); /* mb_adaptive_frame_field_flag */
    bits_u(&b, 1);     /* direct_8x8_inference_flag */
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (bits_u(&b, 1)) {
        cl = bits_ue(&b);
        cr = bits_ue(&b);
        ct = bits_ue(&b);
        cb = bits_ue(&b);
    }
    unsigned ux = chroma == 1 || chroma == 2 ? 2 : 1, uy = (chroma == 1 ? 2 : 1) * (2 - frames_only);
    long ww = (long)mbw * 16 - (long)ux * (cl + cr), hh = (long)mbh * 16 * (2 - frames_only) - (long)uy * (ct + cb);
    if (b.bad || ww < 16 || hh < 16 || ww > 8192 || hh > 8192)
        return false;
    *w = (int)ww;
    *h = (int)hh;
    return true;
}

/* FFmpeg's libavcodec, loaded at run time as the NDI Advanced SDK does (no build dependency): only the
 * calls below, and the first fields of AVFrame and AVPacket, which have kept their places since FFmpeg 1. */
struct av_frame_head {
    uint8_t *data[8];
    int linesize[8];
    uint8_t **extended_data;
    int width, height, nb_samples, format;
};
struct av_packet_head { void *buf; int64_t pts, dts; uint8_t *data; int size; };
enum { AV_CODEC_H264 = 27, AV_YUV420P = 0, AV_YUV422P = 4, AV_YUVJ420P = 12, AV_YUVJ422P = 13 };

static struct {
    pthread_mutex_t mu;
    bool tried, ok;
    char name[32];
    const void *(*find_decoder)(int id);
    void *(*alloc_context)(const void *codec);
    int (*open)(void *ctx, const void *codec, void **opts);
    int (*send_packet)(void *ctx, const void *pkt);
    int (*receive_frame)(void *ctx, void *frame);
    void (*free_context)(void **ctx);
    void *(*packet_alloc)(void);
    void (*packet_free)(void **pkt);
    void *(*frame_alloc)(void);
    void (*frame_free)(void **frame);
    int (*dict_set)(void **dict, const char *key, const char *value, int flags);
    void (*dict_free)(void **dict);
} av = { .mu = PTHREAD_MUTEX_INITIALIZER };

static bool av_load(void)
{
    pthread_mutex_lock(&av.mu);
    if (!av.tried) {
        av.tried = true;
        static const char *const libs[] = { "libavcodec.so.61", "libavcodec.so.62", "libavcodec.so.60",
                                            "libavcodec.so.59" };
        void *lib = NULL;
        for (size_t i = 0; i < sizeof libs / sizeof *libs && !lib; i++)
            if ((lib = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL)))
                snprintf(av.name, sizeof av.name, "%s", libs[i]);
#define AV_SYM(f, s) (*(void **)&av.f = lib ? dlsym(lib, s) : NULL)
        av.ok = AV_SYM(find_decoder, "avcodec_find_decoder") && AV_SYM(alloc_context, "avcodec_alloc_context3") &&
                AV_SYM(open, "avcodec_open2") && AV_SYM(send_packet, "avcodec_send_packet") &&
                AV_SYM(receive_frame, "avcodec_receive_frame") && AV_SYM(free_context, "avcodec_free_context") &&
                AV_SYM(packet_alloc, "av_packet_alloc") && AV_SYM(packet_free, "av_packet_free") &&
                AV_SYM(frame_alloc, "av_frame_alloc") && AV_SYM(frame_free, "av_frame_free") &&
                AV_SYM(dict_set, "av_dict_set") && AV_SYM(dict_free, "av_dict_free");
#undef AV_SYM
        LOG("video: software H.264 decoding %s%s", av.ok ? "with " : "not available", av.ok ? av.name : "");
    }
    bool ok = av.ok;
    pthread_mutex_unlock(&av.mu);
    return ok;
}

struct swdec { void *ctx, *pkt, *frm; uint64_t decoded, fed; };

static void swdec_close(struct swdec *s)
{
    if (s->ctx)
        av.free_context(&s->ctx);
    if (s->pkt)
        av.packet_free(&s->pkt);
    if (s->frm)
        av.frame_free(&s->frm);
    memset(s, 0, sizeof *s);
}

static bool swdec_open(struct output *o, struct swdec *s)
{
    memset(s, 0, sizeof *s);
    if (!av_load())
        return false;
    const void *codec = av.find_decoder(AV_CODEC_H264);
    void *opts = NULL;
    s->ctx = codec ? av.alloc_context(codec) : NULL;
    s->pkt = av.packet_alloc();
    s->frm = av.frame_alloc();
    /* Each picture out as soon as it is decoded: no frame threads (each adds a frame of delay), no
     * reordering (live senders use no B-frames). */
    av.dict_set(&opts, "threads", "auto", 0);
    av.dict_set(&opts, "thread_type", "slice", 0);
    av.dict_set(&opts, "flags", "low_delay", 0);
    bool ok = s->ctx && s->pkt && s->frm && av.open(s->ctx, codec, &opts) == 0;
    av.dict_free(&opts);
    if (!ok) {
        LOG("video: output %d: software H.264 decoder setup failed", o->n);
        swdec_close(s);
        return false;
    }
    LOG("video: output %d: software H.264 decoding (%s)", o->n, av.name);
    return true;
}

/* One picture (Annex B, padded). False if the display can't show the decoded format. */
static bool swdec_decode(struct output *o, struct swdec *s, uint8_t *au, size_t len, int64_t sent, uint64_t recv_us)
{
    struct av_packet_head *pk = s->pkt;
    pk->data = au;
    pk->size = (int)len;
    s->fed++;
    if (av.send_packet(s->ctx, s->pkt) < 0)
        return true; /* a damaged picture: the decoder says so and carries on */
    bool shown = true;
    while (av.receive_frame(s->ctx, s->frm) == 0) {
        const struct av_frame_head *f = s->frm;
        bool is420 = f->format == AV_YUV420P || f->format == AV_YUVJ420P;
        if (is420 || f->format == AV_YUV422P || f->format == AV_YUVJ422P)
            shown = post_planar(o, f->data[0], f->data[1], f->data[2], f->linesize[0], f->linesize[1], f->width,
                                f->height, is420, sent, recv_us);
        else
            shown = false; /* 10-bit, 4:4:4... */
        s->decoded++;
    }
    return shown;
}

/* What an output receiving H.264 as RTP (or SRT) has open. */
struct h264_rx {
    int vfd, cfd, afd;       /* RTP: video, its RTCP, audio */
    struct rtp_depack dp;    /* the picture being put together */
    struct hwdec hw;
    struct swdec sw;
    bool hw_on, sw_on, hw_failed;
    bool chosen;             /* the decoder has been chosen (none if neither could be opened) */
    char dev[32];            /* the hardware decoder, "" = none found (yet) */
    int w, h;                /* from the SPS */
    int64_t sr_ntp;          /* RTP: last sender report: wall clock (100 ns UTC) at RTP time sr_rtp; 0 = none */
    uint32_t sr_rtp, sr_ssrc;
    uint64_t audio_ts;       /* RTP: audio timestamps, unwrapped */
    uint32_t audio_last;
    bool audio_known;
};

static void h264_rx_close(struct output *o, struct h264_rx *r)
{
    if (r->hw_on)
        hwdec_close(o, &r->hw);
    if (r->sw_on)
        swdec_close(&r->sw);
    r->hw_on = r->sw_on = false;
    for (int *fd = &r->vfd; fd <= &r->afd; fd++) {
        if (*fd >= 0)
            close(*fd);
        *fd = -1;
    }
}

/* A complete picture in r->dp (sent: its capture time, 100 ns UTC, or INT64_MAX). The decoder is chosen at
 * the first keyframe, when the size is known: the hardware one (Pi 3/4) if this display can show its
 * pictures, else libavcodec. kind: "H.264 RTP" or "H.264 SRT"; tag: "rtp" or "srt" (logs). vid gets the
 * picture size. False if nothing here decodes it; *shown: false if the display can't show what it decoded. */
static bool h264_picture(struct output *o, struct h264_rx *r, const char *kind, const char *tag, const char *src,
                         const char *from, char *vid, size_t vidn, int64_t sent, uint64_t recv_us, bool *shown)
{
    struct rtp_depack *dp = &r->dp;
    if (dp->new_sps) {
        int w, h;
        if (sps_size(dp->sps, dp->sps_len, &w, &h) && (w != r->w || h != r->h)) {
            LOG("%s: output %d: %dx%d H.264 from %s", tag, o->n, w, h, from);
            r->w = w;
            r->h = h;
            snprintf(vid, vidn, "%dx%d", w, h); /* the frame rate follows */
        }
        dp->new_sps = false;
    }
    if (!r->chosen && dp->key && r->w) {
        r->chosen = true;
        if (!*r->dev)
            hwdec_scan(r->dev, sizeof r->dev); /* its driver may have loaded after the player started */
        if (*r->dev && o->has_nv12 && !r->hw_failed)
            r->hw_on = hwdec_open(o, &r->hw, r->dev, r->w, r->h);
        if (!r->hw_on)
            r->sw_on = swdec_open(o, &r->sw);
        char buf[512], path[64];
        snprintf(buf, sizeof buf, "source=%s\ncodec=%s, %s\n", src, kind,
                 r->hw_on ? "hardware decoded" : r->sw_on ? "software decoded" : "cannot be decoded here");
        snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
        write_file_atomic(path, buf);
        if (!r->hw_on && !r->sw_on)
            LOG("%s: output %d: no H.264 decoder (no hardware decoder, no libavcodec)", tag, o->n);
    }
    *shown = true;
    if (r->hw_on) {
        r->hw.aspect = (double)r->w / r->h;
        if (!hwdec_queue(o, &r->hw, NULL, 0, dp->au, dp->len, dp->key, sent, recv_us)) {
            hwdec_close(o, &r->hw); /* software decoding from the next keyframe */
            r->hw_on = r->chosen = false;
            r->hw_failed = true;
            dp->resync = true;
        }
    } else if (r->sw_on) {
        *shown = swdec_decode(o, &r->sw, dp->au, dp->len, sent, recv_us);
    }
    return r->hw_on || r->sw_on;
}

/* Is the packet from the output's source IP (if it has one)? */
static bool rtp_from_ok(struct output *o, const struct sockaddr_in *from)
{
    struct in_addr want;
    return !*o->source_ip || inet_pton(AF_INET, o->source_ip, &want) != 1 || want.s_addr == from->sin_addr.s_addr;
}

/* RTCP: the video sender's report ties its timestamps to its wall clock. */
static void rtp_rtcp(struct h264_rx *r, const uint8_t *p, size_t n)
{
    while (n >= 4 && (p[0] >> 6) == 2) {
        size_t len = ((size_t)p[2] << 8 | p[3]) * 4 + 4;
        if (len > n)
            return;
        if (p[1] == 200 && len >= 28 && (!r->dp.seq_known || get32(p + 4) == r->dp.ssrc)) {
            uint64_t secs = get32(p + 8), frac = get32(p + 12);
            if (secs > 2208988800u) {
                r->sr_ntp = (int64_t)(secs - 2208988800u) * 10000000 + (int64_t)((frac * 10000000) >> 32);
                r->sr_rtp = get32(p + 16);
                r->sr_ssrc = get32(p + 4);
            }
        }
        p += len;
        n -= len;
    }
}

/* A picture's capture time (100 ns UTC) from the last sender report, else INT64_MAX. */
static int64_t rtp_sent(const struct h264_rx *r, uint32_t ts)
{
    if (!r->sr_ntp || r->sr_ssrc != r->dp.ssrc)
        return INT64_MAX;
    return r->sr_ntp + (int64_t)(int32_t)(ts - r->sr_rtp) * 10000000 / 90000;
}

/* Audio packets waiting on afd, played as one frame. */
/* (Received whether or not this output plays it, play: outputs following it may.) */
static void rtp_audio(struct output *o, struct h264_rx *r, float *abuf, size_t cap, bool play)
{
    uint8_t pkt[2048];
    size_t got = 0;
    int rate = 48000, ch = 2;
    for (int k = 0; k < 64; k++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(r->afd, pkt, sizeof pkt, 0, (struct sockaddr *)&from, &fl);
        size_t off, len;
        if (n < 0)
            break;
        if (!rtp_from_ok(o, &from) || !rtp_header(pkt, (size_t)n, &off, &len))
            continue;
        int pt = pkt[1] & 0x7f;
        int prate = pt == 10 || pt == 11 ? 44100 : 48000, pch = pt == 11 ? 1 : 2;
        uint32_t ts = get32(pkt + 4);
        r->audio_ts += r->audio_known ? (uint64_t)(int64_t)(int32_t)(ts - r->audio_last) : 0;
        r->audio_last = ts;
        r->audio_known = true;
        if (got && (prate != rate || pch != ch))
            break; /* the format changed: play what we have (the rest waits for the next call) */
        rate = prate;
        ch = pch;
        size_t frames = len / (2 * (size_t)ch);
        if (frames > cap - got)
            frames = cap - got;
        for (size_t i = 0; i < frames; i++)
            for (int c = 0; c < ch; c++) {
                const uint8_t *s = pkt + off + (i * (size_t)ch + (size_t)c) * 2;
                abuf[(size_t)c * cap + got + i] = (int16_t)(s[0] << 8 | s[1]) / 32768.0f;
            }
        got += frames;
        if (got == cap)
            break;
    }
    if (!got)
        return;
    NDIlib_audio_frame_v3_t a = {
        .sample_rate = rate, .no_channels = ch, .no_samples = (int)got,
        .timestamp = (int64_t)(r->audio_ts * 10000000 / (uint64_t)rate),
        .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)abuf,
        .channel_stride_in_bytes = (int)(cap * sizeof(float)),
    };
    if (play)
        audio_play(o, &a);
    share_audio(o, &a);
}

/* Receive the output's RTP stream until it is switched (returns switch_poll's result), or the display
 * goes away (0). splash_at: the previous stream's picture stays up until then, or the first frame. */
static int rtp_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on,
                    int stats_ms, uint64_t splash_at)
{
    uint32_t group;
    int port;
    char src[160];
    snprintf(src, sizeof src, "%s", o->target);
    if (!rtp_url(src, &group, &port))
        return 0;
    struct h264_rx r = { .vfd = -1, .cfd = -1, .afd = -1, .hw = { .fd = -1 }, .dp.resync = true };
    r.dp.buf = malloc(RTP_HEADROOM + RTP_MAX_AU + RTP_PAD);
    r.dp.au = r.dp.buf + RTP_HEADROOM;
    enum { ACAP = 4800 }; /* 100 ms per channel */
    float *abuf = malloc(ACAP * 2 * sizeof(float));
    uint8_t *pkt = malloc(65536);
    char from_s[64] = "", vid[64] = "";
    uint64_t start = now_ms(), last_switch = 0, last_sources = 0, last_stats = start, last_video = 0, last_open = 0;
    uint64_t last_fps = start, pictures = 0, stat_pictures = 0, stat_packets = 0;
    unsigned fps_pictures = 0;
    bool got = false, warned = false;
    int ret = 0;
    LOG("rtp: output %d: receiving %s", o->n, src);
    status_set(o, "searching", "", "", "");
    share_set_lost(o, true); /* until the first picture */
    while (running && r.dp.buf && abuf && pkt) {
        uint64_t now = now_ms();
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            break;
        if (now - last_switch >= 300) {
            last_switch = now;
            if ((ret = switch_poll(o, switch_seen)))
                break;
        }
        if (find && sources_owner(o) && now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            sources_publish(srcs, count);
            last_sources = now;
        }
        if (splash_at && !got && now >= splash_at) {
            request_splash(o);
            splash_at = 0;
        }
        /* Sockets: at the start, again after a failure (the network isn't up yet, the port is taken), and
         * after 10 s without video (joining the group again, in case a switch forgot it). */
        bool reopen = r.vfd >= 0 && now - last_video > 10000 && now - last_open > 10000;
        if ((r.vfd < 0 && now - last_open >= 2000) || reopen) {
            for (int *fd = &r.vfd; fd <= &r.afd; fd++) {
                if (*fd >= 0)
                    close(*fd);
                *fd = -1;
            }
            last_open = now;
            r.vfd = rtp_socket(group, port);
            if (r.vfd < 0) {
                /* No route for the group yet: the network isn't up (boot). Anything else: the port is taken. */
                bool no_net = errno == ENODEV || errno == ENETUNREACH || errno == EADDRNOTAVAIL;
                if (!warned)
                    LOG("rtp: output %d: cannot receive on port %d: %s (trying again)", o->n, port, strerror(errno));
                warned = true;
                char st[64];
                snprintf(st, sizeof st, "cannot receive on port %d", port);
                status_set(o, no_net ? "waiting for network" : st, no_net ? "" : src, "", "");
                usleep(100000);
                continue;
            }
            warned = false;
            r.cfd = rtp_socket(group, port + 1);
            r.afd = rtp_socket(group, port + 2); /* also without audio here: outputs following this one may play it */
        }

        struct pollfd pf[3] = { { .fd = r.vfd, .events = POLLIN }, { .fd = r.cfd, .events = POLLIN },
                                { .fd = r.afd, .events = POLLIN } };
        poll(pf, 3, r.hw_on && r.hw.fed > r.hw.decoded ? 4 : 20);
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        now = now_ms();

        for (int k = 0; k < 512 && r.vfd >= 0; k++) { /* everything waiting, before decoding anything */
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(r.vfd, pkt, 65536, 0, (struct sockaddr *)&from, &fl);
            if (n < 0)
                break;
            if (!rtp_from_ok(o, &from))
                continue;
            stat_packets++;
            if (!last_video || now - last_video > 1000) { /* the sender (again) */
                char a[INET_ADDRSTRLEN] = "";
                inet_ntop(AF_INET, &from.sin_addr, a, sizeof a);
                snprintf(from_s, sizeof from_s, "%s:%d", a, ntohs(from.sin_port));
                if (!got)
                    status_set(o, "connecting", src, from_s, "");
            }
            last_video = now;
            int res;
            while ((res = depack_packet(&r.dp, pkt, (size_t)n)) != RTP_NONE) {
                bool shown;
                if (h264_picture(o, &r, "H.264 RTP", "rtp", src, from_s, vid, sizeof vid, rtp_sent(&r, r.dp.ts),
                                 recv_us, &shown)) {
                    pictures++;
                    fps_pictures++;
                    if (!got) {
                        LOG("rtp: output %d: first picture after %llu ms", o->n, (unsigned long long)(now - start));
                        share_set_lost(o, false);
                    }
                    got = true;
                    splash_at = 0;
                    status_set(o, shown ? "playing" : "cannot display (format)", src, from_s, vid);
                } else {
                    status_set(o, "cannot decode H.264 here", src, from_s, "");
                }
                if (res == RTP_AU)
                    break;
            }
        }
        if (r.hw_on)
            hwdec_poll(o, &r.hw, 0);
        if (r.cfd >= 0 && (pf[1].revents & POLLIN))
            for (int k = 0; k < 16; k++) {
                struct sockaddr_in from;
                socklen_t fl = sizeof from;
                ssize_t n = recvfrom(r.cfd, pkt, 65536, 0, (struct sockaddr *)&from, &fl);
                if (n < 0)
                    break;
                if (rtp_from_ok(o, &from))
                    rtp_rtcp(&r, pkt, (size_t)n);
            }
        if (r.afd >= 0 && (pf[2].revents & POLLIN))
            rtp_audio(o, &r, abuf, ACAP, audio_on);
        if (audio_on && got && o->au.last_frame + 3000 < now && now - start > 3000 && o->au.pcm) {
            audio_close(o);
            audio_info(o, "no audio in this stream");
        }

        if (now - last_fps >= 2000) { /* the frame rate as received */
            snprintf(vid, sizeof vid, "%dx%d %.2f fps", r.w, r.h, fps_pictures * 1000.0 / (double)(now - last_fps));
            fps_pictures = 0;
            last_fps = now;
            pthread_mutex_lock(&share_mu);
            snprintf(o->share_url, sizeof o->share_url, "%s", from_s);
            snprintf(o->share_video, sizeof o->share_video, "%s", vid);
            pthread_mutex_unlock(&share_mu);
        }
        if (got && now - last_video > RTP_LOST_MS) {
            LOG("rtp: output %d: lost %s", o->n, src);
            share_set_lost(o, true);
            got = false;
            r.dp.resync = true;
            r.hw.need_key = true;
            request_splash(o);
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
            status_set(o, "searching", "", "", "");
        }
        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            LOG("rtp: output %d: %llu packets, %llu lost, %llu pictures in %.0f s%s", o->n,
                (unsigned long long)stat_packets, (unsigned long long)r.dp.lost,
                (unsigned long long)(pictures - stat_pictures), (now - last_stats) / 1000.0,
                (r.hw_on && r.hw.need_key) || r.dp.resync ? ", waiting for a keyframe" : "");
            stat_packets = 0;
            r.dp.lost = 0;
            stat_pictures = pictures;
            last_stats = now;
        }
    }
    h264_rx_close(o, &r);
    audio_close(o);
    free(r.dp.buf);
    free(abuf);
    free(pkt);
    return ret;
}

/* ------------------------------------------------------------------ H.264 over SRT */

/* An output whose stream is "srt://host:port" calls that SRT sender: another PiNDI's input sent as H.264
 * SRT, or OBS, ffmpeg, vMix, hardware encoders. "srt://:port" listens instead, for a sender to call this
 * device. ?passphrase=...&latency=<ms>&streamid=... as ffmpeg and VLC write them (latency: SRT's default
 * 120 ms; the larger of the two ends' counts). SRT sends lost packets again within the latency, so it
 * crosses Wi-Fi, routed networks and the internet; what still doesn't arrive in time is dropped, and the
 * picture then waits for the next keyframe. The stream is an MPEG transport stream: H.264 (no B-frames,
 * as live encoders send) decoded as for RTP, audio as SMPTE 302M PCM (PiNDI senders), or AAC with
 * libavcodec. A PiNDI sender's timestamps are its capture times (it says so in the SDT): the latency
 * figure. libsrt is loaded at run time. */

#define TS_PES_MAX 65536
#define SRT_ACAP 16384 /* audio frames per channel decoded at once: a whole 302M PES */
enum { SRTS_CONNECTED = 5, SRTO_RCVSYN = 2, SRTO_LATENCY = 23, SRTO_PASSPHRASE = 26, SRTO_CONNTIMEO = 36,
       SRTO_STREAMID = 46, SRT_EPOLL_IN = 1, SRT_EPOLL_ERR = 8 };

struct srt_url {
    bool listen;
    char host[128];
    int port;
    char passphrase[80];
    int latency; /* ms, -1: libsrt's default (120) */
    char streamid[128];
};

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "srt://[host]:port[?key=value&...]": no host (or "@", "0.0.0.0") listens, a host is called; mode=listener
 * or caller says so explicitly. Values may be %-encoded. Other keys (ffmpeg has many) are ignored. */
static bool srt_parse(const char *s, struct srt_url *u, const char **err)
{
    memset(u, 0, sizeof *u);
    u->latency = -1;
    *err = "not an srt:// address";
    if (strncasecmp(s, "srt://", 6))
        return false;
    s += 6;
    if (*s == '@')
        s++;
    const char *q = strchr(s, '?');
    size_t hl = q ? (size_t)(q - s) : strlen(s);
    const char *colon = memrchr(s, ':', hl);
    *err = "no port (srt://host:port, or srt://:port to listen)";
    if (!colon || (size_t)(colon - s) >= sizeof u->host)
        return false;
    memcpy(u->host, s, (size_t)(colon - s));
    u->host[colon - s] = 0;
    char *end;
    long port = strtol(colon + 1, &end, 10);
    if (end != s + hl || port < 1 || port > 65535)
        return false;
    u->port = (int)port;
    u->listen = !*u->host || !strcmp(u->host, "0.0.0.0");
    for (const char *p = q ? q + 1 : NULL; p && *p;) {
        const char *amp = strchr(p, '&'), *eq = strchr(p, '=');
        size_t kl = (size_t)((amp ? amp : p + strlen(p)) - p);
        char key[24], val[160];
        size_t vn = 0;
        if (eq && eq < p + kl && (size_t)(eq - p) < sizeof key) {
            memcpy(key, p, (size_t)(eq - p));
            key[eq - p] = 0;
            for (const char *v = eq + 1; v < p + kl && vn + 1 < sizeof val; v++) {
                if (*v == '%' && v + 2 < p + kl + 1 && hexval(v[1]) >= 0 && hexval(v[2]) >= 0) {
                    val[vn++] = (char)(hexval(v[1]) * 16 + hexval(v[2]));
                    v += 2;
                } else {
                    val[vn++] = *v;
                }
            }
            val[vn] = 0;
            if (!strcasecmp(key, "passphrase")) {
                *err = "the passphrase must be 10 to 79 characters";
                if (vn < 10 || vn > 79)
                    return false;
                memcpy(u->passphrase, val, vn + 1);
            } else if (!strcasecmp(key, "latency")) {
                long l = strtol(val, &end, 10);
                *err = "the latency must be 20 to 8000 ms";
                if (*end || l < 20 || l > 8000)
                    return false;
                u->latency = (int)l;
            } else if (!strcasecmp(key, "streamid")) {
                snprintf(u->streamid, sizeof u->streamid, "%.127s", val);
            } else if (!strcasecmp(key, "mode")) {
                *err = "mode must be listener or caller";
                if (strcasecmp(val, "listener") && strcasecmp(val, "caller"))
                    return false;
                u->listen = !strcasecmp(val, "listener");
            }
        }
        p = amp ? amp + 1 : NULL;
    }
    *err = "a caller needs the sender's address (srt://host:port)";
    if (!u->listen && !*u->host)
        return false;
    return true;
}

/* libsrt, loaded at run time: SRT is optional (install.sh installs it when it can). */
static struct {
    pthread_mutex_t mu;
    bool tried, ok;
    char name[32];
    int (*startup)(void);
    int (*create_socket)(void);
    int (*setsockflag)(int s, int opt, const void *val, int len);
    int (*bind)(int s, const struct sockaddr *a, int len);
    int (*listen)(int s, int backlog);
    int (*accept)(int s, struct sockaddr *a, int *len);
    int (*connect)(int s, const struct sockaddr *a, int len);
    int (*recvmsg)(int s, char *buf, int len);
    int (*close)(int s);
    int (*getsockstate)(int s);
    const char *(*getlasterror_str)(void);
    int (*getlasterror)(int *errno_loc);
    int (*epoll_create)(void);
    int (*epoll_add_usock)(int eid, int s, const int *events);
    int (*epoll_wait)(int eid, int *rd, int *rn, int *wr, int *wn, int64_t ms, int *lrd, int *lrn, int *lwr,
                      int *lwn);
    int (*epoll_release)(int eid);
    int (*bstats)(int s, void *perf, int clear);
    void (*setloglevel)(int level);
    int (*getrejectreason)(int s);              /* optional (SRT 1.3.4) */
    const char *(*rejectreason_str)(int reason);
} srt = { .mu = PTHREAD_MUTEX_INITIALIZER };

static bool srt_load(void)
{
    pthread_mutex_lock(&srt.mu);
    if (!srt.tried) {
        srt.tried = true;
        static const char *const libs[] = { "libsrt-gnutls.so.1.5", "libsrt.so.1.5", "libsrt-openssl.so.1.5",
                                            "libsrt-gnutls.so.1.4", "libsrt.so.1.4" };
        void *lib = NULL;
        for (size_t i = 0; i < sizeof libs / sizeof *libs && !lib; i++)
            if ((lib = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL)))
                snprintf(srt.name, sizeof srt.name, "%s", libs[i]);
#define SRT_SYM(f) (*(void **)&srt.f = lib ? dlsym(lib, "srt_" #f) : NULL)
        srt.ok = SRT_SYM(startup) && SRT_SYM(create_socket) && SRT_SYM(setsockflag) && SRT_SYM(bind) &&
                 SRT_SYM(listen) && SRT_SYM(accept) && SRT_SYM(connect) && SRT_SYM(recvmsg) && SRT_SYM(close) &&
                 SRT_SYM(getsockstate) && SRT_SYM(getlasterror_str) && SRT_SYM(getlasterror) &&
                 SRT_SYM(epoll_create) && SRT_SYM(epoll_add_usock) && SRT_SYM(epoll_wait) &&
                 SRT_SYM(epoll_release) && SRT_SYM(bstats) && SRT_SYM(setloglevel);
        SRT_SYM(getrejectreason);
        SRT_SYM(rejectreason_str);
#undef SRT_SYM
        if (srt.ok) {
            srt.setloglevel(2); /* LOG_CRIT: failures are logged here, once, not at each try */
            srt.ok = srt.startup() >= 0;
        }
        LOG("srt: %s%s", srt.ok ? "with " : "not available (no libsrt)", srt.ok ? srt.name : "");
    }
    bool ok = srt.ok;
    pthread_mutex_unlock(&srt.mu);
    return ok;
}

/* The start of SRT_TRACEBSTATS, which has kept its place since SRT 1.3 (only totals are used). */
struct srt_stats_head {
    int64_t ms, sent, recv;
    int snd_loss, rcv_loss, retrans, sent_ack, recv_ack, sent_nak, recv_nak;
    int64_t snd_duration;
    int snd_drop, rcv_drop, rcv_undecrypt;
};

/* An SRT socket for u, not blocking: options both ends must agree on, set before connecting. -1 on failure. */
static int srt_socket(const struct srt_url *u)
{
    int s = srt.create_socket();
    if (s < 0)
        return -1;
    bool no = false;
    int ms = 3000;
    if (srt.setsockflag(s, SRTO_RCVSYN, &no, sizeof no) < 0 ||
        srt.setsockflag(s, SRTO_CONNTIMEO, &ms, sizeof ms) < 0 ||
        (u->latency >= 0 && srt.setsockflag(s, SRTO_LATENCY, &u->latency, sizeof u->latency) < 0) ||
        (*u->passphrase && srt.setsockflag(s, SRTO_PASSPHRASE, u->passphrase, (int)strlen(u->passphrase)) < 0) ||
        (*u->streamid && !u->listen &&
         srt.setsockflag(s, SRTO_STREAMID, u->streamid, (int)strlen(u->streamid)) < 0)) {
        srt.close(s);
        return -1;
    }
    return s;
}

/* Why a call failed: the sender's rejection (wrong passphrase...), else the last error. */
static const char *srt_why(int s)
{
    int r = srt.getrejectreason ? srt.getrejectreason(s) : 0;
    if (r == 6) /* SRT_REJ_BADSECRET */
        return "wrong or missing passphrase";
    if (r == 13) /* SRT_REJ_UNSECURE */
        return "a passphrase is needed on both ends, or neither";
    if (r > 1 && srt.rejectreason_str)
        return srt.rejectreason_str(r);
    return srt.getlasterror_str();
}

/* A transport stream (ISO 13818-1), as far as needed here: PAT, PMT and SDT; one H.264 and one audio
 * elementary stream. */
enum { TS_NONE, TS_VIDEO, TS_VIDEO_AGAIN, TS_AUDIO, TS_AUDIO_AGAIN }; /* AGAIN: pass the same packet again */
enum { TA_NONE, TA_S302M, TA_AAC, TA_OTHER };

struct ts_pes {
    int pid;            /* -1: none */
    uint8_t cc;
    bool cc_known;
    bool on;            /* in a PES packet */
    size_t want, got;   /* its payload bytes (want 0: until the next one starts) */
    int64_t pts;        /* 90 kHz, of the PES being put together; -1 = none */
};

struct ts_demux {
    int pmt_pid;
    struct ts_pes v, a;
    int video_type, audio_type; /* the PMT's stream_type; TA_ */
    char audio_name[24];
    bool pindi;                 /* the SDT names PiNDI as provider: PTS are capture times (UTC) */
    char service[64];
    uint8_t *abuf;              /* the audio PES being put together */
    size_t alen;
    int64_t done_pts;           /* the PTS of the PES just completed */
    uint64_t cc_errors;
    uint8_t part[188];          /* a packet split between messages */
    size_t part_n;
};

static void ts_reset(struct ts_demux *t)
{
    t->v.on = t->a.on = t->v.cc_known = t->a.cc_known = false;
    t->part_n = 0;
}

static int64_t ts_pts(const uint8_t *p)
{
    return (int64_t)(p[0] >> 1 & 7) << 30 | (int64_t)p[1] << 22 | (int64_t)(p[2] >> 1) << 15 | (int64_t)p[3] << 7 |
           p[4] >> 1;
}

/* A PSI section from a packet's payload (pointer field first); its length up to the CRC, 0 if it isn't
 * table tid or doesn't fit the packet (PiNDI's and most encoders' sections fit one). */
static size_t ts_section(const uint8_t *pl, size_t n, int tid, const uint8_t **sec)
{
    if (!n || (size_t)pl[0] + 1 + 3 > n)
        return 0;
    const uint8_t *s = pl + 1 + pl[0];
    size_t len = (size_t)(s[1] & 0x0f) << 8 | s[2];
    if (s[0] != tid || len < 9 || s + 3 + len > pl + n)
        return 0;
    *sec = s;
    return 3 + len - 4;
}

static void ts_psi(struct ts_demux *t, int pid, const uint8_t *pl, size_t n)
{
    const uint8_t *s;
    size_t len;
    if (pid == 0 && (len = ts_section(pl, n, 0x00, &s))) {
        for (size_t i = 8; i + 4 <= len; i += 4) {
            int prog = s[i] << 8 | s[i + 1], pmt = (s[i + 2] & 0x1f) << 8 | s[i + 3];
            if (prog) { /* the first program */
                if (pmt != t->pmt_pid)
                    t->v.pid = t->a.pid = -1;
                t->pmt_pid = pmt;
                break;
            }
        }
    } else if (pid == t->pmt_pid && (len = ts_section(pl, n, 0x02, &s)) && len >= 12) {
        int vpid = -1, apid = -1, vtype = 0, atype = TA_NONE, rank = 0;
        const char *aname = "";
        for (size_t i = 12 + ((size_t)(s[10] & 0x0f) << 8 | s[11]); i + 5 <= len;) {
            int type = s[i], epid = (s[i + 1] & 0x1f) << 8 | s[i + 2];
            size_t il = (size_t)(s[i + 3] & 0x0f) << 8 | s[i + 4];
            const uint8_t *d = s + i + 5;
            bool bssd = false, ac3 = type == 0x81;
            for (size_t k = 0; k + 2 <= il && i + 5 + k + 2 + d[k + 1] <= len; k += 2 + d[k + 1]) {
                bssd |= d[k] == 0x05 && d[k + 1] >= 4 && !memcmp(d + k + 2, "BSSD", 4);
                ac3 |= d[k] == 0x6a || d[k] == 0x7a; /* AC-3, E-AC-3 */
            }
            if (vpid < 0 && type == 0x1b) { /* H.264 */
                vpid = epid;
                vtype = type;
            } else if (vpid < 0 && !vtype && (type == 0x24 || type == 0x02 || type == 0x10)) {
                vtype = type; /* HEVC, MPEG-2, MPEG-4 video: said not to play */
            }
            /* Audio: 302M, else AAC, else whatever there is (said not to play). */
            int r = bssd ? 3 : type == 0x0f ? 2 : ac3 || type == 0x03 || type == 0x04 || type == 0x11 ? 1 : 0;
            if (r > rank) {
                rank = r;
                apid = epid;
                atype = r == 3 ? TA_S302M : r == 2 ? TA_AAC : TA_OTHER;
                aname = ac3 ? "AC-3" : type == 0x11 ? "AAC (LATM)" : r == 1 ? "MPEG audio" : "";
            }
            i += 5 + il;
        }
        if (vpid != t->v.pid) {
            t->v.pid = vpid;
            t->v.on = t->v.cc_known = false;
        }
        if (apid != t->a.pid) {
            t->a.pid = apid;
            t->a.on = t->a.cc_known = false;
        }
        t->video_type = vtype;
        t->audio_type = atype;
        snprintf(t->audio_name, sizeof t->audio_name, "%s", aname);
    } else if (pid == 0x11 && (len = ts_section(pl, n, 0x42, &s))) {
        for (size_t i = 11; i + 5 <= len;) { /* services */
            size_t dl = (size_t)(s[i + 3] & 0x0f) << 8 | s[i + 4];
            for (size_t k = i + 5; k + 2 <= i + 5 + dl && k + 2 + s[k + 1] <= len; k += 2 + s[k + 1]) {
                if (s[k] != 0x48 || s[k + 1] < 3)
                    continue;
                size_t pl_ = s[k + 3], nl = k + 4 + pl_ < len ? s[k + 4 + pl_] : 0;
                if (4 + pl_ + 1 + nl > (size_t)s[k + 1] + 2)
                    continue;
                t->pindi = pl_ == 5 && !memcmp(s + k + 4, "PiNDI", 5);
                snprintf(t->service, sizeof t->service, "%.*s", (int)nl, (const char *)s + k + 5 + pl_);
                return;
            }
            i += 5 + dl;
        }
    }
}

/* A complete H.264 PES: what depack_nal notes of each NAL unit, then whether it is worth decoding. */
static bool ts_video_done(struct rtp_depack *dp)
{
    const uint8_t *d = dp->au;
    size_t len = dp->len, i = 0;
    while (i + 3 < len) {
        while (i + 3 < len && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1))
            i++;
        if (i + 3 >= len)
            break;
        size_t s = i + 3, e = s;
        while (e + 3 <= len && !(d[e] == 0 && d[e + 1] == 0 && d[e + 2] == 1))
            e++;
        if (e + 3 > len)
            e = len;
        i = e;
        while (e > s && d[e - 1] == 0)
            e--;
        if (e == s)
            continue;
        int type = d[s] & 0x1f;
        size_t n = e - s;
        dp->key |= type == 5;
        if (type == 7 && n <= sizeof dp->sps) {
            if (n != dp->sps_len || memcmp(dp->sps, d + s, n))
                dp->new_sps = true;
            memcpy(dp->sps, d + s, n);
            dp->sps_len = n;
            dp->has_ps = dp->pps_len > 0;
        } else if (type == 8 && n <= sizeof dp->pps) {
            memcpy(dp->pps, d + s, n);
            dp->pps_len = n;
            dp->has_ps = dp->sps_len > 0;
        }
    }
    return depack_finish(dp);
}

/* One TS packet. TS_VIDEO: a picture is ready in dp (until the next call); TS_AUDIO: an audio PES in
 * t->abuf / t->alen; both with t->done_pts. */
static int ts_packet(struct ts_demux *t, struct rtp_depack *dp, const uint8_t *p)
{
    if (p[0] != 0x47 || (p[1] & 0x80)) /* not a packet; transport error */
        return TS_NONE;
    bool pusi = p[1] & 0x40;
    int pid = (p[1] & 0x1f) << 8 | p[2], afc = p[3] >> 4 & 3;
    size_t off = 4;
    bool disc = false;
    if (afc & 2) {
        off += 1 + (size_t)p[4];
        disc = p[4] && (p[5] & 0x80); /* the sender says the counter jumps */
    }
    if (!(afc & 1) || off >= 188)
        return TS_NONE;
    const uint8_t *pl = p + off;
    size_t n = 188 - off;
    if (pid == 0 || pid == 0x11 || pid == t->pmt_pid) {
        if (pusi)
            ts_psi(t, pid, pl, n);
        return TS_NONE;
    }
    bool video = pid == t->v.pid;
    struct ts_pes *s = video ? &t->v : pid == t->a.pid ? &t->a : NULL;
    if (!s)
        return TS_NONE;
    uint8_t cc = p[3] & 15;
    if (s->cc_known && cc == s->cc && !disc)
        return TS_NONE; /* sent twice */
    bool gap = s->cc_known && cc != ((s->cc + 1) & 15) && !disc;
    if (pusi && s->on) { /* the previous PES ends here */
        s->on = false;
        t->done_pts = s->pts;
        if (video) {
            if (gap || s->want)
                dp->broken = true; /* its end is missing */
            if (ts_video_done(dp))
                return TS_VIDEO_AGAIN;
        } else if (!gap && !s->want) {
            return TS_AUDIO_AGAIN;
        }
    }
    s->cc = cc;
    s->cc_known = true;
    if (gap) {
        t->cc_errors++;
        if (video) {
            dp->broken |= s->on;
            dp->resync = true;
        } else {
            s->on = false;
        }
    }
    if (pusi) {
        if (n < 9 || pl[0] || pl[1] || pl[2] != 1 || (size_t)9 + pl[8] > n)
            return TS_NONE;
        size_t plen = (size_t)pl[4] << 8 | pl[5], hl = 9 + (size_t)pl[8];
        s->pts = (pl[7] & 0x80) && pl[8] >= 5 ? ts_pts(pl + 9) : -1;
        s->want = plen ? (plen + 6 > hl ? plen + 6 - hl : 0) : 0;
        if (plen && !s->want)
            return TS_NONE;
        s->got = 0;
        s->on = true;
        if (video)
            depack_restart(dp);
        else
            t->alen = 0;
        pl += hl;
        n -= hl;
    }
    if (!s->on)
        return TS_NONE;
    if (s->want && s->got + n > s->want)
        n = s->want - s->got;
    if (video) {
        depack_append(dp, pl, n, NULL, 0);
    } else if (t->alen + n <= TS_PES_MAX) {
        memcpy(t->abuf + t->alen, pl, n);
        t->alen += n;
    } else {
        s->on = false;
        return TS_NONE;
    }
    s->got += n;
    if (s->want && s->got >= s->want) {
        s->on = false;
        t->done_pts = s->pts;
        return video ? (ts_video_done(dp) ? TS_VIDEO : TS_NONE) : TS_AUDIO;
    }
    return TS_NONE;
}

static uint8_t rev8(uint8_t b)
{
    b = (uint8_t)((b & 0xf0) >> 4 | (b & 0x0f) << 4);
    b = (uint8_t)((b & 0xcc) >> 2 | (b & 0x33) << 2);
    return (uint8_t)((b & 0xaa) >> 1 | (b & 0x55) << 1);
}

/* SMPTE 302M (AES3 in a transport stream: 2 to 8 channels of 16, 20 or 24 bits, bit-reversed) to planar
 * float, cap frames per channel: the frames decoded, *ch the channels. */
static int s302m_decode(const uint8_t *p, size_t n, float *out, size_t cap, int *ch)
{
    if (n < 4)
        return 0;
    uint32_t h = get32(p);
    size_t size = h >> 16;
    int c = (int)(h >> 14 & 3) * 2 + 2, bits = (int)(h >> 4 & 3) * 4 + 16;
    if (size + 4 > n || bits > 24)
        return 0;
    size_t block = bits == 16 ? 5 : bits == 20 ? 6 : 7, pairs = (size_t)c / 2; /* bytes per channel pair */
    size_t frames = size / (block * pairs);
    if (frames > cap)
        frames = cap;
    p += 4;
    for (size_t f = 0; f < frames; f++)
        for (size_t k = 0; k < pairs; k++, p += block) {
            uint32_t a, b; /* left-aligned in 32 bits */
            if (bits == 16) {
                a = (uint32_t)(rev8(p[1]) << 8 | rev8(p[0])) << 16;
                b = (uint32_t)(rev8(p[4] & 0xf0) << 12 | rev8(p[3]) << 4 | rev8(p[2]) >> 4) << 16;
            } else if (bits == 20) {
                a = (uint32_t)rev8(p[2] & 0xf0) << 28 | (uint32_t)rev8(p[1]) << 20 | (uint32_t)rev8(p[0]) << 12;
                b = (uint32_t)rev8(p[5] & 0xf0) << 28 | (uint32_t)rev8(p[4]) << 20 | (uint32_t)rev8(p[3]) << 12;
            } else {
                a = (uint32_t)rev8(p[2]) << 24 | (uint32_t)rev8(p[1]) << 16 | (uint32_t)rev8(p[0]) << 8;
                b = (uint32_t)rev8(p[6] & 0xf0) << 28 | (uint32_t)rev8(p[5]) << 20 | (uint32_t)rev8(p[4]) << 12 |
                    (uint32_t)rev8(p[3] & 0x0f) << 4;
            }
            out[k * 2 * cap + f] = (float)(int32_t)a / 2147483648.0f;
            out[(k * 2 + 1) * cap + f] = (float)(int32_t)b / 2147483648.0f;
        }
    *ch = c;
    return (int)frames;
}

/* AAC (ADTS) through libavcodec, when it is there. */
struct adec { void *ctx, *pkt, *frm; bool tried; };

static void adec_close(struct adec *a)
{
    if (a->ctx)
        av.free_context(&a->ctx);
    if (a->pkt)
        av.packet_free(&a->pkt);
    if (a->frm)
        av.frame_free(&a->frm);
    memset(a, 0, sizeof *a);
}

static bool adec_open(struct adec *a)
{
    if (a->tried)
        return a->ctx != NULL;
    a->tried = true;
    if (!av_load())
        return false;
    const void *codec = av.find_decoder(0x15002); /* AV_CODEC_ID_AAC */
    a->ctx = codec ? av.alloc_context(codec) : NULL;
    a->pkt = av.packet_alloc();
    a->frm = av.frame_alloc();
    if (!a->ctx || !a->pkt || !a->frm || av.open(a->ctx, codec, NULL) < 0) {
        adec_close(a);
        a->tried = true;
        return false;
    }
    return true;
}

/* ADTS frames to planar float: frames per channel decoded, *ch and *rate from the headers. */
static int adec_decode(struct adec *a, uint8_t *p, size_t n, float *out, size_t cap, int *ch, int *rate)
{
    static const int rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000 };
    size_t got = 0;
    while (n >= 7 && p[0] == 0xff && (p[1] & 0xf6) == 0xf0) {
        size_t fl = (size_t)(p[3] & 3) << 11 | (size_t)p[4] << 3 | p[5] >> 5;
        int ri = p[2] >> 2 & 15, cfg = (p[2] & 1) << 2 | p[3] >> 6;
        if (fl < 7 || fl > n || ri >= 12 || !cfg)
            break;
        int c = cfg == 7 ? 8 : cfg;
        if (got && (c != *ch || rates[ri] != *rate))
            break; /* the format changed: the rest is lost (it hardly ever does) */
        *ch = c;
        *rate = rates[ri];
        struct av_packet_head *pk = a->pkt;
        pk->data = p;
        pk->size = (int)fl;
        if (av.send_packet(a->ctx, a->pkt) >= 0)
            while (av.receive_frame(a->ctx, a->frm) == 0) {
                const struct av_frame_head *f = a->frm;
                if (f->format != 8 /* AV_SAMPLE_FMT_FLTP */)
                    continue;
                size_t k = (size_t)f->nb_samples < cap - got ? (size_t)f->nb_samples : cap - got;
                for (int i = 0; i < c && i < 8; i++)
                    memcpy(out + (size_t)i * cap + got, f->data[i], k * sizeof(float));
                got += k;
            }
        p += fl;
        n -= fl;
    }
    return (int)got;
}

/* A PiNDI sender's PTS (its capture time: UTC, 90 kHz, modulo 2^33) as 100 ns UTC; INT64_MAX if the
 * clocks are more than a minute apart. */
static int64_t ts_utc(int64_t pts)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t now = (int64_t)ts.tv_sec * 10000000 + ts.tv_nsec / 100;
    int64_t d = (now * 9 / 1000 - pts) & 0x1ffffffffLL;
    if (d >= 1LL << 32)
        d -= 1LL << 33; /* a little ahead: the clocks differ */
    if (d < -90000 * 60 || d > 90000 * 60)
        return INT64_MAX;
    return now - d * 1000 / 9;
}

/* What an output receiving SRT has. */
struct srt_rx {
    struct output *o;
    struct h264_rx r;
    struct ts_demux t;
    struct adec aac;
    const char *src;
    char from[64], vid[64];
    bool audio_on, got, audio_said;
    uint64_t start, last_video, pictures, fps_pictures, splash_at;
    float *abuf;
    int64_t a_pts, a_last; /* audio PTS, unwrapped */
    bool a_known;
};

static void srt_audio(struct srt_rx *x)
{
    struct output *o = x->o;
    struct ts_demux *t = &x->t;
    int ch = 2, rate = 48000, frames = 0;
    if (t->audio_type == TA_S302M) {
        frames = s302m_decode(t->abuf, t->alen, x->abuf, SRT_ACAP, &ch);
    } else if (t->audio_type == TA_AAC && adec_open(&x->aac)) {
        frames = adec_decode(&x->aac, t->abuf, t->alen, x->abuf, SRT_ACAP, &ch, &rate);
    } else if (!x->audio_said && x->audio_on) {
        x->audio_said = true;
        LOG("srt: output %d: %s audio cannot be played here%s", o->n,
            t->audio_type == TA_AAC ? "AAC" : *t->audio_name ? t->audio_name : "this",
            t->audio_type == TA_AAC ? " (it needs libavcodec)" : "");
        audio_info(o, "%s audio: not supported", t->audio_type == TA_AAC ? "AAC" : t->audio_name);
    }
    if (frames <= 0)
        return;
    if (t->done_pts >= 0) {
        x->a_pts += x->a_known ? ((t->done_pts - x->a_last + (1LL << 32)) & 0x1ffffffffLL) - (1LL << 32) : 0;
        x->a_last = t->done_pts;
        x->a_known = true;
    }
    NDIlib_audio_frame_v3_t a = {
        .sample_rate = rate, .no_channels = ch, .no_samples = frames, .timestamp = x->a_pts * 1000 / 9,
        .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)x->abuf,
        .channel_stride_in_bytes = (int)(SRT_ACAP * sizeof(float)),
    };
    if (x->audio_on)
        audio_play(o, &a);
    share_audio(o, &a);
}

/* One TS packet through the demuxer, and what it completes on to the decoder or the speakers. */
static void srt_ts(struct srt_rx *x, const uint8_t *p, uint64_t recv_us, uint64_t now)
{
    struct output *o = x->o;
    int res;
    while ((res = ts_packet(&x->t, &x->r.dp, p)) != TS_NONE) {
        if (res == TS_AUDIO || res == TS_AUDIO_AGAIN) {
            srt_audio(x); /* also without audio here: outputs following this one may play it */
        } else {
            x->last_video = now;
            int64_t sent = x->t.pindi && x->t.done_pts >= 0 ? ts_utc(x->t.done_pts) : INT64_MAX;
            bool shown;
            if (h264_picture(o, &x->r, "H.264 SRT", "srt", x->src, x->from, x->vid, sizeof x->vid, sent, recv_us,
                             &shown)) {
                x->pictures++;
                x->fps_pictures++;
                if (!x->got) {
                    LOG("srt: output %d: first picture after %llu ms%s%s", o->n,
                        (unsigned long long)(now - x->start), *x->t.service ? ", from " : "", x->t.service);
                    share_set_lost(o, false);
                }
                x->got = true;
                x->splash_at = 0;
                status_set(o, shown ? "playing" : "cannot display (format)", x->src, x->from, x->vid);
            } else {
                status_set(o, "cannot decode H.264 here", x->src, x->from, "");
            }
        }
        if (res == TS_VIDEO || res == TS_AUDIO)
            break;
    }
}

/* An SRT message: its TS packets (one cut between messages is put back together). */
static void srt_message(struct srt_rx *x, const uint8_t *m, size_t n, uint64_t recv_us, uint64_t now)
{
    struct ts_demux *t = &x->t;
    size_t at = 0;
    if (t->part_n) {
        size_t k = 188 - t->part_n < n ? 188 - t->part_n : n;
        memcpy(t->part + t->part_n, m, k);
        t->part_n += k;
        at = k;
        if (t->part_n < 188)
            return;
        srt_ts(x, t->part, recv_us, now);
        t->part_n = 0;
    }
    while (at < n) {
        if (m[at] != 0x47) {
            at++; /* find the next packet */
        } else if (at + 188 <= n) {
            srt_ts(x, m + at, recv_us, now);
            at += 188;
        } else {
            memcpy(t->part, m + at, n - at);
            t->part_n = n - at;
            break;
        }
    }
}

/* Receive an SRT stream (url: the output's own srt:// stream, or a PiNDI sender's offer) until it is switched
 * (returns switch_poll's result), or the display goes away (0). splash_at: the previous stream's picture stays
 * up until then, or the first frame. shown: the name in the status (NULL: from the url). offer: a PiNDI
 * sender's offer, taken instead of its NDI stream: given up (-1) when it fails, so NDI takes over again. */
static int srt_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on,
                    int stats_ms, uint64_t splash_at, const char *url, const char *shown, bool offer)
{
    char src[200];
    if (shown)
        snprintf(src, sizeof src, "%s", shown);
    else
        stream_shown(url, src, sizeof src);
    struct srt_url u;
    const char *err;
    bool url_ok = srt_parse(url, &u, &err), lib_ok = url_ok && srt_load();
    int ret = 0;
    if (offer && (!url_ok || !lib_ok))
        return -1;
    if (!url_ok || !lib_ok) { /* nothing to do until the stream is switched */
        if (!url_ok)
            LOG("srt: output %d: \"%s\": %s", o->n, src, err);
        status_set(o, url_ok ? "cannot receive SRT: libsrt is not installed" : "cannot use this SRT address", src,
                   "", "");
        while (running && !ret) {
            pthread_mutex_lock(&o->lock);
            bool usable = o->usable;
            pthread_mutex_unlock(&o->lock);
            if (!usable)
                break;
            ret = switch_poll(o, switch_seen);
            usleep(300000);
        }
        return ret;
    }
    static struct srt_rx zero;
    struct srt_rx *x = malloc(sizeof *x);
    uint8_t *msg = malloc(1500);
    if (x) {
        *x = zero;
        x->r.vfd = x->r.cfd = x->r.afd = -1;
        x->r.hw.fd = -1;
        x->r.dp.buf = malloc(RTP_HEADROOM + RTP_MAX_AU + RTP_PAD);
        x->r.dp.au = x->r.dp.buf + RTP_HEADROOM;
        x->r.dp.resync = true; /* from the first keyframe */
        x->t.abuf = malloc(TS_PES_MAX);
        x->abuf = malloc(SRT_ACAP * 8 * sizeof(float));
        x->t.pmt_pid = x->t.v.pid = x->t.a.pid = -1;
        x->o = o;
        x->src = src;
        x->audio_on = audio_on;
        x->splash_at = splash_at;
        x->start = now_ms();
    }
    int sock = -1, lsock = -1, eid = srt.epoll_create(), in_eid = 0;
    bool connected = false, warned = false, lsock_ready = false;
    uint64_t next_try = 0, connect_at = 0, last_switch = 0, last_sources = 0, last_fps = 0, last_stats = now_ms(),
             stat_pictures = 0, stat_bytes = 0;
    struct srt_stats_head prev = { 0 };
    LOG("srt: output %d: %s %s", o->n, u.listen ? "listening at" : "calling", src);
    status_set(o, "searching", "", "", "");
    share_set_lost(o, true); /* until the first picture */
    while (running && x && msg && x->r.dp.buf && x->t.abuf && x->abuf && eid >= 0) {
        uint64_t now = now_ms();
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            break;
        if (now - last_switch >= 300) {
            last_switch = now;
            if ((ret = switch_poll(o, switch_seen)))
                break;
        }
        if (find && sources_owner(o) && now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            sources_publish(srcs, count);
            last_sources = now;
        }
        if (x->splash_at && !x->got && now >= x->splash_at) {
            request_splash(o);
            x->splash_at = 0;
        }

        /* The connection: call the sender (again a second after a failure), or wait for it to call. */
        if (sock < 0 && lsock < 0 && now >= next_try) {
            if (u.listen) {
                struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)u.port) };
                lsock = srt_socket(&u);
                if (lsock >= 0 && !srt.bind(lsock, (struct sockaddr *)&a, sizeof a) && !srt.listen(lsock, 1)) {
                    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                    srt.epoll_add_usock(eid, lsock, &ev);
                    in_eid++;
                    status_set(o, "searching", "", "", "");
                    warned = false;
                } else {
                    char st[96];
                    snprintf(st, sizeof st, "cannot receive on port %d", u.port);
                    if (!warned)
                        LOG("srt: output %d: %s: %s (trying again)", o->n, st, srt.getlasterror_str());
                    warned = true;
                    status_set(o, st, src, "", "");
                    if (lsock >= 0)
                        srt.close(lsock);
                    lsock = -1;
                    next_try = now + 2000;
                }
            } else {
                struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
                char port[8];
                snprintf(port, sizeof port, "%d", u.port);
                next_try = now + 1000;
                if (getaddrinfo(u.host, port, &hints, &ai) || !ai) {
                    char ip[64];
                    read_ip(ip, sizeof ip);
                    status_set(o, strcmp(ip, "no network") ? "cannot find the sender's address" : "waiting for network",
                               src, "", "");
                } else if ((sock = srt_socket(&u)) >= 0 && srt.connect(sock, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
                    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                    srt.epoll_add_usock(eid, sock, &ev);
                    in_eid++;
                    connect_at = now;
                    char ip[INET_ADDRSTRLEN] = "";
                    inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr, ip, sizeof ip);
                    snprintf(x->from, sizeof x->from, "%s:%d", ip, u.port);
                    if (!x->got)
                        status_set(o, "connecting", src, x->from, "");
                } else if (sock >= 0) {
                    srt.close(sock);
                    sock = -1;
                }
                if (ai)
                    freeaddrinfo(ai);
            }
        }
        if (lsock >= 0 && lsock_ready) { /* a sender is calling (accept when there is none says so) */
            struct sockaddr_in a;
            int al = sizeof a;
            int c = srt.accept(lsock, (struct sockaddr *)&a, &al);
            if (c >= 0) {
                char ip[INET_ADDRSTRLEN] = "";
                inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
                if (!rtp_from_ok(o, &a)) {
                    LOG("srt: output %d: refused %s (not the source IP %s)", o->n, ip, o->source_ip);
                    srt.close(c);
                } else if (sock >= 0) {
                    LOG("srt: output %d: refused %s (already receiving from %s)", o->n, ip, x->from);
                    srt.close(c);
                } else {
                    sock = c;
                    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                    srt.epoll_add_usock(eid, sock, &ev);
                    in_eid++;
                    connected = true;
                    snprintf(x->from, sizeof x->from, "%s:%d", ip, ntohs(a.sin_port));
                    LOG("srt: output %d: %s connected", o->n, x->from);
                    if (!x->got)
                        status_set(o, "connecting", src, x->from, "");
                    memset(&prev, 0, sizeof prev);
                }
            }
        }
        if (sock >= 0 && !connected) {
            int st = srt.getsockstate(sock);
            if (st == SRTS_CONNECTED) {
                connected = true;
                warned = false;
                memset(&prev, 0, sizeof prev);
                LOG("srt: output %d: connected to %s", o->n, x->from);
            } else if (st > SRTS_CONNECTED || now - connect_at > 5000) {
                char why[96];
                snprintf(why, sizeof why, "%s", srt_why(sock));
                if (!warned)
                    LOG("srt: output %d: cannot connect to %s: %s (trying again)", o->n, x->from, why);
                warned = true;
                srt.close(sock);
                sock = -1;
                in_eid--;
                if (offer) {
                    ret = -1;
                    break;
                }
                char state[160];
                snprintf(state, sizeof state, "cannot connect: %s", why);
                if (!x->got)
                    status_set(o, state, src, x->from, "");
            }
        }

        int rd[4], rn = 4, ready = 0;
        int wait = x->r.hw_on && x->r.hw.fed > x->r.hw.decoded ? 4 : 20;
        if (in_eid > 0)
            ready = srt.epoll_wait(eid, rd, &rn, NULL, NULL, wait, NULL, NULL, NULL, NULL);
        else
            usleep((useconds_t)wait * 1000);
        lsock_ready = false;
        for (int i = 0; ready > 0 && i < rn && i < 4; i++)
            lsock_ready |= lsock >= 0 && rd[i] == lsock;
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        now = now_ms();

        for (int k = 0; k < 256 && connected; k++) { /* everything waiting, before decoding anything */
            int n = srt.recvmsg(sock, (char *)msg, 1500);
            if (n > 0) {
                stat_bytes += (uint64_t)n;
                srt_message(x, msg, (size_t)n, recv_us, now);
                continue;
            }
            /* Nothing waiting, else the connection is gone (a sender that is gone stops its keepalives:
             * broken after SRT's peer idle timeout, 5 s). */
            if (n < 0 && srt.getlasterror(NULL) / 1000 == 6)
                break;
            LOG("srt: output %d: %s disconnected", o->n, x->from);
            srt.close(sock);
            sock = -1;
            in_eid--;
            connected = false;
            if (offer) /* the sender went, or was full: NDI finds it again */
                ret = -1;
            ts_reset(&x->t);
            x->r.dp.resync = true;
            next_try = u.listen ? now : now + 1000;
            break;
        }
        if (ret)
            break;
        /* An offer that gives no picture within 6 s isn't kept waiting for: NDI does better. */
        if (offer && !x->got && now - x->start > 6000) {
            LOG("srt: output %d: no picture from %s in 6 s", o->n, *x->from ? x->from : src);
            ret = -1;
            break;
        }
        if (x->r.hw_on)
            hwdec_poll(o, &x->r.hw, 0);
        if (audio_on && x->got && o->au.last_frame + 3000 < now && now - x->start > 3000 && o->au.pcm) {
            audio_close(o);
            audio_info(o, "no audio in this stream");
        }
        if (connected && x->t.v.pid < 0 && x->t.video_type && !x->got) {
            char st[64];
            snprintf(st, sizeof st, "cannot decode %s here",
                     x->t.video_type == 0x24 ? "HEVC (H.265)" : x->t.video_type == 0x10 ? "MPEG-4 video" : "MPEG-2 video");
            status_set(o, st, src, x->from, "");
        }

        if (now - last_fps >= 2000) { /* the frame rate as received */
            if (last_fps)
                snprintf(x->vid, sizeof x->vid, "%dx%d %.2f fps", x->r.w, x->r.h,
                         x->fps_pictures * 1000.0 / (double)(now - last_fps));
            x->fps_pictures = 0;
            last_fps = now;
            pthread_mutex_lock(&share_mu);
            snprintf(o->share_url, sizeof o->share_url, "%s", x->from);
            snprintf(o->share_video, sizeof o->share_video, "%s", x->vid);
            pthread_mutex_unlock(&share_mu);
        }
        if (x->got && now - x->last_video > RTP_LOST_MS) {
            LOG("srt: output %d: lost %s", o->n, src);
            if (offer) {
                ret = -1;
                break;
            }
            share_set_lost(o, true);
            x->got = false;
            x->r.dp.resync = true;
            x->r.hw.need_key = true;
            request_splash(o);
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
            status_set(o, "searching", "", "", "");
        }
        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            union { struct srt_stats_head h; uint8_t all[2048]; } st = { 0 };
            if (connected && srt.bstats(sock, &st, 0) >= 0) {
                LOG("srt: output %d: %.1f Mbit/s, %d packets lost, %d resent, %d too late, %llu TS gaps, "
                    "%llu pictures in %.0f s%s", o->n, stat_bytes * 8 / 1e3 / (double)(now - last_stats),
                    st.h.rcv_loss - prev.rcv_loss, st.h.retrans - prev.retrans, st.h.rcv_drop - prev.rcv_drop,
                    (unsigned long long)x->t.cc_errors, (unsigned long long)(x->pictures - stat_pictures),
                    (now - last_stats) / 1000.0,
                    (x->r.hw_on && x->r.hw.need_key) || x->r.dp.resync ? ", waiting for a keyframe" : "");
                prev = st.h;
            }
            x->t.cc_errors = 0;
            stat_bytes = 0;
            stat_pictures = x->pictures;
            last_stats = now;
        }
    }
    if (sock >= 0)
        srt.close(sock);
    if (lsock >= 0)
        srt.close(lsock);
    if (eid >= 0)
        srt.epoll_release(eid);
    if (x) {
        h264_rx_close(o, &x->r);
        adec_close(&x->aac);
        free(x->r.dp.buf);
        free(x->t.abuf);
        free(x->abuf);
    }
    audio_close(o);
    free(x);
    free(msg);
    return ret;
}

/* Display in standby with an SRT stream: is the sender there? One try (about a second): wakes the
 * display when it is. */
static bool srt_probe(struct output *o)
{
    struct srt_url u;
    const char *err;
    if (!srt_parse(o->target, &u, &err) || !srt_load()) {
        usleep(500000);
        return false;
    }
    bool found = false;
    int s = srt_socket(&u), eid = srt.epoll_create(), c = -1;
    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR, rd[2], rn = 2;
    if (s >= 0 && eid >= 0) {
        if (u.listen) {
            struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)u.port) };
            if (!srt.bind(s, (struct sockaddr *)&a, sizeof a) && !srt.listen(s, 1)) {
                srt.epoll_add_usock(eid, s, &ev);
                struct sockaddr_in from;
                int fl = sizeof from;
                if (srt.epoll_wait(eid, rd, &rn, NULL, NULL, 1000, NULL, NULL, NULL, NULL) > 0 &&
                    (c = srt.accept(s, (struct sockaddr *)&from, &fl)) >= 0)
                    found = rtp_from_ok(o, &from);
            }
        } else {
            struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
            char port[8];
            snprintf(port, sizeof port, "%d", u.port);
            if (!getaddrinfo(u.host, port, &hints, &ai) && ai && srt.connect(s, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
                for (int i = 0; i < 20 && srt.getsockstate(s) < SRTS_CONNECTED; i++)
                    usleep(50000);
                found = srt.getsockstate(s) == SRTS_CONNECTED;
            }
            if (ai)
                freeaddrinfo(ai);
        }
    }
    if (c >= 0)
        srt.close(c);
    if (s >= 0)
        srt.close(s);
    if (eid >= 0)
        srt.epoll_release(eid);
    if (!found)
        usleep(500000);
    return found;
}

/* PINDI_OUT<n>_VIA: how a stream from another PiNDI is received. auto: H.264 over SRT when its sender
 * offers it (pindi-sender's offer_open) and this board decodes H.264 in hardware (Pi 3/4), else NDI. ndi:
 * never SRT. srt: only SRT (NDI just finds the sender: no picture from one that doesn't offer it). A stream
 * set as rtp:// or srt:// is received that way whatever this says. */
enum { TR_AUTO, TR_NDI, TR_SRT };
#define OFFER_LATENCY_MS 40 /* as pindi-sender's */

/* "<pindi_offer ... srt_port="9101" codec="h264"/>" in a sender's connection metadata -> url: srt://<the NDI
 * stream's IP>:<port>. */
static bool offer_parse(const char *md, const char *ndi_url, char *url, size_t n)
{
    const char *p = md ? strstr(md, "<pindi_offer") : NULL;
    if (!p || !ndi_url)
        return false;
    const char *q = strstr(p, "srt_port=\""), *c = strstr(p, "codec=\"");
    int port = q ? atoi(q + 10) : 0;
    if (port < 1 || port > 65535 || (c && strncmp(c + 7, "h264\"", 5)))
        return false;
    char host[INET_ADDRSTRLEN];
    const char *colon = strrchr(ndi_url, ':');
    size_t hl = colon ? (size_t)(colon - ndi_url) : strlen(ndi_url);
    struct in_addr a;
    if (!hl || hl >= sizeof host)
        return false;
    memcpy(host, ndi_url, hl);
    host[hl] = 0;
    if (inet_pton(AF_INET, host, &a) != 1)
        return false;
    /* A local network resends a lost packet within a few ms: 40 ms of SRT latency instead of the default 120
     * (the larger of both ends' counts, and the sender's is 40 too). */
    snprintf(url, n, "srt://%s:%d?latency=%d", host, port, OFFER_LATENCY_MS);
    return true;
}

/* Is an offer worth taking? Tried on the side while NDI goes on showing the stream: it is, when the sender
 * sends something within 3 s (one with all its places taken accepts the call and closes it at once). */
struct offer_probe {
    pthread_t thr;
    bool on;
    int result; /* LOAD/STORE: 0 running, 1 yes, -1 no */
    char url[96];
};

static void *offer_probe_thread(void *arg)
{
    struct offer_probe *p = arg;
    struct srt_url u;
    const char *err;
    int ok = -1;
    if (srt_parse(p->url, &u, &err) && srt_load()) {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
        char port[8];
        snprintf(port, sizeof port, "%d", u.port);
        int s = srt_socket(&u);
        if (s >= 0 && !getaddrinfo(u.host, port, &hints, &ai) && ai &&
            srt.connect(s, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
            char buf[1500];
            for (int i = 0; i < 60 && ok < 0 && running; i++) {
                int st = srt.getsockstate(s);
                if (st > SRTS_CONNECTED)
                    break;
                if (st == SRTS_CONNECTED && srt.recvmsg(s, buf, sizeof buf) > 0)
                    ok = 1;
                else
                    usleep(50000);
            }
        }
        if (ai)
            freeaddrinfo(ai);
        if (s >= 0)
            srt.close(s);
    }
    STORE(p->result, ok);
    return NULL;
}

/* The probe's answer once it has one (and the thread is joined): 1 or -1; 0 while it runs or there is none. */
static int offer_probe_reap(struct offer_probe *p)
{
    if (!p->on || !LOAD(p->result))
        return 0;
    pthread_join(p->thr, NULL);
    p->on = false;
    return p->result;
}

static void *receiver(void *arg)
{
    struct output *o = arg;
    if (o->disabled) {
        status_set(o, "disabled", "", "", "");
        return NULL;
    }
    const char *bw_s = ocfg(o->n, "BANDWIDTH", cfg("PINDI_BANDWIDTH", "highest"));
    NDIlib_recv_bandwidth_e bandwidth =
        !strcasecmp(bw_s, "lowest") ? NDIlib_recv_bandwidth_lowest : NDIlib_recv_bandwidth_highest;
    /* Many senders (screen capture, static graphics) only send frames on change. */
    int frame_timeout = atoi(cfg("PINDI_FRAME_TIMEOUT_MS", "0"));
    int stats_ms = atoi(cfg("PINDI_STATS_SEC", "60")) * 1000;
    /* A fixed source IP is also given to discovery directly, so it works across subnets. */
    char extra_ips[512];
    const char *extra = cfg("PINDI_EXTRA_IPS", "");
    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "", o->source_ip);
    uint64_t switch_seen = 0;
    uint64_t switch_check = 0;
    char recv_name[128];
    snprintf(recv_name, sizeof recv_name, nout > 1 ? "PiNDI %s output %d" : "PiNDI %s", serial, o->n);
    /* The plane decides the pixel format: YUV straight through if it can, else RGB from the SDK. */
    NDIlib_recv_color_format_e color = (o->has_uyvy || o->has_nv16) ? NDIlib_recv_color_format_UYVY_BGRA
                                                                      : NDIlib_recv_color_format_BGRX_BGRA;
    bool audio_on = strcasecmp(o->audio_s, "off") != 0;
    audio_info(o, audio_on ? "" : "off");
    const char *tr_s = ocfg(o->n, "VIA", cfg("PINDI_VIA", "auto"));
    int transport = o->low_delay ? TR_NDI /* SRT's resend buffer and H.264 cost frames */
                    : !strcasecmp(tr_s, "ndi") ? TR_NDI : !strcasecmp(tr_s, "srt") ? TR_SRT : TR_AUTO;
    /* SRT where the sender offers it: always when asked for, else with the hardware decoder (NDI's SpeedHQ is
     * the better picture where both are decoded in software). */
    bool offer_ok = transport == TR_SRT || (transport == TR_AUTO && *hw_dev && o->has_nv12);
    char offer_src[256] = "", offer_url[96] = "";
    uint64_t offer_retry_at = 0, offer_said = 0;
    bool offer_warned = false;
    int offer_fails = 0; /* in a row: each doubles the wait before the next try (auto: 1 min to 16 min) */
    struct offer_probe probe = { .on = false };

    NDIlib_find_instance_t find = NULL;
    NDIlib_recv_instance_t recv = NULL;
    uint64_t find_created = 0, last_match = 0, recv_start = 0, last_alive = 0, last_frame = 0;
    bool find_no_ip = false; /* the finder was made while the device had no IPv4 address */
    uint64_t ip_check = 0;
    uint64_t last_stats = 0, last_sources = 0;
    uint32_t last_count = UINT32_MAX;
    char cur_src[256] = "", cur_url[128] = "", failed_src[256] = "", last_src[256] = "";
    /* The address stream left_src was last found to have moved away from (for 2 min). */
    char left_url[128] = "", left_src[256] = "";
    uint64_t left_at = 0;
    bool got_frame = false, on_backup = false;
    uint64_t search_since = 0, primary_check = 0, splash_at = 0;
    /* NDI|HX H.264 through the hardware decoder (see hwdec_*): the receiver then gets compressed frames. */
    struct hwdec hw = { .fd = -1 };
    bool hx_mode = false;
    char hw_failed[256] = ""; /* the source the hardware decoder failed on: the NDI library decodes it */
    int last_w = 0, last_h = 0;
    uint64_t key_asked = 0;
    int prev_conns = -1; /* connections to the sender at the last check; -1: none yet */
    bool recheck = false; /* the sender reconnected: check its codec once the last check is a minute old */
    uint64_t drop_check = 0;  /* when the dropped-frame count was last looked at (0: not yet) */
    int64_t drops_seen = 0;   /* the receiver's dropped video frames then */
    bool following = false; /* showing another output's receiver (decode once) */
    bool follow_lost = false; /* following: the leader has no picture (its share_lost), the splash is up */
    uint64_t codec_copy_at = 0;
    char codec_copied[512] = ""; /* the leader's out<n>.codec as last copied to ours */
    int rtp_probe = -1; /* display in standby, RTP stream: a socket to notice its packets */

    while (running) {
        uint64_t now = now_ms();
        if (!recv && hx_mode) {
            hwdec_close(o, &hw);
            hx_mode = false;
        }
        if (!recv && *o->share_src)
            share_release(o); /* our receiver is gone: the outputs following it search on their own */

        /* Following another output's receiver: its frames and audio come to this output by themselves.
         * Stop when it stops receiving, this display goes away or this output gets another stream. */
        if (following) {
            char src[256] = "", url[128] = "", vid[64] = "", lead_src[256] = "";
            int lead_n = 0;
            bool lost = false;
            pthread_mutex_lock(&share_mu);
            struct output *L = o->leader;
            if (L) {
                lead_n = L->n;
                snprintf(lead_src, sizeof lead_src, "%s", L->share_src);
                snprintf(url, sizeof url, "%s", L->share_url);
                snprintf(vid, sizeof vid, "%s", L->share_video);
                lost = L->share_lost;
            }
            pthread_mutex_unlock(&share_mu);
            stream_shown(lead_src, src, sizeof src); /* an SRT stream's passphrase isn't shown */
            pthread_mutex_lock(&o->lock);
            bool use = o->usable;
            pthread_mutex_unlock(&o->lock);
            int sw = 0;
            if (L && use && now - switch_check >= 300) {
                switch_check = now;
                sw = switch_poll(o, &switch_seen);
            }
            if (L && use && !sw) {
                /* An RTP or SRT leader waits on when its stream stops: the splash here too until it is back. */
                if (lost && !follow_lost)
                    request_splash(o);
                follow_lost = lost;
                if (lost)
                    status_set(o, "searching", "", "", "");
                else
                    status_set(o, on_backup ? "playing (backup)" : "playing", src, url, vid);
                if (now - codec_copy_at >= 1000) { /* the leader checks the codec: show its answer here too */
                    codec_copy_at = now;
                    char path[64], buf[512] = "";
                    snprintf(path, sizeof path, RUN_DIR "/out%d.codec", lead_n);
                    FILE *f = fopen(path, "r");
                    if (f) {
                        buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
                        fclose(f);
                    }
                    if (*buf && strcmp(buf, codec_copied)) {
                        snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
                        write_file_atomic(path, buf);
                        snprintf(codec_copied, sizeof codec_copied, "%s", buf);
                    }
                }
                usleep(50000);
                continue;
            }
            share_leave(o);
            following = false;
            codec_copied[0] = 0;
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
            search_since = now;
            failed_src[0] = 0;
            if (!L) {
                LOG("ndi: output %d: the receiver it showed stopped", o->n);
                if (*o->backup) {
                    splash_at = now + 6000; /* hold the picture while the other stream takes over */
                    if (!on_backup)
                        search_since = now - 3000;
                } else {
                    request_splash(o);
                }
            } else if (sw) {
                splash_at = now + 6000; /* keep the picture until the new stream's first frame */
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            }
            on_backup = false;
            status_set(o, "searching", "", "", "");
            continue;
        }
        bool usable;
        pthread_mutex_lock(&o->lock);
        usable = o->usable;
        pthread_mutex_unlock(&o->lock);

        /* Display in standby: keep looking for our stream, and wake the display when it is there. */
        bool standby;
        pthread_mutex_lock(&o->lock);
        standby = !usable && o->standby;
        pthread_mutex_unlock(&o->lock);
        /* A switch while the display sleeps: what is looked for from now on is the new stream. */
        if (standby && now - switch_check >= 300) {
            switch_check = now;
            int sw = switch_poll(o, &switch_seen);
            if (sw && rtp_probe >= 0) {
                close(rtp_probe);
                rtp_probe = -1;
            }
            if (sw == 2 && find) {
                snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                         o->source_ip);
                ndi->find_destroy(find);
                find = NULL;
            }
        }
        uint32_t rtp_group;
        int rtp_port;
        bool rtp = rtp_url(o->target, &rtp_group, &rtp_port), srt_ = !strncasecmp(o->target, "srt://", 6);
        if ((!standby || !rtp) && rtp_probe >= 0) {
            close(rtp_probe);
            rtp_probe = -1;
        }
        if (standby && srt_) { /* an SRT stream: wake as soon as its sender is there */
            status_set(o, "standby (display off)", "", "", "");
            if (srt_probe(o)) {
                pthread_mutex_lock(&o->lock);
                o->wake_request = true;
                pthread_mutex_unlock(&o->lock);
                wake();
                usleep(500000);
            }
            continue;
        }
        if (standby && rtp) { /* an RTP stream: wake as soon as its packets arrive */
            if (rtp_probe < 0)
                rtp_probe = rtp_socket(rtp_group, rtp_port);
            status_set(o, "standby (display off)", "", "", "");
            struct pollfd pf = { .fd = rtp_probe, .events = POLLIN };
            bool found = false;
            if (rtp_probe >= 0 && poll(&pf, 1, 500) > 0) {
                struct sockaddr_in from;
                socklen_t fl = sizeof from;
                uint8_t b[2048];
                while (recvfrom(rtp_probe, b, sizeof b, 0, (struct sockaddr *)&from, &fl) >= 0)
                    found |= rtp_from_ok(o, &from);
            } else if (rtp_probe < 0) {
                usleep(500000);
            }
            if (found) {
                pthread_mutex_lock(&o->lock);
                o->wake_request = true;
                pthread_mutex_unlock(&o->lock);
                wake();
                usleep(500000);
            }
            continue;
        }
        if (standby) {
            if (!find) { /* discovery may have been restarted just before the display went off */
                NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                            .p_extra_ips = *extra_ips ? extra_ips : NULL };
                find = ndi->find_create_v2(&fc);
                find_created = last_match = now;
                if (!find) {
                    usleep(1000000);
                    continue;
                }
            }
            if (recv) {
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
            }
            status_set(o, "standby (display off)", "", "", "");
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            if (sources_owner(o))
                sources_publish(srcs, count);
            bool found = find_primary(o, srcs, count, "", "") != NULL;
            for (uint32_t i = 0; i < count && !found && *o->backup; i++)
                found = srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->backup, "");
            if (found) {
                pthread_mutex_lock(&o->lock);
                o->wake_request = true;
                pthread_mutex_unlock(&o->lock);
                wake();
            }
            usleep(500000);
            continue;
        }

        /* No monitor on this output: don't receive anything. */
        if (!usable) {
            if (recv) {
                LOG("ndi: output %d: monitor gone, disconnecting %s", o->n, cur_src);
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
                if (audio_on)
                    audio_info(o, "");
            }
            status_set(o, "no monitor", "", "", "");
            /* Still discover for the web UI's source list, so a stream can be picked before a monitor is
             * plugged in. */
            if (sources_owner(o) && !access("/run/avahi-daemon/socket", F_OK)) {
                if (!find) {
                    NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                                .p_extra_ips = *extra_ips ? extra_ips : NULL };
                    find = ndi->find_create_v2(&fc);
                    find_created = last_match = now;
                }
                if (find && now - last_sources >= 2000) {
                    uint32_t count = 0;
                    const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
                    sources_publish(srcs, count);
                    last_sources = now;
                }
            }
            usleep(300000);
            continue;
        }

        /* Live switch to another stream: keep the picture until the new one's first frame (max 6 s). */
        if (now - switch_check >= 300) {
            switch_check = now;
            int sw = switch_poll(o, &switch_seen);
            if (sw) {
                if (recv) {
                    ndi->recv_destroy(recv);
                    recv = NULL;
                    audio_close(o);
                    if (got_frame)
                        splash_at = now + 6000;
                    else
                        request_splash(o);
                }
                on_backup = false;
                search_since = now;
                failed_src[0] = 0;
                status_set(o, "searching", "", "", "");
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            }
        }

        /* A finder made before the device had an address (at boot, before the link is up) asks the
         * network again only after several seconds: make a new one as soon as there is an address. */
        if (find && find_no_ip && now - ip_check >= 250) {
            char ip[64];
            ip_check = now;
            read_ip(ip, sizeof ip);
            if (strcmp(ip, "no network")) {
                LOG("ndi: output %d: network up (%s), restarting discovery", o->n, ip);
                ndi->find_destroy(find);
                find = NULL;
            }
        }

        /* Discovery needs avahi; give it up to 20 s to appear after boot. */
        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                status_set(o, "waiting for network", "", "", "");
                usleep(100000);
                continue;
            }
            NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                        .p_extra_ips = *extra_ips ? extra_ips : NULL };
            find = ndi->find_create_v2(&fc);
            find_created = last_match = now;
            last_count = UINT32_MAX;
            char ip[64];
            read_ip(ip, sizeof ip);
            find_no_ip = !strcmp(ip, "no network");
            if (!find) {
                LOG("ndi: output %d: cannot create finder", o->n);
                usleep(1000000);
                continue;
            }
        }

        /* Keep the visible-sources list fresh for the web UI while playing too. */
        if (recv && now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            if (sources_owner(o))
                sources_publish(srcs, count);
            last_sources = now;
            /* The sender restarted and our stream now has another address (its inputs can come back on
             * each other's ports): the receiver would reconnect to the old one, i.e. to another stream.
             * Discovery can list a restarted sender at its old and new address for a while, and pictures
             * arriving don't prove which stream they are (the NDI library only echoes the name asked for).
             * So it moves at once, as before, but doesn't go back to the address it just left while the new
             * one delivers pictures, nor in the first 15 s after the move (an HX sender can take 6-7 s to send
             * the new connection its first frame): else it hopped between the two, reconnecting every couple
             * of seconds. A new address with no picture after that may be left again, and so may one that
             * discovery no longer lists for our stream. The history is this stream's only (left_src). */
            if (left_at && (now - left_at > 120000 || strcmp(left_src, cur_src)))
                left_url[0] = 0;
            bool listed = false;
            for (uint32_t i = 0; i < count && !listed; i++)
                listed = srcs[i].p_ndi_name && !strcmp(srcs[i].p_ndi_name, cur_src) && srcs[i].p_url_address &&
                         !strcmp(srcs[i].p_url_address, cur_url);
            bool keep = listed && ((got_frame && now - last_frame <= 5000) || (left_at && now - left_at < 15000));
            const char *moved = NULL;
            for (uint32_t i = 0; i < count && !moved; i++)
                if (srcs[i].p_ndi_name && !strcmp(srcs[i].p_ndi_name, cur_src) && srcs[i].p_url_address && *cur_url &&
                    strcmp(srcs[i].p_url_address, cur_url) && !(keep && !strcmp(srcs[i].p_url_address, left_url)))
                    moved = srcs[i].p_url_address;
            if (moved) {
                LOG("ndi: output %d: %s moved from %s to %s, reconnecting", o->n, cur_src, cur_url, moved);
                snprintf(left_url, sizeof left_url, "%s", cur_url);
                snprintf(left_src, sizeof left_src, "%s", cur_src);
                left_at = now;
                ndi->recv_destroy(recv);
                recv = NULL;
            }
            if (!recv) {
                audio_close(o);
                splash_at = now + 6000; /* keep the picture until the stream's first frame */
                search_since = now;
                continue;
            }
            /* Our stream is one of this device's inputs again (pindi-sender restarted): take it from there. */
            char lpath[64];
            if (!on_backup && local_find(o, lpath, sizeof lpath)) {
                LOG("ndi: output %d: %s is this device's own input, showing it directly", o->n, cur_src);
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
                continue;
            }
        }

        if (!recv && (rtp || srt_)) { /* H.264 over RTP or SRT, not NDI */
            /* Shared by outputs with the same stream (passphrase included) and source IP. */
            char shown[sizeof o->target];
            stream_shown(o->target, shown, sizeof shown);
            struct output *L = share_claim(o, o->target, "", o->source_ip, -1);
            if (L) {
                LOG("%s: output %d: %s is already received by output %d, showing it from there (decoded once)",
                    rtp ? "rtp" : "srt", o->n, shown, L->n);
                following = true;
                follow_lost = false;
                on_backup = false;
                search_since = 0;
                splash_at = 0;
                continue;
            }
            int sw = rtp ? rtp_play(o, &switch_seen, find, audio_on, stats_ms, splash_at)
                         : srt_play(o, &switch_seen, find, audio_on, stats_ms, splash_at, o->target, NULL, false);
            share_release(o);
            now = now_ms();
            if (audio_on)
                audio_info(o, "");
            splash_at = 0;
            if (sw) {
                splash_at = now + 6000; /* keep the picture until the new stream's first frame */
                search_since = now;
                failed_src[0] = 0;
                status_set(o, "searching", "", "", "");
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            } else {
                request_splash(o);
            }
            continue;
        }

        if (!recv) {
            /* One of this device's own capture inputs: straight from pindi-sender, not over NDI. */
            char lpath[64];
            if (local_find(o, lpath, sizeof lpath)) {
                int sw = local_play(o, lpath, &switch_seen, find, audio_on, stats_ms);
                now = now_ms();
                if (audio_on)
                    audio_info(o, "");
                if (sw) {
                    splash_at = now + 6000; /* keep the picture until the new stream's first frame */
                    search_since = now;
                    failed_src[0] = 0;
                    status_set(o, "searching", "", "", "");
                    if (sw == 2 && find) {
                        snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                                 o->source_ip);
                        ndi->find_destroy(find);
                        find = NULL;
                    }
                } else {
                    request_splash(o);
                }
                continue;
            }
            if (!search_since)
                search_since = now;
            /* With a backup, the last picture stays up while it takes over (at most 6 s). */
            if (splash_at && now >= splash_at) {
                request_splash(o);
                splash_at = 0;
            }
            status_set(o, "searching", "", "", "");
            ndi->find_wait_for_sources(find, 250);
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            sources_publish(srcs, count);
            if (count != last_count && sources_owner(o)) {
                LOG("ndi: %u source(s) visible", count);
                for (uint32_t i = 0; i < count && i < 20; i++)
                    LOG("ndi:   %s", srcs[i].p_ndi_name);
                if (count > 20)
                    LOG("ndi:   ... and %u more", count - 20);
            }
            last_count = count;
            /* The move history only counts for the stream it is about (the target may have changed since). */
            bool same = *left_url && now - left_at <= 120000 && name_matches(left_src, o->target, o->alt);
            const NDIlib_source_t *pick = find_primary(o, srcs, count, failed_src, same ? left_url : "");
            bool backup = false;
            /* The main stream gets 3 s to appear before the backup is used. */
            if (!pick && *o->backup && now - search_since >= 3000) {
                for (uint32_t i = 0; i < count && !pick; i++)
                    if (srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->backup, "") &&
                        strcmp(srcs[i].p_ndi_name, failed_src))
                        pick = &srcs[i];
                backup = pick != NULL;
            }
            if (pick) {
                /* Another output already receives it: show its frames instead of decoding it again (only one that
                 * takes PiNDI offers the same way: else a low-delay output could be shown SRT through the other). */
                struct output *L = share_claim(o, pick->p_ndi_name, pick->p_url_address ? pick->p_url_address : "",
                                               "", (int)bandwidth + (offer_ok ? 100 + transport : 0));
                if (L) {
                    LOG("ndi: output %d: %s is already received by output %d, showing it from there (decoded once)",
                        o->n, pick->p_ndi_name, L->n);
                    following = true;
                    follow_lost = false;
                    on_backup = backup;
                    search_since = 0;
                    splash_at = 0;
                    last_match = now;
                    continue;
                }
                NDIlib_recv_create_v3_t rc = {
                    .source_to_connect_to = *pick,
                    .color_format = color,
                    /* SRT only: NDI just to find the sender and read its offer */
                    .bandwidth = transport == TR_SRT ? NDIlib_recv_bandwidth_metadata_only : bandwidth,
                    .allow_video_fields = false,
                    .p_ndi_recv_name = recv_name,
                };
                snprintf(cur_src, sizeof cur_src, "%s", pick->p_ndi_name);
                snprintf(cur_url, sizeof cur_url, "%s", pick->p_url_address ? pick->p_url_address : "");
                recv = ndi->recv_create_v3(&rc);
                if (recv && hx_mode) { /* a new connection starts with the NDI library's decoding */
                    hwdec_close(o, &hw);
                    hx_mode = false;
                }
                if (recv) {
                    LOG("ndi: output %d: connecting to %s (%s)%s", o->n, cur_src, cur_url,
                        backup ? " - main stream unavailable, using the backup" : "");
                    on_backup = backup;
                    search_since = 0;
                    primary_check = now;
                    if (strcmp(cur_src, last_src))
                        o->au.extra_ms = o->au.logged_rate = 0; /* another sender: start afresh */
                    snprintf(last_src, sizeof last_src, "%s", cur_src);
                    status_set(o, "connecting", cur_src, cur_url, "");
                    recv_start = now;
                    last_alive = now + 5000; /* grace period for the first connection */
                    got_frame = false;
                } else {
                    LOG("ndi: output %d: cannot create receiver for %s", o->n, cur_src);
                    snprintf(failed_src, sizeof failed_src, "%s", cur_src);
                    share_release(o);
                }
                last_match = now;
            } else if (now - last_match > 30000 && now - find_created > 30000) {
                /* Nothing for a while: restart discovery in case the network changed. */
                LOG("ndi: output %d: no match for 30 s, restarting discovery", o->n);
                ndi->find_destroy(find);
                find = NULL;
            }
            continue;
        }

        /* On the backup: switch back as soon as the main stream is there again. The backup's last
         * picture stays up until the main stream's first frame. */
        if (on_backup && now - primary_check >= 2000) {
            primary_check = now;
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            if (find_primary(o, srcs, count, "", "")) {
                LOG("ndi: output %d: main stream %s is back, leaving the backup", o->n, o->target);
                ndi->recv_destroy(recv);
                recv = NULL;
                audio_close(o);
                on_backup = false;
                splash_at = now + 6000;
                continue;
            }
        }

        NDIlib_video_frame_v2_t v;
        NDIlib_audio_frame_v3_t a;
        /* HX: never wait on the decoder (NDI drops frames it can't hand over, which breaks the H.264
         * references); while pictures are in flight, come back every few ms to collect them. */
        int wait = !hx_mode ? 100 : hw.fed > hw.decoded ? 4 : 20;
        NDIlib_metadata_frame_t md;
        NDIlib_frame_type_e t = ndi->recv_capture_v3(recv, &v, audio_on ? &a : NULL, &md, wait);
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        now = now_ms();
        bool hx_leave = false;
        if (t == NDIlib_frame_type_video) {
            if (!got_frame) {
                LOG("ndi: output %d: first frame after %llu ms (%dx%d)", o->n,
                    (unsigned long long)(now - recv_start), v.xres, v.yres);
                if (hx_decode && !hx_mode)
                    codec_probe_start(o, bandwidth, cur_src, cur_url, 0);
            }
            bool shown = true;
            if (!hx_mode) {
                shown = post_frame(o, &v, recv_us);
            } else if (!codec_is_h264((uint32_t)v.FourCC)) {
                LOG("video: output %d: %s no longer sends H.264", o->n, cur_src);
                hx_leave = true;
            } else if (!hwdec_feed(o, &hw, &v, recv_us)) {
                snprintf(hw_failed, sizeof hw_failed, "%s", cur_src);
                hx_leave = true;
            }
            last_w = v.xres;
            last_h = v.yres;
            char vid[64];
            snprintf(vid, sizeof vid, "%dx%d %.2f fps", v.xres, v.yres,
                     v.frame_rate_D ? (double)v.frame_rate_N / v.frame_rate_D : 0.0);
            status_set(o, !shown ? "cannot display (too big)" : on_backup ? "playing (backup)" : "playing", cur_src,
                       cur_url, vid);
            if (strcmp(vid, o->share_video)) {
                pthread_mutex_lock(&share_mu);
                snprintf(o->share_video, sizeof o->share_video, "%s", vid);
                pthread_mutex_unlock(&share_mu);
            }
            splash_at = 0;
            ndi->recv_free_video_v2(recv, &v);
            got_frame = true;
            last_frame = last_alive = now;
            failed_src[0] = 0;
        }
        if (t == NDIlib_frame_type_audio) {
            audio_play(o, &a);
            share_audio(o, &a);
            ndi->recv_free_audio_v3(recv, &a);
        }
        if (t == NDIlib_frame_type_metadata) {
            /* A PiNDI sender's offer comes with each connection: (re)try it at once. */
            char url[96];
            if (offer_ok && offer_parse(md.p_data, cur_url, url, sizeof url)) {
                if (strcmp(url, offer_url) || strcmp(cur_src, offer_src)) { /* a new offer: tried at once */
                    LOG("ndi: output %d: %s offers H.264 over SRT (%s)", o->n, cur_src, url);
                    offer_warned = false;
                    offer_fails = 0;
                    offer_retry_at = now;
                } /* the same one again (NDI reconnected): when its wait after a failure is over */
                snprintf(offer_url, sizeof offer_url, "%s", url);
                snprintf(offer_src, sizeof offer_src, "%s", cur_src);
            }
            ndi->recv_free_metadata(recv, &md);
        }

        /* The offer: checked on the side (NDI goes on meanwhile), then taken while it works. */
        int pr = offer_probe_reap(&probe);
        bool offered = offer_ok && !on_backup && *offer_url && !strcmp(offer_src, cur_src);
        if (offered && pr < 0 && !strcmp(probe.url, offer_url)) {
            if (!offer_warned)
                LOG("ndi: output %d: H.264 over SRT from %s is not available (its places are taken, or it can't "
                    "be reached)%s", o->n, cur_src, transport == TR_SRT ? "" : ": staying on NDI");
            offer_warned = true;
            offer_retry_at = now + (transport == TR_SRT ? 3000 : 60000);
            if (transport == TR_SRT)
                status_set(o, "waiting: H.264 over SRT from this source is not available (all its places taken?)",
                           cur_src, cur_url, "");
        } else if (offered && pr > 0 && !strcmp(probe.url, offer_url)) {
            LOG("ndi: output %d: taking %s as H.264 over SRT from %s", o->n, cur_src, offer_url);
            offer_warned = false;
            ndi->recv_destroy(recv);
            recv = NULL;
            if (hx_mode) {
                hwdec_close(o, &hw);
                hx_mode = false;
            }
            audio_close(o);
            char shown[300];
            snprintf(shown, sizeof shown, "%s (H.264 over SRT)", cur_src);
            uint64_t began = now;
            int sw = srt_play(o, &switch_seen, find, audio_on, stats_ms, now + 6000, offer_url, shown, true);
            share_release(o);
            now = now_ms();
            if (audio_on)
                audio_info(o, "");
            splash_at = now + 6000; /* keep the picture until the next stream's first frame */
            search_since = now;
            if (sw > 0) {
                failed_src[0] = 0;
                status_set(o, "searching", "", "", "");
                if (sw == 2 && find) {
                    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->source_ip && *extra ? "," : "",
                             o->source_ip);
                    ndi->find_destroy(find);
                    find = NULL;
                }
            } else if (sw < 0) {
                /* One that played a while had a good run (the sender restarted...); one that failed at once will
                 * likely fail again: wait longer each time, so the picture isn't broken off over and over. */
                offer_fails = now - began > 60000 ? 0 : offer_fails < 4 ? offer_fails + 1 : 4;
                uint64_t delay = (transport == TR_SRT ? 3000ULL : 60000ULL) << (offer_fails ? offer_fails - 1 : 0);
                LOG("ndi: output %d: H.264 over SRT from %s stopped: %s in %llu s", o->n, cur_src,
                    transport == TR_SRT ? "trying again" : "back to NDI, trying SRT again",
                    (unsigned long long)(delay / 1000));
                offer_retry_at = now + delay;
            } else {
                request_splash(o);
                splash_at = 0;
            }
            continue;
        } else if (offered && !probe.on && now >= offer_retry_at) {
            snprintf(probe.url, sizeof probe.url, "%s", offer_url);
            probe.result = 0;
            probe.on = !pthread_create(&probe.thr, NULL, offer_probe_thread, &probe);
            if (!probe.on)
                offer_retry_at = now + 5000;
        }
        if (transport == TR_SRT && !offered && now - recv_start > 5000 && now - offer_said > 2000) {
            status_set(o, "waiting: no H.264 over SRT from this source (Transport is SRT only)", cur_src, cur_url,
                       "");
            offer_said = now;
        }

        if (hx_mode && !hx_leave) {
            hwdec_poll(o, &hw, 0);
            if (hw.need_key && ndi_request_keyframe && now - key_asked > 1000) {
                ndi_request_keyframe(recv); /* don't wait for the sender's next one */
                key_asked = now;
            }
        }
        /* H.264 from the sender (the format check says so): switch to the hardware decoder; back to the
         * NDI library's decoding when the sender changes codec or the hardware decoder fails. */
        bool to_hx = false;
        if (!hx_mode && got_frame && *hw_dev && o->has_nv12 && strcmp(hw_failed, cur_src)) {
            pthread_mutex_lock(&o->lock);
            to_hx = o->probe_codec && !strcmp(o->probe_codec, "NDI|HX (H.264)") && !strcmp(o->probe_src, cur_src);
            o->probe_codec = to_hx ? NULL : o->probe_codec;
            pthread_mutex_unlock(&o->lock);
        }
        if (to_hx || hx_leave) {
            NDIlib_recv_create_v3_t rc = {
                .source_to_connect_to = { .p_ndi_name = cur_src, .p_url_address = *cur_url ? cur_url : NULL },
                .color_format = to_hx ? (NDIlib_recv_color_format_e)302 /* compressed_v3: SpeedHQ, H.264 */ : color,
                .bandwidth = bandwidth,
                .allow_video_fields = false,
                .p_ndi_recv_name = recv_name,
            };
            if (hx_leave)
                hwdec_close(o, &hw);
            NDIlib_recv_instance_t r2 = NULL;
            if (to_hx && !hwdec_open(o, &hw, hw_dev, last_w, last_h))
                snprintf(hw_failed, sizeof hw_failed, "%s", cur_src);
            else
                r2 = ndi->recv_create_v3(&rc);
            if (r2) {
                ndi->recv_destroy(recv);
                recv = r2;
                hx_mode = to_hx;
                key_asked = 0;
                if (to_hx) {
                    char buf[512], path[64];
                    snprintf(buf, sizeof buf, "source=%s\ncodec=NDI|HX (H.264), hardware decoded\n", cur_src);
                    snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
                    write_file_atomic(path, buf);
                }
                last_alive = now + 5000;
                if (!to_hx && hx_decode)
                    codec_probe_start(o, bandwidth, cur_src, cur_url, 0); /* which codec now? */
            } else if (to_hx) {
                hwdec_close(o, &hw);
            } else { /* no receiver for the NDI library's decoding: reconnect from scratch */
                ndi->recv_destroy(recv);
                recv = NULL;
                hx_mode = false;
            }
            if (!recv)
                continue;
        }
        /* As in the local feed: last_frame can be a millisecond after now, so not now - last_frame. */
        if (audio_on && got_frame && o->au.last_frame + 3000 < now && now - recv_start > 3000) {
            audio_close(o); /* stream without audio, or it stopped */
            audio_info(o, "no audio in this stream");
        }
        int conns = ndi->recv_get_no_connections(recv);
        if (conns > 0 && now > last_alive)
            last_alive = now;
        /* The sender came back (e.g. restarted with another codec): the NDI library reconnects by itself,
         * so check the codec again, or HX would stay decoded in software. A reconnect within a minute of
         * the last check (a flaky link drops often) is checked when that minute is up, not forgotten. */
        if (conns > 0 && prev_conns == 0 && got_frame && !hx_mode && hx_decode)
            recheck = true;
        /* A reconnect too quick to see (conns never 0) is caught by its symptom: frames dropped while the
         * NDI library decodes, which is what H.264 decoded in software does on a Pi 3/4. */
        if (!hx_mode && hx_decode && *hw_dev && got_frame && now - drop_check >= 2000) {
            NDIlib_recv_performance_t total, dropped;
            ndi->recv_get_performance(recv, &total, &dropped);
            if (drop_check && dropped.video_frames > drops_seen)
                recheck = true;
            drops_seen = dropped.video_frames;
            drop_check = now;
        }
        if (recheck && (hx_mode || (conns > 0 && codec_probe_start(o, bandwidth, cur_src, cur_url, 60000))))
            recheck = false;
        /* A check that saw no picture is tried again (every 20 s at most): else an HX stream stays on the
         * NDI library's software decoding for good, a few fps on a Pi 3. */
        if (hx_decode && !hx_mode && got_frame) {
            pthread_mutex_lock(&o->lock);
            bool unknown = !o->probing && strcmp(o->probe_src, cur_src);
            pthread_mutex_unlock(&o->lock);
            if (unknown)
                codec_probe_start(o, bandwidth, cur_src, cur_url, 20000);
        }
        prev_conns = conns;

        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            NDIlib_recv_performance_t total, dropped;
            ndi->recv_get_performance(recv, &total, &dropped);
            LOG("ndi: output %d stats %s: connections %d, video frames %lld received, %lld dropped", o->n,
                cur_src, conns, (long long)total.video_frames, (long long)dropped.video_frames);
            if (hx_mode)
                LOG("video: output %d: hardware decoder: %llu frames in, %llu decoded%s", o->n,
                    (unsigned long long)hw.fed, (unsigned long long)hw.decoded,
                    hw.need_key ? ", waiting for a keyframe" : "");
            if (o->au.frames)
                LOG("audio: output %d: %llu frames, %llu samples in (%.0f/s), %llu not played, %llu underruns, "
                    "longest gap %llu ms", o->n, (unsigned long long)o->au.frames, (unsigned long long)o->au.in,
                    o->au.in * 1000.0 / (now - last_stats + 1), (unsigned long long)o->au.dropped,
                    (unsigned long long)o->au.xruns, (unsigned long long)o->au.max_gap);
            o->au.frames = o->au.in = o->au.dropped = o->au.xruns = o->au.max_gap = 0;
            last_stats = now;
        }

        if (got_frame && frame_timeout > 0 && now - last_frame > (uint64_t)frame_timeout &&
            strcmp(o->st.state, "connected, no frames")) {
            LOG("ndi: output %d: no frames for %d ms, showing splash", o->n, frame_timeout);
            request_splash(o);
            status_set(o, "connected, no frames", cur_src, cur_url, "");
        }
        if (t == NDIlib_frame_type_error || (now > last_alive && now - last_alive > 3000)) {
            LOG("ndi: output %d: lost %s", o->n, cur_src);
            if (!got_frame)
                snprintf(failed_src, sizeof failed_src, "%s", cur_src);
            ndi->recv_destroy(recv);
            recv = NULL;
            if (*o->backup && got_frame) {
                splash_at = now + 6000; /* hold the picture while the other stream takes over */
                if (!on_backup)
                    search_since = now - 3000; /* the main stream just went: no grace period */
            } else {
                request_splash(o);
            }
            on_backup = false;
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
        }
    }
    share_release(o);
    share_leave(o);
    hwdec_close(o, &hw);
    if (probe.on)
        pthread_join(probe.thr, NULL);
    if (rtp_probe >= 0)
        close(rtp_probe);
    if (recv)
        ndi->recv_destroy(recv);
    audio_close(o);
    if (find)
        ndi->find_destroy(find);
    return NULL;
}

/* ------------------------------------------------------------------ overlay receiver
 *
 * PINDI_OUT<n>_OVERLAY: an NDI stream with an alpha channel (graphics from CasparCG, vMix, OBS, ...), shown over
 * the output's video on a plane of its own. Its own receiver, video only: the sound comes from the main stream. */

enum { OVP_DROP, OVP_SHOWN, OVP_NOALPHA };

/* Straight alpha -> premultiplied, for a plane without the Coverage blend mode. 32-bit stores: the buffer is
 * write-combined. */
static void bgra_premultiply(const uint8_t *s, uint32_t *d, int w)
{
    for (int x = 0; x < w; x++, s += 4) {
        uint32_t a = s[3];
        uint32_t b = (s[0] * a + 127) / 255, g = (s[1] * a + 127) / 255, r = (s[2] * a + 127) / 255;
        d[x] = a << 24 | r << 16 | g << 8 | b;
    }
}

/* Overlay receiver: an overlay picture into a free overlay buffer, next on screen. BGRA is ARGB8888 as it is
 * laid out in memory, so it is copied as it is. */
static int ov_post(struct output *o, const NDIlib_video_frame_v2_t *v)
{
    if (v->FourCC != NDIlib_FourCC_video_type_BGRA)
        return OVP_NOALPHA; /* UYVY / BGRX: the sender sends no transparency */
    int w = v->xres, h = v->yres;
    pthread_mutex_lock(&o->lock);
    if (!o->usable || o->ov_broken || w <= 0 || h <= 0) {
        pthread_mutex_unlock(&o->lock);
        return OVP_DROP;
    }
    if (o->ov_pw != w || o->ov_ph != h) { /* the main thread makes a pool of this size, then the next one */
        if (!o->ov_want_realloc || o->ov_ww != w || o->ov_wh != h) {
            o->ov_ww = w;
            o->ov_wh = h;
            o->ov_want_realloc = true;
        }
        pthread_mutex_unlock(&o->lock);
        wake();
        return OVP_DROP;
    }
    int idx = -1;
    for (int b = 0; b < OV_NBUF && idx < 0; b++)
        if (o->ovstate[b] == B_FREE)
            idx = b;
    if (idx < 0 && o->ov_ready >= 0) { /* replace the picture not shown yet */
        idx = o->ov_ready;
        o->ov_ready = -1;
    }
    if (idx < 0) {
        pthread_mutex_unlock(&o->lock);
        return OVP_DROP;
    }
    o->ovstate[idx] = B_WRITING;
    bool premult = o->ov_premult;
    pthread_mutex_unlock(&o->lock);
    struct buf *b = &o->ov[idx];
    for (int y = 0; y < h; y++) {
        const uint8_t *src = v->p_data + (size_t)y * v->line_stride_in_bytes;
        uint8_t *dst = b->map + (size_t)y * b->pitch;
        if (premult)
            bgra_premultiply(src, (uint32_t *)dst, w);
        else
            memcpy(dst, src, (size_t)w * 4);
    }
    pthread_mutex_lock(&o->lock);
    if (o->ovstate[idx] == B_WRITING) {
        if (o->ov_ready >= 0)
            o->ovstate[o->ov_ready] = B_FREE;
        o->ovstate[idx] = B_READY;
        o->ov_ready = idx;
        o->ovaspect[idx] = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)w / h;
        o->ov_on = true;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
    return OVP_SHOWN;
}

/* Overlay receiver: no overlay (stream gone, or without alpha): the main thread takes it off the screen. */
static void ov_lost(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->ov_on = false;
    if (o->ov_ready >= 0) {
        o->ovstate[o->ov_ready] = B_FREE;
        o->ov_ready = -1;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
}

/* /run/pindi/out<n>.overlay for the web UI, when it changed. */
static void ov_status(struct output *o, const char *state, const char *src, const char *video)
{
    char buf[sizeof o->ov_st], path[64];
    snprintf(buf, sizeof buf, "state=%s\nsource=%.255s\nvideo=%.63s\n", state, src, video);
    if (!strcmp(buf, o->ov_st))
        return;
    if (strncmp(buf, o->ov_st, strcspn(buf, "\n") + 1))
        LOG("overlay: output %d: %s%s%s", o->n, state, *src ? " - " : "", src);
    snprintf(o->ov_st, sizeof o->ov_st, "%s", buf);
    snprintf(path, sizeof path, RUN_DIR "/out%d.overlay", o->n);
    write_file_atomic(path, buf);
}

static struct output *mix_ovl_out; /* the program display whose overlay receiver feeds NDI PROGRAM, if any */
static bool mix_ovl_wanted(const struct output *o);
static int mix_ovl_ms(void);
static void mix_ovl_put(const NDIlib_video_frame_v2_t *v);

static void *ov_thread(void *arg)
{
    struct output *o = arg;
    char extra_ips[512], recv_name[128], cur_src[256] = "", cur_url[128] = "";
    const char *extra = cfg("PINDI_EXTRA_IPS", "");
    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->ov_ip && *extra ? "," : "", o->ov_ip);
    snprintf(recv_name, sizeof recv_name, "PiNDI %s overlay %d", serial, o->n);
    NDIlib_find_instance_t find = NULL;
    NDIlib_recv_instance_t recv = NULL;
    uint64_t find_created = 0, last_match = 0, last_alive = 0, recv_start = 0;
    bool got = false;
    /* The newest picture is held: put on the plane at once, or while the mixer's overlay is off (ov_mute) as
     * it goes on. The mixer's NDI PROGRAM takes it from here too (mix_ovl_put), so the stream is received in
     * full once. */
    NDIlib_video_frame_v2_t held;
    bool holding = false, posted = false, shared = false, was_wanted = false;
    uint64_t last_share = 0;
    while (running) {
        uint64_t now = now_ms();
        if (__atomic_load_n(&o->ov_broken, __ATOMIC_RELAXED)) {
            ov_status(o, "off: this display cannot show it", "", "");
            if (recv) {
                if (holding)
                    ndi->recv_free_video_v2(recv, &held);
                holding = false;
                ndi->recv_destroy(recv);
                recv = NULL;
            }
            usleep(500000);
            continue;
        }
        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                ov_status(o, "waiting for network", "", "");
                usleep(100000);
                continue;
            }
            NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                        .p_extra_ips = *extra_ips ? extra_ips : NULL };
            find = ndi->find_create_v2(&fc);
            find_created = last_match = now;
            if (!find) {
                LOG("overlay: output %d: cannot create finder", o->n);
                usleep(1000000);
                continue;
            }
        }
        if (!recv) {
            ov_status(o, "searching", "", "");
            ndi->find_wait_for_sources(find, 500);
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            const NDIlib_source_t *pick = NULL;
            for (uint32_t i = 0; i < count && !pick; i++)
                if (srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->ov_target, "") &&
                    (!*o->ov_ip || url_has_ip(srcs[i].p_url_address, o->ov_ip)))
                    pick = &srcs[i];
            if (pick) {
                NDIlib_recv_create_v3_t rc = {
                    .source_to_connect_to = *pick,
                    .color_format = NDIlib_recv_color_format_UYVY_BGRA, /* BGRA whenever there is alpha */
                    .bandwidth = NDIlib_recv_bandwidth_highest,
                    .allow_video_fields = false,
                    .p_ndi_recv_name = recv_name,
                };
                snprintf(cur_src, sizeof cur_src, "%s", pick->p_ndi_name);
                snprintf(cur_url, sizeof cur_url, "%s", pick->p_url_address ? pick->p_url_address : "");
                recv = ndi->recv_create_v3(&rc);
                if (recv) {
                    LOG("overlay: output %d: connecting to %s (%s)", o->n, cur_src, cur_url);
                    ov_status(o, "connecting", cur_src, "");
                    recv_start = now;
                    last_alive = now + 5000; /* grace period for the first connection */
                    got = false;
                }
                last_match = now;
            } else if (now - last_match > 30000 && now - find_created > 30000) {
                ndi->find_destroy(find); /* nothing for a while: in case the network changed */
                find = NULL;
            }
            continue;
        }
        NDIlib_video_frame_v2_t v;
        bool pending = holding && !posted && !__atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED);
        NDIlib_frame_type_e t = ndi->recv_capture_v3(recv, &v, NULL, NULL, pending || o == mix_ovl_out ? 30 : 200);
        now = now_ms();
        bool mute = __atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED);
        bool wanted = mix_ovl_wanted(o);
        if (wanted && !was_wanted) /* NDI PROGRAM wants it again: the picture held, at once */
            shared = false;
        was_wanted = wanted;
        if (t == NDIlib_frame_type_video) {
            if (!got)
                LOG("overlay: output %d: first picture after %llu ms (%dx%d)", o->n,
                    (unsigned long long)(now - recv_start), v.xres, v.yres);
            got = true;
            char vid[64];
            snprintf(vid, sizeof vid, "%dx%d %.2f fps", v.xres, v.yres,
                     v.frame_rate_D ? (double)v.frame_rate_N / v.frame_rate_D : 0.0);
            /* The same picture again (graphics senders send a still one 30 or 60 times a second): nothing to do. */
            bool same = holding && v.FourCC == held.FourCC && v.xres == held.xres && v.yres == held.yres &&
                        v.line_stride_in_bytes == held.line_stride_in_bytes &&
                        !memcmp(v.p_data, held.p_data, (size_t)v.line_stride_in_bytes * (size_t)v.yres);
            if (!same && holding) {
                ndi->recv_free_video_v2(recv, &held);
                holding = false;
            }
            if (same) {
                ndi->recv_free_video_v2(recv, &v);
                ov_status(o, "receiving", cur_src, vid);
            } else if (v.FourCC != NDIlib_FourCC_video_type_BGRA) { /* UYVY / BGRX: the sender sends no transparency */
                ndi->recv_free_video_v2(recv, &v);
                ov_lost(o);
                if (o == mix_ovl_out)
                    mix_ovl_put(NULL);
                ov_status(o, "not shown: no transparency (alpha) in this stream", cur_src, vid);
            } else {
                held = v;
                holding = true;
                posted = shared = false;
                ov_status(o, "receiving", cur_src, vid);
            }
        }
        if (holding && posted && !mute) { /* taken off the plane (the overlay was off, a splash, new buffers) */
            pthread_mutex_lock(&o->lock);
            bool none = o->ov_ready < 0 && o->ov_queued < 0 && o->ov_scanout < 0;
            pthread_mutex_unlock(&o->lock);
            if (none) /* up again: a sender of still graphics may send nothing new */
                posted = false;
        }
        if (holding && !posted && !mute) /* again later if the plane wasn't ready */
            posted = ov_post(o, &held) != OVP_DROP;
        if (holding && wanted && !shared && now - last_share >= (uint64_t)mix_ovl_ms()) { /* NDI PROGRAM: 30 a second at most */
            mix_ovl_put(&held);
            shared = true;
            last_share = now;
        }
        if (ndi->recv_get_no_connections(recv) > 0 && now > last_alive)
            last_alive = now;
        if (t == NDIlib_frame_type_error || (now > last_alive && now - last_alive > 3000)) {
            LOG("overlay: output %d: lost %s", o->n, cur_src);
            if (holding)
                ndi->recv_free_video_v2(recv, &held);
            holding = false;
            ndi->recv_destroy(recv);
            recv = NULL;
            ov_lost(o);
            if (o == mix_ovl_out)
                mix_ovl_put(NULL);
        }
    }
    if (recv) {
        if (holding)
            ndi->recv_free_video_v2(recv, &held);
        ndi->recv_destroy(recv);
    }
    if (find)
        ndi->find_destroy(find);
    ov_lost(o);
    return NULL;
}

/* Main stream (empty = OUT_<serial>[_n]), source IP and backup of an output. */
static void set_target(struct output *o, const char *stream, const char *source_ip, const char *backup)
{
    char def[160];
    if (o->n == 1)
        snprintf(def, sizeof def, "OUT_%s", serial);
    else
        snprintf(def, sizeof def, "OUT_%s_%d", serial, o->n);
    snprintf(o->target, sizeof o->target, "%s", *stream ? stream : def);
    o->alt[0] = 0;
    if (!strcmp(o->target, def)) {
        /* Also accept the serial without leading zeros. */
        const char *s = serial;
        while (*s == '0' && s[1])
            s++;
        if (s != serial) {
            if (o->n == 1)
                snprintf(o->alt, sizeof o->alt, "OUT_%s", s);
            else
                snprintf(o->alt, sizeof o->alt, "OUT_%s_%d", s, o->n);
        }
    }
    snprintf(o->source_ip, sizeof o->source_ip, "%s", source_ip);
    snprintf(o->backup, sizeof o->backup, "%s", backup);
    pthread_mutex_lock(&o->lock); /* for the remote's Next / Previous (CEC thread) */
    snprintf(o->cur_stream, sizeof o->cur_stream, "%s", o->target);
    snprintf(o->cur_ip, sizeof o->cur_ip, "%s", source_ip);
    pthread_mutex_unlock(&o->lock);
}

static void configure_output(struct output *o)
{
    set_target(o, ocfg(o->n, "STREAM", ""), ocfg(o->n, "SOURCE_IP", ""), ocfg(o->n, "BACKUP_STREAM", ""));
    snprintf(o->home_stream, sizeof o->home_stream, "%s", ocfg(o->n, "STREAM", ""));
    snprintf(o->home_ip, sizeof o->home_ip, "%s", ocfg(o->n, "SOURCE_IP", ""));
    snprintf(o->home_backup, sizeof o->home_backup, "%s", ocfg(o->n, "BACKUP_STREAM", ""));
    /* A live switch from before a restart: the saved settings win. (The file is the web interface's, in a
     * directory only it can write to: noted, not removed.) */
    char path[64];
    struct stat st;
    snprintf(path, sizeof path, CTL_DIR "/out%d.source", o->n);
    o->source_stale = stat(path, &st) ? 0 : (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    o->rot_s = ocfg(o->n, "ROTATE", "0");
    o->mirror_s = ocfg(o->n, "MIRROR", "none");
    o->audio_s = ocfg(o->n, "AUDIO", "hdmi");
    o->standby_min = atoi(ocfg(o->n, "STANDBY_MIN", "0"));
    o->cec = !strcmp(ocfg(o->n, "CEC", "0"), "1");
    o->cec_remote = !strcmp(ocfg(o->n, "CEC_REMOTE", "0"), "1"); /* experimental: off unless chosen */
    snprintf(o->ov_target, sizeof o->ov_target, "%s", ocfg(o->n, "OVERLAY", ""));
    snprintf(o->ov_ip, sizeof o->ov_ip, "%s", ocfg(o->n, "OVERLAY_SOURCE_IP", ""));
    o->brightness = atoi(ocfg(o->n, "BRIGHTNESS", "0"));
    if (o->brightness < -50)
        o->brightness = -50;
    if (o->brightness > 50)
        o->brightness = 50;
    o->audio_delay_ms = atoi(ocfg(o->n, "AUDIO_DELAY_MS", "80"));
    if (o->audio_delay_ms < 20)
        o->audio_delay_ms = 20;
    if (o->audio_delay_ms > 1000)
        o->audio_delay_ms = 1000;
    o->low_delay = !strcmp(ocfg(o->n, "LOW_DELAY", "0"), "1");
    o->pacing = !o->low_delay && !strcmp(ocfg(o->n, "PACING", "fast"), "smooth"); /* experimental: off unless chosen */
    o->disabled = !strcmp(ocfg(o->n, "ENABLED", "1"), "0");
    char shown[sizeof o->target];
    stream_shown(o->target, shown, sizeof shown);
    if (o->disabled)
        LOG("output %d: disabled", o->n);
    else
        LOG("output %d: looking for %s stream %s from %s%s%s", o->n,
            !strncasecmp(o->target, "rtp://", 6) ? "H.264 RTP" : !strncasecmp(o->target, "srt://", 6) ? "SRT" : "NDI",
            shown, *o->source_ip ? o->source_ip : "any host", *o->backup ? ", backup " : "", o->backup);
    if (!o->disabled && *o->ov_target)
        LOG("output %d: overlay %s from %s", o->n, o->ov_target, *o->ov_ip ? o->ov_ip : "any host");
}

/* ------------------------------------------------------------------ mixer (switcher)
 *
 * PINDI_MIXER=1: this device switches between up to MIX_SRC NDI sources (PINDI_MIXER_SRC<k>, _IP, _LABEL). Each
 * output has a role (PINDI_OUT<n>_MIXER): program (the source on air, full quality, with its sound and the
 * overlay PINDI_MIXER_OVERLAY on the overlay plane), preview (the source that goes on air at the next cut) or
 * multiview (every source small, preview and program large, with tally borders). An output without a role plays
 * its own stream as usual.
 *
 * The web UI (or the API) writes the wanted state to CTL_DIR/mixer: "program=<k>", "preview=<k>",
 * "overlay=<0|1>". A cut is the web UI swapping program and preview: the player only applies states. It looks
 * at the file on every pass of its loops and writes the state it reached to RUN_DIR/mixer.
 *
 * One thread (mix_av_thread) feeds every program and preview output from two full-quality receivers, the
 * program's and the preview's. The preview's is kept connected and decoding, so a cut only swaps the two: the
 * next frame shown is the new program's, with no reconnect (SpeedHQ has only keyframes). Another thread
 * (mix_mv_thread) receives every source's low-bandwidth stream and draws the multiview. Senders are told which
 * source is on program and preview (NDI tally): cameras with tally lights show it. */

static void uyvy_fill(uint8_t *d, int stride, int x, int y, int w, int h, int Y, int U, int V);

/* An NDI output of the mixer (PROGRAM, PREVIEW, MULTIVIEW): 1920x1080 UYVY pictures from one mixer thread
 * (ndi_out_buf, then ndi_out_commit). Its own thread sends the newest (NDI compresses on the sending thread, so
 * a slow compression never holds up the mixer; pictures in between are dropped) and sends the last one again every
 * 200 ms while nothing newer comes, so a receiver that connects during a still (BLANK, a lost source) gets a
 * picture. While no one receives it, the mixer hands it a picture only every 200 ms. */
struct ndi_out {
    char name[16];
    bool on;                 /* set up (PINDI_MIXER_NDI_<NAME>) */
    int max_fps;             /* at most this many pictures a second (0: as they come) */
    NDIlib_send_instance_t send;
    pthread_t thr;
    bool started;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *buf[3];         /* by index: spare (the mixer fills it), pending, sending */
    int spare, pending, sending;
    bool fresh;              /* pending holds a picture not sent yet */
    int fr_n, fr_d;          /* the pending picture's frame rate */
    int conns;               /* receivers connected (atomic) */
    uint64_t last_put;       /* the mixer thread's: when it last handed one over */
    uint64_t sent;           /* pictures sent (atomic) */
};

#define NDI_OUT_SZ ((size_t)1920 * 1080 * 2)

static void mix_publish(void);

/* The mixer thread: is a picture wanted now? */
static bool ndi_out_wants(struct ndi_out *o, uint64_t now)
{
    if (!o->started)
        return false;
    if (__atomic_load_n(&o->conns, __ATOMIC_RELAXED) <= 0)
        return now - o->last_put >= 200;
    return !o->max_fps || now - o->last_put >= (uint64_t)(1000 / o->max_fps - 3); /* 60p -> every other one */
}

/* The mixer thread: the buffer to draw the next picture in (1920x1080 UYVY, 3840 bytes a row). */
static uint8_t *ndi_out_buf(struct ndi_out *o)
{
    return o->buf[o->spare];
}

/* The mixer thread: the picture in ndi_out_buf is ready, at frame rate n/d. */
static void ndi_out_commit(struct ndi_out *o, int n, int d, uint64_t now)
{
    pthread_mutex_lock(&o->mu);
    int t = o->pending;
    o->pending = o->spare;
    o->spare = t;
    o->fresh = true;
    o->fr_n = n > 0 && d > 0 ? n : 30;
    o->fr_d = n > 0 && d > 0 ? d : 1;
    pthread_cond_signal(&o->cv);
    pthread_mutex_unlock(&o->mu);
    o->last_put = now;
}

/* The mixer thread: a UYVY picture (1920x1080, 3840 bytes a row) as the next one. */
static void ndi_out_put(struct ndi_out *o, const uint8_t *uyvy, int n, int d, uint64_t now)
{
    memcpy(ndi_out_buf(o), uyvy, NDI_OUT_SZ);
    ndi_out_commit(o, n, d, now);
}

/* Sound (the program's), passed on as received, while someone receives it. */
static void ndi_out_audio(struct ndi_out *o, const NDIlib_audio_frame_v3_t *a)
{
    if (o->started && __atomic_load_n(&o->conns, __ATOMIC_RELAXED) > 0)
        ndi->send_send_audio_v3(o->send, a);
}

static void *ndi_out_thread(void *arg)
{
    struct ndi_out *o = arg;
    uint64_t last_send = 0, last_conns = 0;
    bool have = false;
    int n = 30, d = 1;
    while (running) {
        pthread_mutex_lock(&o->mu);
        if (!o->fresh) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&o->cv, &o->mu, &ts);
        }
        bool fresh = o->fresh;
        if (fresh) {
            int t = o->sending;
            o->sending = o->pending;
            o->pending = t;
            o->fresh = false;
            n = o->fr_n;
            d = o->fr_d;
            have = true;
        }
        const uint8_t *px = o->buf[o->sending];
        pthread_mutex_unlock(&o->mu);
        uint64_t now = now_ms();
        if (now - last_conns >= 500) {
            int c = ndi->send_get_no_connections(o->send, 0);
            if (c != __atomic_exchange_n(&o->conns, c, __ATOMIC_RELAXED)) {
                LOG("mixer: NDI output %s: %d receiver%s", o->name, c, c == 1 ? "" : "s");
                mix_publish(); /* the web UI shows who receives it */
            }
            last_conns = now;
        }
        if (!have || (!fresh && now - last_send < 200) || !__atomic_load_n(&o->conns, __ATOMIC_RELAXED))
            continue;
        NDIlib_video_frame_v2_t f = { .xres = 1920, .yres = 1080, .FourCC = NDIlib_FourCC_video_type_UYVY,
                                      .frame_rate_N = n, .frame_rate_D = d, .picture_aspect_ratio = 16.0f / 9.0f,
                                      .frame_format_type = NDIlib_frame_format_type_progressive,
                                      .timecode = NDIlib_send_timecode_synthesize, .p_data = (uint8_t *)px,
                                      .line_stride_in_bytes = 3840 };
        ndi->send_send_video_v2(o->send, &f); /* synchronous: px is free again when it returns */
        __atomic_add_fetch(&o->sent, 1, __ATOMIC_RELAXED);
        last_send = now;
    }
    return NULL;
}

/* Start NDI output o (name: what receivers see after the device's name), black until the first picture. */
static void ndi_out_start(struct ndi_out *o)
{
    if (!o->on || o->started)
        return;
    for (int i = 0; i < 3; i++) {
        o->buf[i] = malloc(NDI_OUT_SZ);
        if (!o->buf[i])
            return;
        uyvy_fill(o->buf[i], 3840, 0, 0, 1920, 1080, 16, 128, 128);
    }
    o->spare = 0;
    o->pending = 1;
    o->sending = 2;
    NDIlib_send_create_t sc = { .p_ndi_name = o->name, .p_groups = NULL, .clock_video = false,
                                .clock_audio = false };
    o->send = ndi->send_create(&sc);
    if (!o->send) {
        LOG("mixer: cannot create the NDI output %s", o->name);
        return;
    }
    pthread_mutex_init(&o->mu, NULL);
    pthread_cond_init(&o->cv, NULL);
    o->fresh = true; /* black, for a receiver that connects before the first picture */
    o->fr_n = 30;
    o->fr_d = 1;
    if (pthread_create(&o->thr, NULL, ndi_out_thread, o)) {
        ndi->send_destroy(o->send);
        o->send = NULL;
        return;
    }
    o->started = true;
    LOG("mixer: NDI output %s", o->name);
}

static void ndi_out_stop(struct ndi_out *o)
{
    if (!o->started)
        return;
    pthread_join(o->thr, NULL);
    ndi->send_destroy(o->send);
    for (int i = 0; i < 3; i++)
        free(o->buf[i]);
    o->started = false;
}

#define MIX_SRC 10
enum { MIX_NONE, MIX_PROGRAM, MIX_PREVIEW, MIX_MULTIVIEW };
static const char *const mix_role_names[] = { "", "program", "preview", "multiview" };
/* What is known of a source, worst to best: the highest of the two threads' views is published. */
enum { MS_NOTFOUND, MS_VISIBLE, MS_CONNECTING, MS_NOVIDEO, MS_LIVE };
static const char *const mix_state_names[] = { "not found", "on the network", "connecting", "no video", "live" };

static struct {
    bool on;      /* mixer mode, with at least one source and one output that has a role */
    struct { bool set; char stream[160], ip[64], label[64]; } src[MIX_SRC];
    char ovl[160], ovl_ip[64];
    pthread_t av_thr, mv_thr, deck_thr;
    struct ndi_out ndi[3]; /* the NDI outputs: PROGRAM, PREVIEW, MULTIVIEW */
    bool av_started, mv_started, deck_started;
    pthread_mutex_t lock;
    /* lock: */
    int program, preview; /* 1-based source numbers */
    bool overlay;
    bool blank;           /* program black and silent (the overlay off with it) */
    bool freeze;          /* program picture held (the sound goes on); a new program or BLANK ends it */
    unsigned trans;       /* the web UI's transition number, as last read: a new one asks for a crossfade */
    bool fade_req;        /* the last change of program is to crossfade (taken by mix_av_thread) */
    int fade_ms;          /* the crossfade's length (PINDI_MIXER_FADE_MS) */
    int preview_fps;      /* the preview outputs and NDI PREVIEW: at most this many pictures a second (0: all) */
    int thumb_fps;        /* the multiview's small views: pictures a second (its large ones: MV_FPS) */
    int program_fps;      /* the program outputs and NDI PROGRAM: at most this many pictures a second (0: all) */
    uint64_t ctl_mtime, ctl_ino; /* CTL_DIR/mixer as last read (written by rename: a new inode each time) */
    int lvl_av[MIX_SRC], lvl_mv[MIX_SRC]; /* MS_*: what each thread sees of each source */
    bool visible[MIX_SRC];
    bool fields[MIX_SRC]; /* sources that sent fields (interlaced): received as whole frames (atomic) */
    char vid[MIX_SRC][48];
    char published[1024];
    /* The overlay for NDI PROGRAM from the program display's overlay receiver (mix_ovl_out), where there is one:
     * the stream received in full once, not twice. ovl_lock: */
    pthread_mutex_t ovl_lock;
    uint8_t *ovl_y, *ovl_a; /* its newest picture, as mv_ovl_take makes it */
    bool ovl_has;           /* there is one (with alpha) */
    unsigned ovl_seq;       /* a new one in them (atomic) */
    bool ovl_want;          /* NDI PROGRAM wants it: received, the overlay on (atomic) */
    bool behind;            /* the Pi can't keep up: the operator's pictures slowed down (atomic; mix_behind) */
} mix = { .lock = PTHREAD_MUTEX_INITIALIZER, .ovl_lock = PTHREAD_MUTEX_INITIALIZER };

static void mix_publish(void);
static bool mix_read(const char *path, int *p, int *v, int *g, int *b, int *z, unsigned *trans);

/* The source's name for people: its label, else its stream name. */
static const char *mix_label(int k)
{
    return *mix.src[k - 1].label ? mix.src[k - 1].label : mix.src[k - 1].stream;
}

/* The overlay shown or not: the overlay of every program output. */
static void mix_overlay_apply(bool on)
{
    for (int i = 0; i < nout; i++)
        if (outs[i].mix_role == MIX_PROGRAM)
            __atomic_store_n(&outs[i].ov_mute, !on, __ATOMIC_RELAXED);
    wake();
}

/* A change of what the mixer shows, from the web UI (mix_poll) or the Stream Deck. p, v: source numbers (0 or a
 * source not set up: unchanged); overlay, blank, freeze: 0 or 1 (-1: unchanged); fade: a new program crossfades
 * in. A new program, or BLANK going on, ends a freeze. */
static void mix_set(int p, int v, int overlay, int blank, int freeze, bool fade)
{
    pthread_mutex_lock(&mix.lock);
    int old_p = mix.program, old_v = mix.preview;
    bool old_g = mix.overlay, old_b = mix.blank, old_z = mix.freeze;
    if (p >= 1 && p <= MIX_SRC && mix.src[p - 1].set)
        mix.program = p;
    if (v >= 1 && v <= MIX_SRC && mix.src[v - 1].set)
        mix.preview = v;
    if (overlay >= 0)
        mix.overlay = overlay;
    if (blank >= 0)
        mix.blank = blank;
    if (freeze >= 0)
        mix.freeze = freeze;
    if (mix.program != old_p || (mix.blank && !old_b))
        mix.freeze = false;
    bool changed = mix.program != old_p || mix.preview != old_v || mix.overlay != old_g || mix.blank != old_b ||
                   mix.freeze != old_z;
    bool shown_changed = mix.overlay != old_g || mix.blank != old_b;
    if (mix.program != old_p)
        mix.fade_req = fade && mix.fade_ms > 0;
    int np = mix.program, nv = mix.preview;
    bool ng = mix.overlay, nb = mix.blank, nz = mix.freeze;
    pthread_mutex_unlock(&mix.lock);
    if (!changed)
        return;
    if (shown_changed)
        mix_overlay_apply(ng && !nb);
    LOG("mixer: program %d (%s)%s, preview %d (%s), overlay %s%s%s", np, mix_label(np),
        np != old_p && fade ? " by crossfade" : "", nv, mix_label(nv), ng ? "on" : "off", nb ? ", BLANK" : "",
        nz ? ", FROZEN" : "");
    mix_publish();
}

/* Any thread of the mixer: take a new CTL_DIR/mixer. Numbers of sources that are not set up are ignored. */
static void mix_poll(void)
{
    struct stat st;
    if (stat(CTL_DIR "/mixer", &st))
        return;
    uint64_t mtime = (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    pthread_mutex_lock(&mix.lock);
    bool same = mtime == mix.ctl_mtime && (uint64_t)st.st_ino == mix.ctl_ino;
    mix.ctl_mtime = mtime;
    mix.ctl_ino = (uint64_t)st.st_ino;
    pthread_mutex_unlock(&mix.lock);
    if (same)
        return;
    int p, v, g, b, z;
    unsigned trans;
    if (!mix_read(CTL_DIR "/mixer", &p, &v, &g, &b, &z, &trans))
        return;
    pthread_mutex_lock(&mix.lock);
    bool fade = trans != mix.trans;
    mix.trans = trans;
    pthread_mutex_unlock(&mix.lock);
    mix_set(p, v, g, b, z, fade);
}

/* A mixer state file (CTL_DIR/mixer or RUN_DIR/mixer): program, preview (0: not in it), overlay, blank, freeze
 * (-1: not in it), transition number. */
static bool mix_read(const char *path, int *p, int *v, int *g, int *b, int *z, unsigned *trans)
{
    *p = *v = 0;
    *g = *b = *z = -1;
    *trans = 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "program=", 8))
            *p = atoi(line + 8);
        else if (!strncmp(line, "preview=", 8))
            *v = atoi(line + 8);
        else if (!strncmp(line, "overlay=", 8))
            *g = atoi(line + 8) != 0;
        else if (!strncmp(line, "blank=", 6))
            *b = atoi(line + 6) != 0;
        else if (!strncmp(line, "freeze=", 7))
            *z = atoi(line + 7) != 0;
        else if (!strncmp(line, "trans=", 6))
            *trans = (unsigned)strtoul(line + 6, NULL, 10);
    }
    fclose(f);
    return true;
}

/* RUN_DIR/mixer for the web UI and the API, when it changed. */
static void mix_publish(void)
{
    char buf[sizeof mix.published];
    pthread_mutex_lock(&mix.lock);
    size_t len = (size_t)snprintf(buf, sizeof buf, "program=%d\npreview=%d\noverlay=%d\nblank=%d\nfreeze=%d\n%s",
                                  mix.program, mix.preview, mix.overlay, mix.blank, mix.freeze,
                                  __atomic_load_n(&mix.behind, __ATOMIC_RELAXED) ? "behind=1\n" : "");
    static const char *const ndi_keys[3] = { "program", "preview", "multiview" };
    for (int i = 0; i < 3 && len < sizeof buf; i++)
        if (mix.ndi[i].started)
            len += (size_t)snprintf(buf + len, sizeof buf - len, "ndi_%s=%d\n", ndi_keys[i],
                                    __atomic_load_n(&mix.ndi[i].conns, __ATOMIC_RELAXED));
    for (int k = 1; k <= MIX_SRC && len < sizeof buf; k++) {
        if (!mix.src[k - 1].set)
            continue;
        int lvl = mix.lvl_av[k - 1] > mix.lvl_mv[k - 1] ? mix.lvl_av[k - 1] : mix.lvl_mv[k - 1];
        if (lvl < MS_VISIBLE && mix.visible[k - 1])
            lvl = MS_VISIBLE;
        len += (size_t)snprintf(buf + len, sizeof buf - len, "src%d=%s\t%s\n", k, mix_state_names[lvl],
                                lvl == MS_LIVE ? mix.vid[k - 1] : "");
    }
    bool write = strcmp(buf, mix.published) != 0;
    if (write)
        snprintf(mix.published, sizeof mix.published, "%s", buf);
    pthread_mutex_unlock(&mix.lock);
    if (write)
        write_file_atomic(RUN_DIR "/mixer", buf);
}

/* A thread's view of source k changed (lvl: MS_*; av: the program/preview thread, else the multiview's). */
static void mix_source_state(bool av, int k, int lvl, const char *vid)
{
    pthread_mutex_lock(&mix.lock);
    int *p = av ? &mix.lvl_av[k - 1] : &mix.lvl_mv[k - 1];
    bool changed = *p != lvl || (vid && strcmp(vid, mix.vid[k - 1]));
    *p = lvl;
    if (vid)
        snprintf(mix.vid[k - 1], sizeof mix.vid[k - 1], "%s", vid);
    pthread_mutex_unlock(&mix.lock);
    if (changed)
        mix_publish();
}

/* The discovered sources: which configured ones are on the network. */
static void mix_visible(const NDIlib_source_t *srcs, uint32_t count);

/* A stream among the discovered sources: by its stream name (or the whole "HOST (STREAM)" name), from IP ip if
 * that isn't empty. */
static const NDIlib_source_t *mix_find_stream(const NDIlib_source_t *srcs, uint32_t count, const char *want,
                                              const char *ip)
{
    for (uint32_t i = 0; i < count; i++) {
        if (!srcs[i].p_ndi_name || (strcasecmp(srcs[i].p_ndi_name, want) && !name_matches(srcs[i].p_ndi_name, want, "")))
            continue;
        if (*ip && !url_has_ip(srcs[i].p_url_address, ip))
            continue;
        return &srcs[i];
    }
    return NULL;
}

/* Source k among the discovered sources. */
static const NDIlib_source_t *mix_find(const NDIlib_source_t *srcs, uint32_t count, int k)
{
    return mix_find_stream(srcs, count, mix.src[k - 1].stream, mix.src[k - 1].ip);
}

static void mix_visible(const NDIlib_source_t *srcs, uint32_t count)
{
    bool vis[MIX_SRC], changed = false;
    for (int k = 1; k <= MIX_SRC; k++)
        vis[k - 1] = mix.src[k - 1].set && mix_find(srcs, count, k);
    pthread_mutex_lock(&mix.lock);
    for (int k = 0; k < MIX_SRC; k++) {
        changed |= mix.visible[k] != vis[k];
        mix.visible[k] = vis[k];
    }
    pthread_mutex_unlock(&mix.lock);
    if (changed)
        mix_publish();
}

/* Discovery for the mixer's threads: PINDI_EXTRA_IPS and every source's IP are asked directly (other subnets). */
static NDIlib_find_instance_t mix_find_create(void)
{
    char ips[1024];
    size_t len = (size_t)snprintf(ips, sizeof ips, "%s", cfg("PINDI_EXTRA_IPS", ""));
    for (int k = 0; k < MIX_SRC && len < sizeof ips; k++)
        if (mix.src[k].set && *mix.src[k].ip)
            len += (size_t)snprintf(ips + len, sizeof ips - len, "%s%s", len ? "," : "", mix.src[k].ip);
    NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL, .p_extra_ips = *ips ? ips : NULL };
    return ndi->find_create_v2(&fc);
}

/* The output whose thread keeps the web UI's list of visible sources (sources_owner) has this role. */
static bool mix_sources_owner(int role)
{
    for (int i = 0; i < nout; i++)
        if (sources_owner(&outs[i]))
            return outs[i].mix_role == role;
    return false;
}

/* ---- program and preview */

/* One of the two full-quality receivers: for source k (0 = none). */
struct mix_rx {
    NDIlib_recv_instance_t recv;
    int k;
    char src[256], url[128], vid[48];
    bool got;                    /* a frame since it connected */
    uint64_t start, alive, frame; /* ms: connected, last seen connected, last frame */
    int tally;                   /* what the sender was told: 0 nothing, MIX_PROGRAM, MIX_PREVIEW; -1 not yet */
    NDIlib_video_frame_v2_t last; /* its newest frame, kept: a cut shows it at once (senders of still pictures */
    bool held;                    /* send one only now and then) */
};

/* The colour format of the mixer's receivers of source k (1-based), where UYVY is shown: as the sender's codec
 * gives it (UYVY, or UYVA with alpha: a plane after the picture, ignored), not converted. A source with alpha in
 * UYVY_BGRA would come as BGRA, made RGB by the NDI library, then YUV again here: twice the work, each frame. That
 * format gives fields of interlaced sources apart, though: those, once seen (mix_fields), as whole frames. */
static NDIlib_recv_color_format_e mix_color(int k)
{
    return k >= 1 && k <= MIX_SRC && __atomic_load_n(&mix.fields[k - 1], __ATOMIC_RELAXED)
               ? NDIlib_recv_color_format_UYVY_BGRA
               : NDIlib_recv_color_format_fastest;
}

/* Frame v from source k is a field: noted, the receiver to be made again (frames). */
static bool mix_fields(const NDIlib_video_frame_v2_t *v, int k)
{
    if (v->frame_format_type != NDIlib_frame_format_type_field_0 &&
        v->frame_format_type != NDIlib_frame_format_type_field_1)
        return false;
    if (k >= 1 && k <= MIX_SRC && !__atomic_exchange_n(&mix.fields[k - 1], true, __ATOMIC_RELAXED))
        LOG("mixer: source %d (%s): interlaced, received again as whole frames", k, mix_label(k));
    return true;
}

/* Overlay thread of output o: NDI PROGRAM wants its pictures. */
static bool mix_ovl_wanted(const struct output *o)
{
    return o == mix_ovl_out && __atomic_load_n(&mix.ovl_want, __ATOMIC_RELAXED);
}

static bool mv_ovl_take(const NDIlib_video_frame_v2_t *v, uint8_t *gy, uint8_t *ga, int gw, int gh);

/* While the Pi is behind (mix.behind), the operator's pictures come fewer a second; the program never does. */
static bool mix_is_behind(void)
{
    return __atomic_load_n(&mix.behind, __ATOMIC_RELAXED);
}

static int mix_preview_fps(void)
{
    int f = mix.preview_fps;
    return mix_is_behind() && (!f || f > 15) ? 15 : f;
}

static int mix_thumb_fps(void)
{
    return mix_is_behind() && mix.thumb_fps > 5 ? 5 : mix.thumb_fps;
}

/* The overlay for NDI PROGRAM: converted at most every this many ms. */
static int mix_ovl_ms(void)
{
    return mix_is_behind() ? 66 : 33;
}

/* MemAvailable in MB, or -1. */
static long mem_available_mb(void)
{
    long kb = -1;
    char line[128];
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "MemAvailable: %ld", &kb) == 1)
            break;
    if (f)
        fclose(f);
    return kb < 0 ? -1 : kb / 1024;
}

/* Overlay thread: picture v (NULL: none) for NDI PROGRAM. */
static void mix_ovl_put(const NDIlib_video_frame_v2_t *v)
{
    pthread_mutex_lock(&mix.ovl_lock);
    mix.ovl_has = v && mix.ovl_y && mix.ovl_a && mv_ovl_take(v, mix.ovl_y, mix.ovl_a, 1920, 1080);
    __atomic_add_fetch(&mix.ovl_seq, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&mix.ovl_lock);
}

static void mix_rx_close(struct mix_rx *r)
{
    if (r->held)
        ndi->recv_free_video_v2(r->recv, &r->last);
    r->held = false;
    if (r->recv)
        ndi->recv_destroy(r->recv);
    r->recv = NULL;
    r->got = false;
    r->vid[0] = 0;
    r->tally = -1;
}

/* Program and preview frames all go to their outputs as 1920x1080 UYVY (see mix_post). */
static bool mix_uniform(const NDIlib_video_frame_v2_t *v, uint8_t *buf, NDIlib_video_frame_v2_t *out);
static void mix_ndi_video(struct ndi_out *o, const NDIlib_video_frame_v2_t *v, const uint8_t *uyvy, const uint8_t *oy,
                          const uint8_t *oa, bool force, uint64_t now);
static bool mv_ovl_take(const NDIlib_video_frame_v2_t *v, uint8_t *gy, uint8_t *ga, int gw, int gh);

/* A frame to outputs os (n of them). Where the plane takes UYVY, every frame is made 1920x1080 UYVY first if it
 * isn't (scaled in its aspect ratio, RGB converted): a new size or pixel format makes an output put its splash up
 * while it changes its buffers, and a cut between two sources must not do that. buf: 1920x1080x2 bytes. */
static void mix_post(struct output **os, int n, const NDIlib_video_frame_v2_t *v, uint8_t *buf, bool uniform,
                     uint64_t recv_us)
{
    if (!n)
        return;
    NDIlib_video_frame_v2_t u;
    if (uniform && buf && mix_uniform(v, buf, &u))
        v = &u;
    for (int i = 0; i < n; i++)
        post_frame(os[i], v, recv_us);
}

/* For the crossfade: frame v's picture as 1920x1080 UYVY (3840 bytes a row): its own data if it is one, else
 * made one in buf. NULL: it can't be shown. */
static const uint8_t *mix_uyvy(const NDIlib_video_frame_v2_t *v, uint8_t *buf)
{
    uint32_t cc = (uint32_t)v->FourCC;
    if ((cc == NDIlib_FourCC_video_type_UYVY || cc == NDIlib_FourCC_video_type_UYVA) && v->xres == 1920 &&
        v->yres == 1080 && v->line_stride_in_bytes == 3840)
        return v->p_data;
    NDIlib_video_frame_v2_t u;
    return mix_uniform(v, buf, &u) ? buf : NULL;
}

/* d = a faded into b, t of 256 of the way (bytes of UYVY: the same mix for luma and chroma). */
static void mix_blend(const uint8_t *a, const uint8_t *b, uint8_t *d, size_t n, int t)
{
    for (size_t i = 0; i < n; i++)
        d[i] = (uint8_t)((a[i] * (256 - t) + b[i] * t) >> 8);
}

/* Status of the program or preview outputs (list os, n of them) for receiver r. */
static void mix_status(struct output **os, int n, const struct mix_rx *r, uint64_t now)
{
    for (int i = 0; i < n; i++) {
        struct output *o = os[i];
        if (r->k && strcmp(o->target, mix.src[r->k - 1].stream)) { /* what its splash says it waits for */
            snprintf(o->target, sizeof o->target, "%s", mix.src[r->k - 1].stream);
            snprintf(o->source_ip, sizeof o->source_ip, "%s", mix.src[r->k - 1].ip);
        }
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            status_set(o, "no monitor", "", "", "");
        else if (!r->k)
            status_set(o, "no sources set up", "", "", "");
        else if (!r->recv)
            status_set(o, "searching", "", "", "");
        else if (!r->got || now - r->frame > 3000)
            status_set(o, r->got ? "connected, no frames" : "connecting", r->src, r->url, "");
        else
            status_set(o, "playing", r->src, r->url, r->vid);
    }
}

static void *mix_av_thread(void *arg)
{
    (void)arg;
    struct output *P[MAX_OUT], *V[MAX_OUT], *A[MAX_OUT];
    int np = 0, nv = 0, na = 0;
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->disabled)
            continue;
        if (o->mix_role == MIX_PROGRAM)
            P[np++] = A[na++] = o;
        else if (o->mix_role == MIX_PREVIEW)
            V[nv++] = A[na++] = o;
    }
    struct ndi_out *NP = &mix.ndi[0], *NV = &mix.ndi[1]; /* the NDI outputs PROGRAM and PREVIEW, if on */
    bool nout_on = NP->started || NV->started;
    if (!na && !nout_on)
        return NULL;
    /* The plane decides the pixel format, as in receiver(); BGRA (a source with alpha) can go on any plane. Only
     * NDI outputs: UYVY, what they send. */
    bool uniform = !na || A[0]->has_uyvy || A[0]->has_nv16;
    uint8_t *ubuf = uniform ? malloc((size_t)1920 * 1080 * 2) : NULL;
    /* The crossfade (only where frames are made uniform): the old and the new program as UYVY, and their mix. */
    const size_t FSZ = (size_t)1920 * 1080 * 2;
    uint8_t *fa = uniform ? malloc(FSZ) : NULL, *fb = uniform ? malloc(FSZ) : NULL, *fo = uniform ? malloc(FSZ) : NULL;
    bool can_fade = fa && fb && fo;
    bool fading = false;
    int fade_from = -1, fade_k = 0;   /* the old program's receiver and source while fading */
    uint64_t fade_t0 = 0, fade_post = 0, prev_post = 0, prog_post = 0;
    /* Blank: a black frame on the program outputs, in their format (UYVY, else 32-bit). */
    NDIlib_video_frame_v2_t black = { .xres = 1920, .yres = 1080, .frame_rate_N = 30, .frame_rate_D = 1,
                                      .picture_aspect_ratio = 16.0f / 9.0f, .timestamp = INT64_MAX,
                                      .frame_format_type = NDIlib_frame_format_type_progressive };
    black.FourCC = uniform ? NDIlib_FourCC_video_type_UYVY : NDIlib_FourCC_video_type_BGRX;
    black.line_stride_in_bytes = uniform ? 3840 : 7680;
    black.p_data = malloc((size_t)black.line_stride_in_bytes * 1080);
    if (black.p_data) {
        if (uniform)
            uyvy_fill(black.p_data, 3840, 0, 0, 1920, 1080, 16, 128, 128);
        else
            memset(black.p_data, 0, (size_t)7680 * 1080);
    }
    bool shown_blank = false;
    /* FREEZE: the program's picture when it was frozen (for PROGRAM's NDI output, which lays the overlay over it). */
    bool shown_frozen = false, fz_ok = false;
    uint8_t *fz = NP->started ? malloc(FSZ) : NULL, *fzc = NP->started ? malloc(FSZ) : NULL;
    bool publish_sources = mix_sources_owner(MIX_PROGRAM) || mix_sources_owner(MIX_PREVIEW);
    int stats_ms = atoi(cfg("PINDI_STATS_SEC", "60")) * 1000;
    for (int i = 0; i < np; i++)
        if (strcasecmp(P[i]->audio_s, "off"))
            audio_info(P[i], "");
    for (int i = 0; i < nv; i++)
        audio_info(V[i], "off (preview)");

    struct mix_rx rx[2] = { { .tally = -1 }, { .tally = -1 } };
    NDIlib_find_instance_t find = NULL;
    uint64_t find_created = 0, last_list = 0, last_sources = 0, last_stats = 0, last_found = 0;
    uint64_t prog_since = 0, prev_since = 0;
    int shown_slot = -1, shown_k = 0; /* the receiver and source on the program outputs */
    int shown_vk = 0;                  /* the source on the preview outputs */
    bool prog_splash = false, prev_splash = false; /* those outputs show their splash (source lost) */
    /* Once something was on air, the program outputs never show their splash: a source that stops sending stays
     * on its last picture (prog_hold), a cut to one with none yet is black until its first. */
    bool prog_shown = false, prog_hold = false;
    /* The overlay for PROGRAM's NDI output, in full (on the program displays it has a plane of its own): its newest
     * picture as UYVY and alpha, laid over each program picture while the overlay is on. */
    bool want_orx = NP->started && *mix.ovl;
    struct mix_rx orx = { .tally = -1 };
    uint8_t *oy = want_orx ? malloc(NDI_OUT_SZ) : NULL, *oa = want_orx ? malloc((size_t)1920 * 1080) : NULL;
    if (!oy || !oa)
        want_orx = false;
    bool ohas = false, o_noalpha_logged = false, ndi_ovl = false;
    uint64_t np_seen = 0, o_conv = 0; /* PROGRAM last had a receiver; the overlay last converted */
    unsigned o_seq = 0;               /* mix.ovl_seq as last taken */
    uint64_t behind_check = 0, behind_at = 0; /* the Pi behind: last checked, last seen */
    NDIlib_recv_instance_t behind_recv = NULL; /* whose counters behind_tot and behind_drop are */
    long long behind_tot = 0, behind_drop = 0;

    while (running) {
        uint64_t now = now_ms();
        mix_poll();
        pthread_mutex_lock(&mix.lock);
        int want_p = mix.program, want_v = mix.preview;
        bool blank = mix.blank, fade_req = mix.fade_req, ovl_on = mix.overlay && !mix.blank, frozen = mix.freeze;
        mix.fade_req = false;
        pthread_mutex_unlock(&mix.lock);
        if (want_v == want_p)
            want_v = 0;
        /* The overlay is received for PROGRAM only while something receives PROGRAM (and 10 s after): it is a
         * full stream to decode, and converting it costs as much again. */
        bool np_live = NP->started && __atomic_load_n(&NP->conns, __ATOMIC_RELAXED) > 0;
        if (np_live)
            np_seen = now;
        bool orx_need = want_orx && np_seen && now - np_seen < 10000;
        /* From the program display's overlay receiver while it has one (and the display can show it). */
        bool shared = want_orx && mix_ovl_out && mix_ovl_out->ov_thr_started &&
                      !__atomic_load_n(&mix_ovl_out->ov_broken, __ATOMIC_RELAXED);
        __atomic_store_n(&mix.ovl_want, shared && orx_need && ovl_on, __ATOMIC_RELAXED);
        bool show_ovl = ovl_on && ohas; /* the overlay over PROGRAM's NDI pictures */
        const uint8_t *noy = show_ovl ? oy : NULL, *noa = show_ovl ? oa : NULL;

        bool usable = nout_on; /* NDI outputs: always receive */
        for (int i = 0; i < na; i++) {
            pthread_mutex_lock(&A[i]->lock);
            usable |= A[i]->usable;
            pthread_mutex_unlock(&A[i]->lock);
        }
        if (!usable) { /* no monitor on any of them: receive nothing, still discover for the web UI */
            for (int s = 0; s < 2; s++)
                if (rx[s].recv) {
                    LOG("mixer: no monitor on the program and preview outputs, disconnecting %s", rx[s].src);
                    mix_rx_close(&rx[s]);
                    mix_source_state(true, rx[s].k, MS_NOTFOUND, NULL);
                }
            for (int i = 0; i < np; i++)
                audio_close(P[i]);
            mix_status(A, na, &rx[0], now);
            if (!find && !access("/run/avahi-daemon/socket", F_OK)) {
                find = mix_find_create();
                find_created = now;
            }
            if (find && now - last_sources >= 2000) {
                uint32_t count = 0;
                const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
                if (publish_sources)
                    sources_publish(srcs, count);
                mix_visible(srcs, count);
                last_sources = now;
            }
            usleep(300000);
            continue;
        }

        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                for (int i = 0; i < na; i++)
                    status_set(A[i], "waiting for network", "", "", "");
                usleep(100000);
                continue;
            }
            find = mix_find_create();
            find_created = last_list = now;
            if (!find) {
                LOG("mixer: cannot create finder");
                usleep(1000000);
                continue;
            }
        }

        /* Which receiver holds the program and which the preview: a cut that swaps them keeps both. */
        int ip = rx[0].k == want_p ? 0 : rx[1].k == want_p ? 1 : -1;
        int iv = !want_v ? -1 : rx[0].k == want_v && ip != 0 ? 0 : rx[1].k == want_v && ip != 1 ? 1 : -1;
        if (ip < 0)
            ip = iv == 0 ? 1 : 0;
        if (want_v && iv < 0)
            iv = 1 - ip;
        if (rx[ip].k != want_p) {
            if (rx[ip].k)
                mix_source_state(true, rx[ip].k, MS_NOTFOUND, NULL);
            mix_rx_close(&rx[ip]);
            rx[ip].k = want_p;
        }
        if (iv >= 0 && rx[iv].k != want_v) {
            if (rx[iv].k)
                mix_source_state(true, rx[iv].k, MS_NOTFOUND, NULL);
            mix_rx_close(&rx[iv]);
            rx[iv].k = want_v;
        }
        if (iv < 0 && rx[1 - ip].k) { /* program and preview are the same source: one receiver */
            mix_source_state(true, rx[1 - ip].k, MS_NOTFOUND, NULL);
            mix_rx_close(&rx[1 - ip]);
            rx[1 - ip].k = 0;
        }

        /* A cut (or a new program): the sound starts afresh on the new source; the last picture stays up until
         * the new program's first frame, at most 3 s. A receiver that already delivers is shown at once. */
        if (ip != shown_slot || want_p != shown_k) {
            for (int i = 0; i < np; i++) {
                audio_close(P[i]);
                if (strcasecmp(P[i]->audio_s, "off"))
                    audio_info(P[i], "");
                P[i]->au.extra_ms = 0;
            }
            /* A crossfade: from the old program's receiver (kept, it is now the preview's) to the new one, both
             * with a recent picture. Otherwise, or while blank, a cut. */
            int from = shown_slot;
            fading = fade_req && can_fade && !blank && from >= 0 && from != ip && rx[from].k == shown_k &&
                     rx[from].held && now - rx[from].frame <= 3000 && rx[ip].held && now - rx[ip].frame <= 3000;
            if (fading) {
                fade_from = from;
                fade_k = shown_k;
                fade_t0 = now;
                fade_post = 0;
            }
            shown_slot = ip;
            shown_k = want_p;
            prog_since = now;
            prog_hold = false;
            if (!fading && !blank && rx[ip].held) { /* a cut: on air at once (its last picture, if it stopped) */
                mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
                prog_splash = false;
                prog_shown = true;
            } else if (!fading && !blank && prog_shown) { /* to a source with no picture yet: black until one */
                if (black.p_data)
                    for (int i = 0; i < np; i++)
                        post_frame(P[i], &black, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NP, NULL, NULL, NULL, NULL, true, now);
            }
        }
        /* Blank: black once, the sound off; back: the program's newest picture at once. */
        if (blank != shown_blank) {
            shown_blank = blank;
            fading = false;
            for (int i = 0; i < np; i++)
                audio_close(P[i]);
            if (blank && black.p_data)
                for (int i = 0; i < np; i++)
                    post_frame(P[i], &black, clock_us(CLOCK_MONOTONIC));
            else if (!blank && rx[ip].held)
                mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
            if (blank)
                mix_ndi_video(NP, NULL, NULL, NULL, NULL, true, now); /* black */
            else if (rx[ip].held)
                mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
            prog_shown = true;
            prog_since = now;
            prog_splash = false;
        }
        /* Freeze: the program outputs keep their picture (nothing new is posted); back: the newest at once. */
        if (frozen != shown_frozen) {
            shown_frozen = frozen;
            fz_ok = false;
            if (frozen && fz && fzc && rx[ip].held) {
                const uint8_t *u = mix_uyvy(&rx[ip].last, fzc);
                if (u) {
                    memcpy(fz, u, FSZ);
                    fz_ok = true;
                }
            }
            if (frozen && fz_ok)
                mix_ndi_video(NP, NULL, fz, noy, noa, true, now);
            else if (!blank && rx[ip].held) {
                mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
            }
            prog_since = now;
        }
        bool prog_stale = (!rx[ip].got || now - rx[ip].frame > 3000) && now - prog_since > 3000;
        if (!blank && !frozen && !prog_splash && !prog_shown && prog_stale) { /* nothing on air yet: the splash */
            for (int i = 0; i < np; i++)
                request_splash(P[i]);
            prog_splash = true;
        }
        if (prog_shown && !blank && !frozen && prog_stale != prog_hold) {
            prog_hold = prog_stale;
            if (prog_hold)
                LOG("mixer: program %d (%s): no video%s", shown_k, mix_label(shown_k),
                    rx[ip].got ? ", its last picture held" : "");
            else
                LOG("mixer: program %d (%s): video again", shown_k, mix_label(shown_k));
        }
        /* The preview outputs: the preview's receiver, or the program's when both are the same source. */
        struct mix_rx *vr = iv >= 0 ? &rx[iv] : &rx[ip];
        if (vr->k != shown_vk) {
            shown_vk = vr->k;
            prev_since = now;
            if (vr->held && now - vr->frame <= 3000) { /* after a cut: the old program, at once */
                mix_post(V, nv, &vr->last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NV, &vr->last, NULL, NULL, NULL, true, now);
                prev_splash = false;
            }
        }
        if (nv && !prev_splash && (!vr->got || now - vr->frame > 3000) && now - prev_since > 3000) {
            for (int i = 0; i < nv; i++)
                request_splash(V[i]);
            prev_splash = true;
        }

        /* Tally: the senders' tally lights. */
        for (int s = 0; s < 2; s++) {
            int t = s == ip && !blank ? MIX_PROGRAM : s == iv ? MIX_PREVIEW : 0;
            if (rx[s].recv && rx[s].tally != t) {
                NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM, .on_preview = t == MIX_PREVIEW };
                ndi->recv_set_tally(rx[s].recv, &tl);
                rx[s].tally = t;
            }
        }

        /* Connect what is missing (sources are looked for every 250 ms), and keep the lists fresh. */
        bool missing = (rx[ip].k && !rx[ip].recv) || (iv >= 0 && rx[iv].k && !rx[iv].recv);
        if ((missing && now - last_list >= 250) || now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            last_list = now;
            if (now - last_sources >= 2000) {
                if (publish_sources)
                    sources_publish(srcs, count);
                mix_visible(srcs, count);
                last_sources = now;
            }
            if (!missing)
                last_found = now;
            for (int s = 0; s < 2; s++) {
                struct mix_rx *r = &rx[s];
                if (!r->k || r->recv)
                    continue;
                const NDIlib_source_t *pick = mix_find(srcs, count, r->k);
                if (!pick)
                    continue;
                last_found = now;
                char name[128];
                snprintf(name, sizeof name, "PiNDI %s mixer %s", serial, s ? "B" : "A");
                NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *pick,
                                               .color_format = uniform ? mix_color(r->k)
                                                                       : NDIlib_recv_color_format_BGRX_BGRA,
                                               .bandwidth = NDIlib_recv_bandwidth_highest,
                                               .allow_video_fields = false, .p_ndi_recv_name = name };
                snprintf(r->src, sizeof r->src, "%s", pick->p_ndi_name);
                snprintf(r->url, sizeof r->url, "%s", pick->p_url_address ? pick->p_url_address : "");
                r->recv = ndi->recv_create_v3(&rc);
                if (!r->recv) {
                    LOG("mixer: cannot create receiver for %s", r->src);
                    continue;
                }
                LOG("mixer: source %d (%s): connecting to %s (%s)", r->k, mix_label(r->k), r->src, r->url);
                r->start = now;
                r->alive = now + 5000; /* grace period for the first connection */
                r->got = false;
                r->tally = -1;
                mix_source_state(true, r->k, MS_CONNECTING, NULL);
            }
            const NDIlib_source_t *opick = orx_need && !shared && !orx.recv ? mix_find_stream(srcs, count, mix.ovl, mix.ovl_ip)
                                                                 : NULL;
            if (opick) {
                char name[128];
                snprintf(name, sizeof name, "PiNDI %s mixer overlay", serial);
                NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *opick,
                                               .color_format = NDIlib_recv_color_format_BGRX_BGRA,
                                               .bandwidth = NDIlib_recv_bandwidth_highest,
                                               .allow_video_fields = false, .p_ndi_recv_name = name };
                snprintf(orx.src, sizeof orx.src, "%s", opick->p_ndi_name);
                orx.recv = ndi->recv_create_v3(&rc);
                if (orx.recv) {
                    LOG("mixer: NDI output PROGRAM: overlay: connecting to %s", orx.src);
                    orx.alive = now + 5000;
                    orx.got = false;
                    orx.tally = -1;
                }
            }
            if (missing && now - last_found > 30000 && now - find_created > 30000) {
                LOG("mixer: sources not found for 30 s, restarting discovery"); /* the network may have changed */
                ndi->find_destroy(find);
                find = NULL;
                last_found = now;
                continue;
            }
        }

        /* The program: video to the program outputs (and to the preview outputs when they show the same source),
         * sound to the program outputs. Up to 8 frames a pass, so a burst never queues. */
        NDIlib_video_frame_v2_t v;
        NDIlib_audio_frame_v3_t a;
        for (int s = 0; s < 2; s++) {
            struct mix_rx *r = &rx[s];
            if (!r->recv)
                continue;
            bool prog = s == ip;
            for (int n = 0; n < 8; n++) {
                int wait = n || !prog ? 0 : 10;
                NDIlib_frame_type_e t = ndi->recv_capture_v3(r->recv, &v, prog ? &a : NULL, NULL, (uint32_t)wait);
                uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
                now = now_ms();
                if (t == NDIlib_frame_type_video && uniform && mix_fields(&v, r->k)) {
                    ndi->recv_free_video_v2(r->recv, &v);
                    mix_rx_close(r);
                    break;
                }
                if (t == NDIlib_frame_type_video) {
                    if (!r->got)
                        LOG("mixer: source %d (%s): first frame after %llu ms (%dx%d)", r->k, mix_label(r->k),
                            (unsigned long long)(now - r->start), v.xres, v.yres);
                    snprintf(r->vid, sizeof r->vid, "%dx%d %.2f fps", v.xres, v.yres,
                             v.frame_rate_D ? (double)v.frame_rate_N / v.frame_rate_D : 0.0);
                    if (prog && !blank && !fading && !frozen &&
                        (!mix.program_fps || now - prog_post >= (uint64_t)(1000 / mix.program_fps - 3))) {
                        mix_post(P, np, &v, ubuf, uniform, recv_us); /* 30 a second of 60p: every other one */
                        mix_ndi_video(NP, &v, NULL, noy, noa, false, now);
                        prog_post = now;
                    }
                    int pfps = mix_preview_fps();
                    if (r == vr && (!pfps || now - prev_post >= (uint64_t)(1000 / pfps - 3))) {
                        mix_post(V, nv, &v, ubuf, uniform, recv_us); /* 30 a second of 60p: every other one */
                        mix_ndi_video(NV, &v, NULL, NULL, NULL, false, now);
                        prev_post = now;
                    }
                    if (r->held) /* kept: the newest only */
                        ndi->recv_free_video_v2(r->recv, &r->last);
                    r->last = v;
                    r->held = true;
                    if (!r->got || now - r->frame > 3000)
                        mix_source_state(true, r->k, MS_LIVE, r->vid);
                    r->got = true;
                    r->frame = r->alive = now;
                    if (prog && !blank && !frozen && !fading)
                        prog_shown = true;
                    if (prog)
                        prog_splash = false;
                    if (r == vr)
                        prev_splash = false;
                } else if (t == NDIlib_frame_type_audio) {
                    for (int i = 0; i < np && !blank; i++)
                        if (strcasecmp(P[i]->audio_s, "off"))
                            audio_play(P[i], &a);
                    if (!blank)
                        ndi_out_audio(NP, &a);
                    ndi->recv_free_audio_v3(r->recv, &a);
                } else if (t == NDIlib_frame_type_error) {
                    r->alive = 0;
                    break;
                } else if (t == NDIlib_frame_type_none) {
                    break;
                }
            }
        }
        if (!rx[ip].recv)
            usleep(10000); /* nothing to wait on */

        /* The crossfade: the old program's newest picture mixed into the new one's, at most every 16 ms. Ends
         * after fade_ms, or as a cut when the old one goes away. */
        if (fading) {
            uint64_t el = now - fade_t0;
            bool gone = fade_from < 0 || rx[fade_from].k != fade_k || !rx[fade_from].held || !rx[ip].held;
            if (gone || el >= (uint64_t)mix.fade_ms) {
                fading = false;
                if (!blank && rx[ip].held) {
                    mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                    mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
                }
            } else if (now - fade_post >= (uint64_t)(mix.program_fps ? 1000 / mix.program_fps - 3 : 16)) {
                const uint8_t *a = mix_uyvy(&rx[fade_from].last, fa), *b = mix_uyvy(&rx[ip].last, fb);
                if (a && b) {
                    mix_blend(a, b, fo, FSZ, (int)(el * 256 / (uint64_t)mix.fade_ms));
                    NDIlib_video_frame_v2_t f = rx[ip].last;
                    f.xres = 1920;
                    f.yres = 1080;
                    f.FourCC = NDIlib_FourCC_video_type_UYVY;
                    f.line_stride_in_bytes = 3840;
                    f.picture_aspect_ratio = 16.0f / 9.0f;
                    f.frame_format_type = NDIlib_frame_format_type_progressive;
                    f.p_data = fo;
                    f.p_metadata = NULL;
                    for (int i = 0; i < np; i++)
                        post_frame(P[i], &f, clock_us(CLOCK_MONOTONIC));
                    mix_ndi_video(NP, NULL, fo, noy, noa, false, now);
                    fade_post = now;
                } else {
                    fading = false; /* a picture that can't be mixed: a cut */
                }
            }
        }

        /* The overlay for PROGRAM's NDI output: its newest picture; PROGRAM again when it changes, or when the
         * overlay goes on or off. */
        if (orx.recv && (!orx_need || shared)) {
            LOG("mixer: NDI output PROGRAM: %s, disconnecting the overlay %s",
                shared ? "the overlay from the program display" : "no one receives it", orx.src);
            ndi->recv_destroy(orx.recv);
            orx.recv = NULL;
            ohas = ndi_ovl = false;
        }
        bool fresh = false;
        if (shared && orx_need) { /* the display's newest picture, when it has a new one (never waited for) */
            unsigned seq = __atomic_load_n(&mix.ovl_seq, __ATOMIC_ACQUIRE);
            if (seq != o_seq && !pthread_mutex_trylock(&mix.ovl_lock)) {
                o_seq = mix.ovl_seq;
                if (mix.ovl_has) {
                    memcpy(oy, mix.ovl_y, NDI_OUT_SZ);
                    memcpy(oa, mix.ovl_a, (size_t)1920 * 1080);
                }
                ohas = fresh = mix.ovl_has;
                pthread_mutex_unlock(&mix.ovl_lock);
            }
        } else if (shared) {
            ohas = ndi_ovl = false;
        }
        if (orx.recv) {
            for (int n = 0; n < 4; n++) {
                NDIlib_frame_type_e t = ndi->recv_capture_v3(orx.recv, &v, NULL, NULL, 0);
                if (t == NDIlib_frame_type_video) {
                    if (!orx.got)
                        LOG("mixer: NDI output PROGRAM: overlay %s, first picture (%dx%d)", orx.src, v.xres, v.yres);
                    orx.got = true;
                    orx.frame = now;
                    /* Converted only while shown and received, at most 30 times a second. */
                    if (ovl_on && np_live && (!ohas || now - o_conv >= (uint64_t)mix_ovl_ms())) {
                        if (mv_ovl_take(&v, oy, oa, 1920, 1080)) {
                            ohas = fresh = true;
                            o_conv = now;
                        } else if (!o_noalpha_logged) {
                            LOG("mixer: NDI output PROGRAM: the overlay %s has no alpha channel: not shown", orx.src);
                            o_noalpha_logged = true;
                        }
                    }
                    ndi->recv_free_video_v2(orx.recv, &v);
                } else if (t == NDIlib_frame_type_error) {
                    orx.alive = 0;
                    break;
                } else if (t == NDIlib_frame_type_none) {
                    break;
                }
            }
            int t = ovl_on ? MIX_PROGRAM : 0;
            if (orx.tally != t) {
                NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM };
                ndi->recv_set_tally(orx.recv, &tl);
                orx.tally = t;
            }
            if (ndi->recv_get_no_connections(orx.recv) > 0)
                orx.alive = now;
            if (now > orx.alive && now - orx.alive > 3000) {
                LOG("mixer: NDI output PROGRAM: overlay %s lost", orx.src);
                ndi->recv_destroy(orx.recv);
                orx.recv = NULL;
                ohas = false;
            }
        }
        if (orx.recv || (shared && orx_need)) {
            if (!ovl_on)
                ohas = false; /* stale once it goes on again: wait for a new picture */
            bool shown = ovl_on && ohas;
            if ((fresh || shown != ndi_ovl) && !blank && !fading && frozen && fz_ok)
                mix_ndi_video(NP, NULL, fz, shown ? oy : NULL, shown ? oa : NULL, shown != ndi_ovl, now);
            else if ((fresh || shown != ndi_ovl) && !blank && !fading && !frozen && rx[ip].held &&
                     now - rx[ip].frame <= 3000)
                mix_ndi_video(NP, &rx[ip].last, NULL, shown ? oy : NULL, shown ? oa : NULL, shown != ndi_ovl, now);
            ndi_ovl = shown;
        }

        /* Lost sources: no connection for 3 s. The receiver is made again once discovery lists it. */
        for (int s = 0; s < 2; s++) {
            struct mix_rx *r = &rx[s];
            if (!r->recv)
                continue;
            int conns = ndi->recv_get_no_connections(r->recv);
            if (conns > 0 && now > r->alive)
                r->alive = now;
            if (r->got && now - r->frame > 3000)
                mix_source_state(true, r->k, MS_NOVIDEO, NULL);
            if (now > r->alive && now - r->alive > 3000) {
                LOG("mixer: source %d (%s): lost %s", r->k, mix_label(r->k), r->src);
                mix_rx_close(r);
                mix_source_state(true, r->k, MS_NOTFOUND, NULL);
            }
        }
        if (np) {
            for (int i = 0; i < np; i++)
                if (!blank && strcasecmp(P[i]->audio_s, "off") && rx[ip].got &&
                    P[i]->au.last_frame + 3000 < now && now - prog_since > 3000 && P[i]->au.pcm) {
                    audio_close(P[i]);
                    audio_info(P[i], "no audio in this stream");
                }
            mix_status(P, np, &rx[ip], now);
        }
        if (nv)
            mix_status(V, nv, vr, now);

        /* Behind: the program's receiver dropping frames (the CPU can't keep up), or memory short. The preview,
         * the multiview's small views and the overlay for NDI PROGRAM then come fewer a second, until 30 s
         * without either. */
        if (now - behind_check >= 2000) {
            behind_check = now;
            long long tot = 0, drop = 0;
            if (rx[ip].recv) {
                NDIlib_recv_performance_t total, dropped;
                ndi->recv_get_performance(rx[ip].recv, &total, &dropped);
                tot = total.video_frames;
                drop = dropped.video_frames;
            }
            bool same = rx[ip].recv && rx[ip].recv == behind_recv; /* its counters, since the last check */
            long long dt = same ? tot - behind_tot : 0, dd = same ? drop - behind_drop : 0;
            behind_recv = rx[ip].recv;
            behind_tot = tot;
            behind_drop = drop;
            long avail = mem_available_mb();
            bool now_behind = (dd > 2 && dd * 20 > dt) || (avail >= 0 && avail < 100);
            if (now_behind)
                behind_at = now;
            bool behind = mix_is_behind() ? now - behind_at < 30000 : now_behind;
            if (behind != mix_is_behind()) {
                __atomic_store_n(&mix.behind, behind, __ATOMIC_RELAXED);
                mix.ndi[1].max_fps = mix_preview_fps();
                if (behind)
                    LOG("mixer: the Pi is behind (%lld of %lld program frames dropped, %ld MB available): the "
                        "preview and the multiview slowed down", dd, dt, avail);
                else
                    LOG("mixer: caught up: the preview and the multiview at full rate again");
                mix_publish();
            }
        }

        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            for (int s = 0; s < 2; s++) {
                if (!rx[s].recv)
                    continue;
                NDIlib_recv_performance_t total, dropped;
                ndi->recv_get_performance(rx[s].recv, &total, &dropped);
                LOG("mixer: %s %s: video frames %lld received, %lld dropped", s == ip ? "program" : "preview",
                    rx[s].src, (long long)total.video_frames, (long long)dropped.video_frames);
            }
            last_stats = now;
        }
    }
    for (int s = 0; s < 2; s++)
        mix_rx_close(&rx[s]);
    if (orx.recv)
        ndi->recv_destroy(orx.recv);
    free(fz);
    free(fzc);
    free(oy);
    free(oa);
    for (int i = 0; i < np; i++)
        audio_close(P[i]);
    if (find)
        ndi->find_destroy(find);
    free(ubuf);
    free(fa);
    free(fb);
    free(fo);
    free(black.p_data);
    return NULL;
}

/* ---- multiview
 *
 * A 1920x1080 UYVY picture, made here and handed to the multiview outputs like a received frame (their plane
 * scales it to the display): PREVIEW (left) and PROGRAM (right) large on top, the MIX_SRC sources in two rows of
 * five below. Every source's low-bandwidth stream (typically 640x360) is scaled into its tile, and into a large
 * view when it is on preview or program. Borders: red program, green preview. Labels have their own FreeType
 * library and face: the main thread's are not shared. */

#define MV_W 1920
#define MV_H 1080
#define MV_FPS 30
#define MV_VIEWS (2 + MIX_SRC)          /* 0: preview, 1: program, 2..: source 1.. */
enum { MV_Y_BLACK = 16, MV_Y_EMPTY = 28 }; /* video range */

struct mv_text {
    char s[160];
    int px, w, h, base;
    uint8_t *a; /* w x h coverage */
};

struct mv_view {
    int x, y, w, h;
    uint8_t *px;     /* its picture, UYVY w x h (the canvas gets it with the labels and border over it) */
    int k;           /* the source shown (large views: the preview or program; tiles: their own) */
    bool has;        /* px holds a picture of source k */
    bool dirty;      /* px changed since it was put on the canvas */
    char sig[256];   /* what is drawn over it: redrawn when it changes */
    struct mv_text label, note;
};

static void uyvy_fill(uint8_t *d, int stride, int x, int y, int w, int h, int Y, int U, int V)
{
    x &= ~1;
    for (int r = 0; r < h; r++) {
        uint8_t *p = d + (size_t)(y + r) * stride + (size_t)x * 2;
        for (int c = 0; c < w; c += 2, p += 4) {
            p[0] = (uint8_t)U;
            p[1] = (uint8_t)Y;
            p[2] = (uint8_t)V;
            p[3] = (uint8_t)Y;
        }
    }
}

/* Darker, for a label bar over the picture: 3/8 of the brightness and colour. */
static void uyvy_shade(uint8_t *d, int stride, int x, int y, int w, int h)
{
    x &= ~1;
    for (int r = 0; r < h; r++) {
        uint8_t *p = d + (size_t)(y + r) * stride + (size_t)x * 2;
        for (int c = 0; c < w * 2; c += 2) {
            p[c] = (uint8_t)(128 + ((int)p[c] - 128) * 3 / 8);
            p[c + 1] = (uint8_t)(16 + ((int)p[c + 1] - 16) * 3 / 8);
        }
    }
}

/* Nearest-neighbour scaling of a UYVY picture (s: sw x sh, ss bytes a row) to dw x dh at d (ds bytes a row).
 * Luma per pixel, chroma per pair from the left pixel's macropixel. dw is even. */
static void uyvy_scale(const uint8_t *s, int sw, int sh, int ss, uint8_t *d, int dw, int dh, int ds)
{
    int xm[MV_W];
    for (int x = 0; x < dw; x++)
        xm[x] = (int)((int64_t)x * sw / dw);
    for (int y = 0; y < dh; y++) {
        const uint8_t *sr = s + (size_t)((int64_t)y * sh / dh) * ss;
        uint8_t *dr = d + (size_t)y * ds;
        for (int x = 0; x < dw; x += 2, dr += 4) {
            int s0 = xm[x], s1 = xm[x + 1];
            const uint8_t *m = sr + (size_t)(s0 & ~1) * 2;
            dr[0] = m[0];
            dr[1] = sr[s0 * 2 + 1];
            dr[2] = m[2];
            dr[3] = sr[s1 * 2 + 1];
        }
    }
}

/* The same from 32-bit RGB (a source with alpha arrives as BGRA; alpha is ignored), to BT.709 video range. */
static void rgb_scale(const uint8_t *s, int sw, int sh, int ss, bool bgr, uint8_t *d, int dw, int dh, int ds)
{
    int xm[MV_W];
    for (int x = 0; x < dw; x++)
        xm[x] = (int)((int64_t)x * sw / dw);
    int ri = bgr ? 2 : 0, bi = bgr ? 0 : 2;
    for (int y = 0; y < dh; y++) {
        const uint8_t *sr = s + (size_t)((int64_t)y * sh / dh) * ss;
        uint8_t *dr = d + (size_t)y * ds;
        for (int x = 0; x < dw; x += 2, dr += 4) {
            const uint8_t *p0 = sr + (size_t)xm[x] * 4, *p1 = sr + (size_t)xm[x + 1] * 4;
            int r = p0[ri], g = p0[1], b = p0[bi];
            dr[1] = (uint8_t)(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
            dr[0] = (uint8_t)((-26 * r - 87 * g + 112 * b + 128 * 256 + 128) >> 8);
            dr[2] = (uint8_t)((112 * r - 102 * g - 10 * b + 128 * 256 + 128) >> 8);
            dr[3] = (uint8_t)(((47 * p1[ri] + 157 * p1[1] + 16 * p1[bi] + 128) >> 8) + 16);
        }
    }
}

/* Received frame -> view's picture, kept in its aspect ratio (black bars). False: a pixel format not shown. */
static bool mv_take(struct mv_view *vw, const NDIlib_video_frame_v2_t *v)
{
    uint32_t cc = (uint32_t)v->FourCC;
    bool uyvy = cc == NDIlib_FourCC_video_type_UYVY || cc == NDIlib_FourCC_video_type_UYVA;
    bool bgr = cc == NDIlib_FourCC_video_type_BGRA || cc == NDIlib_FourCC_video_type_BGRX;
    bool rgb = cc == NDIlib_FourCC_video_type_RGBA || cc == NDIlib_FourCC_video_type_RGBX;
    if ((!uyvy && !bgr && !rgb) || v->xres < 2 || v->yres < 2 || !vw->px)
        return false;
    double ar = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres;
    int dw = vw->w, dh = (int)lround(vw->w / ar);
    if (dh > vw->h) {
        dh = vw->h;
        dw = (int)lround(vw->h * ar);
    }
    dw &= ~1;
    if (dw < 2 || dh < 1)
        return false;
    int dx = ((vw->w - dw) / 2) & ~1, dy = (vw->h - dh) / 2;
    if (dw != vw->w || dh != vw->h)
        uyvy_fill(vw->px, vw->w * 2, 0, 0, vw->w, vw->h, MV_Y_BLACK, 128, 128);
    uint8_t *d = vw->px + (size_t)dy * vw->w * 2 + (size_t)dx * 2;
    if (uyvy)
        uyvy_scale(v->p_data, v->xres, v->yres, v->line_stride_in_bytes, d, dw, dh, vw->w * 2);
    else
        rgb_scale(v->p_data, v->xres, v->yres, v->line_stride_in_bytes, bgr, d, dw, dh, vw->w * 2);
    vw->has = vw->dirty = true;
    return true;
}

/* For mix_post: v as a 1920x1080 UYVY frame in buf (*out), or false: it already is one (or can't be shown). */
static bool mix_uniform(const NDIlib_video_frame_v2_t *v, uint8_t *buf, NDIlib_video_frame_v2_t *out)
{
    uint32_t cc = (uint32_t)v->FourCC;
    if ((cc == NDIlib_FourCC_video_type_UYVY || cc == NDIlib_FourCC_video_type_UYVA) && v->xres == 1920 &&
        v->yres == 1080)
        return false;
    struct mv_view vw = { .w = 1920, .h = 1080, .px = buf };
    if (!mv_take(&vw, v))
        return false;
    *out = *v;
    out->xres = 1920;
    out->yres = 1080;
    out->FourCC = NDIlib_FourCC_video_type_UYVY;
    out->picture_aspect_ratio = 16.0f / 9.0f;
    out->frame_format_type = NDIlib_frame_format_type_progressive;
    out->p_data = buf;
    out->line_stride_in_bytes = 1920 * 2;
    out->p_metadata = NULL;
    return true;
}

/* Coverage mask of text s at px pixels, at most maxw wide (cut off); kept while s and px stay the same. */
static void mv_text_make(FT_Face f, struct mv_text *t, const char *s, int px, int maxw)
{
    if (t->a && t->px == px && !strcmp(t->s, s))
        return;
    free(t->a);
    memset(t, 0, sizeof *t);
    snprintf(t->s, sizeof t->s, "%s", s);
    t->px = px;
    if (!f || !*s)
        return;
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)px);
    t->base = (int)(f->size->metrics.ascender >> 6);
    t->h = t->base - (int)(f->size->metrics.descender >> 6);
    int w = 0;
    for (const char *p = s; *p;)
        if (!FT_Load_Char(f, utf8_next(&p), FT_LOAD_DEFAULT))
            w += (int)(f->glyph->advance.x >> 6);
    t->w = (w < maxw ? w : maxw) & ~1;
    if (t->w <= 0 || t->h <= 0 || !(t->a = calloc((size_t)t->w * t->h, 1)))
        return;
    int x = 0;
    for (const char *p = s; *p && x < t->w;) {
        if (FT_Load_Char(f, utf8_next(&p), FT_LOAD_RENDER))
            continue;
        FT_GlyphSlot g = f->glyph;
        for (int r = 0; r < (int)g->bitmap.rows; r++) {
            int y = t->base - g->bitmap_top + r;
            if (y < 0 || y >= t->h)
                continue;
            for (int c = 0; c < (int)g->bitmap.width; c++) {
                int xx = x + g->bitmap_left + c;
                uint8_t a = g->bitmap.buffer[r * g->bitmap.pitch + c];
                if (xx >= 0 && xx < t->w && a > t->a[(size_t)y * t->w + xx])
                    t->a[(size_t)y * t->w + xx] = a;
            }
        }
        x += (int)(g->advance.x >> 6);
    }
}

/* Text onto the canvas at (x, y) (top left), in brightness Y, without colour. */
static void mv_text_draw(uint8_t *cv, const struct mv_text *t, int x, int y, int Y)
{
    if (!t->a)
        return;
    x &= ~1;
    for (int r = 0; r < t->h; r++) {
        if (y + r < 0 || y + r >= MV_H)
            continue;
        uint8_t *row = cv + (size_t)(y + r) * MV_W * 2;
        const uint8_t *m = t->a + (size_t)r * t->w;
        for (int c = 0; c + 1 < t->w && x + c + 1 < MV_W; c += 2) {
            int a0 = m[c], a1 = m[c + 1], am = (a0 + a1) / 2;
            if (!a0 && !a1)
                continue;
            uint8_t *p = row + (size_t)(x + c) * 2;
            p[1] = (uint8_t)(p[1] + (Y - p[1]) * a0 / 255);
            p[3] = (uint8_t)(p[3] + (Y - p[3]) * a1 / 255);
            p[0] = (uint8_t)(p[0] + (128 - p[0]) * am / 255);
            p[2] = (uint8_t)(p[2] + (128 - p[2]) * am / 255);
        }
    }
}

/* Video range YUV of the tally colours (BT.709). */
static const uint8_t mv_red[3] = { 63, 102, 240 }, mv_green[3] = { 173, 42, 26 }, mv_grey[3] = { 60, 128, 128 };

/* The overlay for the large views: a picture with alpha, gw x gh (a large view's size), as UYVY (gy) and an
 * alpha per pixel (ga). From a 32-bit RGB frame, scaled in its aspect ratio (the rest clear); false: the frame
 * has no alpha (a UYVY frame), nothing to put over the views. */
static bool mv_ovl_take(const NDIlib_video_frame_v2_t *v, uint8_t *gy, uint8_t *ga, int gw, int gh)
{
    uint32_t cc = (uint32_t)v->FourCC;
    bool bgr = cc == NDIlib_FourCC_video_type_BGRA, rgb = cc == NDIlib_FourCC_video_type_RGBA;
    if ((!bgr && !rgb) || v->xres < 2 || v->yres < 2)
        return false;
    double ar = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres;
    int dw = gw, dh = (int)lround(gw / ar);
    if (dh > gh) {
        dh = gh;
        dw = (int)lround(gh * ar);
    }
    dw &= ~1;
    if (dw < 2 || dh < 1)
        return false;
    int dx = ((gw - dw) / 2) & ~1, dy = (gh - dh) / 2;
    if (dw != gw || dh != gh)
        memset(ga, 0, (size_t)gw * gh);
    rgb_scale(v->p_data, v->xres, v->yres, v->line_stride_in_bytes, bgr, gy + (size_t)dy * gw * 2 + (size_t)dx * 2,
              dw, dh, gw * 2);
    int xm[MV_W];
    for (int x = 0; x < dw; x++)
        xm[x] = (int)((int64_t)x * v->xres / dw);
    for (int y = 0; y < dh; y++) {
        const uint8_t *sr = (const uint8_t *)v->p_data + (size_t)((int64_t)y * v->yres / dh) * v->line_stride_in_bytes;
        uint8_t *ar_ = ga + (size_t)(dy + y) * gw + dx;
        for (int x = 0; x < dw; x++)
            ar_[x] = sr[(size_t)xm[x] * 4 + 3];
    }
    return true;
}

/* The pixels [*x0, *x1) of alpha row a (n pixels, n even) hold all its non-zero ones, at even bounds; 0, 0 if
 * none. Overlays are mostly clear (a lower third: most rows, and most of each row): 8 bytes at a time. */
static void alpha_span(const uint8_t *a, int n, int *x0, int *x1)
{
    int i = 0, j = n;
    uint64_t w;
    for (; i + 8 <= n; i += 8) {
        memcpy(&w, a + i, 8);
        if (w)
            break;
    }
    while (i < n && !a[i])
        i++;
    if (i >= n) {
        *x0 = *x1 = 0;
        return;
    }
    for (; j - 8 >= i; j -= 8) {
        memcpy(&w, a + j - 8, 8);
        if (w)
            break;
    }
    while (j > i && !a[j - 1])
        j--;
    *x0 = i & ~1;
    *x1 = (j + 1) & ~1;
}

/* v / 255, rounded down, for v up to 255 * 255 + 127 (exact there), without dividing. */
#define DIV255(v) (((v) + 1 + ((v) >> 8)) >> 8)

/* The overlay (gw x gh = the view's size) over a view on the canvas, by their alpha (straight, as NDI sends it). */
static void mv_ovl_blend(uint8_t *cv, const struct mv_view *vw, const uint8_t *gy, const uint8_t *ga)
{
    for (int y = 0; y < vw->h; y++) {
        const uint8_t *a = ga + (size_t)y * vw->w;
        int x0, x1;
        alpha_span(a, vw->w, &x0, &x1);
        uint8_t *d = cv + (size_t)(vw->y + y) * MV_W * 2 + (size_t)(vw->x + x0) * 2;
        const uint8_t *g = gy + (size_t)y * vw->w * 2 + (size_t)x0 * 2;
        for (int x = x0; x < x1; x += 2, d += 4, g += 4) {
            unsigned a0 = a[x], a1 = a[x + 1], ac = (a0 + a1 + 1) / 2;
            if (!a0 && !a1)
                continue;
            d[0] = (uint8_t)DIV255(d[0] * (255 - ac) + g[0] * ac + 127);
            d[1] = (uint8_t)DIV255(d[1] * (255 - a0) + g[1] * a0 + 127);
            d[2] = (uint8_t)DIV255(d[2] * (255 - ac) + g[2] * ac + 127);
            d[3] = (uint8_t)DIV255(d[3] * (255 - a1) + g[3] * a1 + 127);
        }
    }
}

/* The next picture of NDI output o: frame v (any format), or uyvy (1920x1080 UYVY), or black (neither); with the
 * overlay (oy, oa: 1920x1080, from mv_ovl_take) over it, if given. force: a change (a cut, BLANK): handed over even
 * while no one receives it. */
static void mix_ndi_video(struct ndi_out *o, const NDIlib_video_frame_v2_t *v, const uint8_t *uyvy, const uint8_t *oy,
                          const uint8_t *oa, bool force, uint64_t now)
{
    if (!o->started || (!force && !ndi_out_wants(o, now)))
        return;
    uint8_t *b = ndi_out_buf(o);
    int n = 30, d = 1;
    if (uyvy) {
        memcpy(b, uyvy, NDI_OUT_SZ);
        if (v) {
            n = v->frame_rate_N;
            d = v->frame_rate_D;
        }
    } else if (v) {
        const uint8_t *u = mix_uyvy(v, b);
        if (!u)
            return;
        if (u != b)
            memcpy(b, u, NDI_OUT_SZ);
        n = v->frame_rate_N;
        d = v->frame_rate_D;
    } else {
        uyvy_fill(b, 3840, 0, 0, 1920, 1080, 16, 128, 128);
    }
    if (oy && oa) {
        struct mv_view full = { .x = 0, .y = 0, .w = 1920, .h = 1080 };
        mv_ovl_blend(b, &full, oy, oa);
    }
    ndi_out_commit(o, n, d, now);
}

/* View vw onto the canvas: its picture (with the overlay over it, if gy), label bar, a note when it has no
 * picture, its border. */
static void mv_compose(uint8_t *cv, struct mv_view *vw, FT_Face f, bool big, const char *label, const char *note,
                       const uint8_t *border, const uint8_t *gy, const uint8_t *ga, bool black)
{
    if (black) /* the program, blanked */
        uyvy_fill(cv, MV_W * 2, vw->x, vw->y, vw->w, vw->h, MV_Y_BLACK, 128, 128);
    else
        for (int r = 0; r < vw->h; r++)
            memcpy(cv + (size_t)(vw->y + r) * MV_W * 2 + (size_t)vw->x * 2, vw->px + (size_t)r * vw->w * 2,
                   (size_t)vw->w * 2);
    if (gy && ga)
        mv_ovl_blend(cv, vw, gy, ga);
    int bar = big ? 44 : 32, pad = big ? 14 : 10, bw = big ? 6 : 4;
    uyvy_shade(cv, MV_W * 2, vw->x, vw->y + vw->h - bar, vw->w, bar);
    mv_text_make(f, &vw->label, label, big ? 26 : 20, vw->w - 2 * pad - 2 * bw);
    mv_text_draw(cv, &vw->label, vw->x + bw + pad, vw->y + vw->h - bar + (bar - vw->label.h) / 2, 235);
    if (*note) {
        mv_text_make(f, &vw->note, note, big ? 32 : 22, vw->w - 2 * pad);
        mv_text_draw(cv, &vw->note, vw->x + (vw->w - vw->note.w) / 2, vw->y + (vw->h - bar - vw->note.h) / 2, 150);
    }
    uyvy_fill(cv, MV_W * 2, vw->x, vw->y, vw->w, bw, border[0], border[1], border[2]);
    uyvy_fill(cv, MV_W * 2, vw->x, vw->y + vw->h - bw, vw->w, bw, border[0], border[1], border[2]);
    uyvy_fill(cv, MV_W * 2, vw->x, vw->y, bw, vw->h, border[0], border[1], border[2]);
    uyvy_fill(cv, MV_W * 2, vw->x + vw->w - bw, vw->y, bw, vw->h, border[0], border[1], border[2]);
}

/* A low-bandwidth receiver per source. */
struct mv_rx {
    NDIlib_recv_instance_t recv;
    char src[256];
    NDIlib_video_frame_v2_t last; /* the newest picture, held until the next (when held) */
    bool held, new_tile, new_big; /* new_*: not yet in its small view / a large view */
    bool got;
    uint64_t start, alive, frame;
    int tally; /* -1: not told yet */
    int lvl;   /* MS_* as published */
};

/* The multiview's receiver r closed, with the picture it holds. */
static void mv_rx_close(struct mv_rx *r)
{
    if (r->held)
        ndi->recv_free_video_v2(r->recv, &r->last);
    r->held = false;
    ndi->recv_destroy(r->recv);
    r->recv = NULL;
}

static void *mix_mv_thread(void *arg)
{
    (void)arg;
    struct output *M[MAX_OUT];
    int nm = 0;
    for (int i = 0; i < nout; i++)
        if (!outs[i].disabled && outs[i].mix_role == MIX_MULTIVIEW)
            M[nm++] = &outs[i];
    struct ndi_out *NM = &mix.ndi[2]; /* the NDI output MULTIVIEW, if on */
    if (!nm && !NM->started)
        return NULL;
    uint8_t *cv = malloc((size_t)MV_W * MV_H * 2);
    struct mv_view vw[MV_VIEWS];
    memset(vw, 0, sizeof vw);
    for (int i = 0; i < MV_VIEWS; i++) {
        vw[i].w = i < 2 ? MV_W / 2 : MV_W / 5;
        vw[i].h = i < 2 ? MV_H / 2 : MV_H / 4;
        vw[i].x = i < 2 ? i * MV_W / 2 : ((i - 2) % 5) * MV_W / 5;
        vw[i].y = i < 2 ? 0 : MV_H / 2 + ((i - 2) / 5) * MV_H / 4;
        vw[i].k = i < 2 ? 0 : i - 1;
        vw[i].px = malloc((size_t)vw[i].w * vw[i].h * 2);
        if (vw[i].px)
            uyvy_fill(vw[i].px, vw[i].w * 2, 0, 0, vw[i].w, vw[i].h, MV_Y_EMPTY, 128, 128);
        vw[i].dirty = true;
    }
    bool ok = cv != NULL;
    for (int i = 0; i < MV_VIEWS; i++)
        ok &= vw[i].px != NULL;
    FT_Library lib = NULL;
    FT_Face face_mv = NULL;
    if (ok && (FT_Init_FreeType(&lib) ||
               FT_New_Face(lib, cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), 0, &face_mv))) {
        LOG("mixer: multiview: font not available, no labels");
        face_mv = NULL;
    }
    if (cv)
        uyvy_fill(cv, MV_W * 2, 0, 0, MV_W, MV_H, MV_Y_BLACK, 128, 128);
    bool publish_sources = mix_sources_owner(MIX_MULTIVIEW);
    for (int i = 0; i < nm; i++) {
        snprintf(M[i]->target, sizeof M[i]->target, "Multiview");
        audio_info(M[i], "off (multiview)");
    }

    struct mv_rx rx[MIX_SRC];
    memset(rx, 0, sizeof rx);
    for (int k = 0; k < MIX_SRC; k++)
        rx[k].tally = -1;
    /* The overlay, low bandwidth too, for the large views: shown over them while the overlay is on air. */
    struct mv_rx grx = { .tally = -1 };
    int gw = MV_W / 2, gh = MV_H / 2;
    uint8_t *gy = *mix.ovl ? malloc((size_t)gw * gh * 2) : NULL, *ga = *mix.ovl ? malloc((size_t)gw * gh) : NULL;
    bool ghas = false, ovl_shown = false, g_noalpha_logged = false;
    NDIlib_find_instance_t find = NULL;
    uint64_t find_created = 0, last_list = 0, last_sources = 0, next_tick = 0, next_tiles = 0, last_post = 0,
             last_found = 0;
    bool was_usable = false;

    while (running && ok) {
        uint64_t now = now_ms();
        mix_poll();
        pthread_mutex_lock(&mix.lock);
        int prog = mix.program, prev = mix.preview;
        bool blank = mix.blank, ovl = mix.overlay && !mix.blank, frozen = mix.freeze;
        pthread_mutex_unlock(&mix.lock);

        bool usable = NM->started; /* the NDI output: always drawn */
        for (int i = 0; i < nm; i++) {
            pthread_mutex_lock(&M[i]->lock);
            bool u = M[i]->usable;
            pthread_mutex_unlock(&M[i]->lock);
            usable |= u;
            status_set(M[i], u ? "playing" : "no monitor", u ? "Multiview" : "", "", u ? "1920x1080, 30 fps" : "");
        }
        if (!usable) { /* no monitor: receive nothing (the sources' list is still kept for the web UI) */
            for (int k = 0; k < MIX_SRC; k++)
                if (rx[k].recv) {
                    mv_rx_close(&rx[k]);
                    rx[k].lvl = MS_NOTFOUND;
                    mix_source_state(false, k + 1, MS_NOTFOUND, NULL);
                }
            if (grx.recv) {
                mv_rx_close(&grx);
                ghas = false;
            }
            if (publish_sources && !find && !access("/run/avahi-daemon/socket", F_OK)) {
                find = mix_find_create();
                find_created = now;
            }
            if (find && now - last_sources >= 2000) {
                uint32_t count = 0;
                const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
                if (publish_sources)
                    sources_publish(srcs, count);
                mix_visible(srcs, count);
                last_sources = now;
            }
            was_usable = false;
            usleep(300000);
            continue;
        }
        if (!was_usable) { /* a monitor came: everything onto the canvas again */
            for (int i = 0; i < MV_VIEWS; i++)
                vw[i].sig[0] = 0;
            last_post = 0;
            was_usable = true;
        }

        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                usleep(100000);
                continue;
            }
            find = mix_find_create();
            find_created = last_list = last_found = now;
            if (!find) {
                LOG("mixer: multiview: cannot create finder");
                usleep(1000000);
                continue;
            }
        }

        /* Connect the sources not connected yet (looked for every 500 ms), keep the web UI's list fresh. */
        bool missing = gy && ga && !grx.recv;
        for (int k = 0; k < MIX_SRC; k++)
            missing |= mix.src[k].set && !rx[k].recv;
        if ((missing && now - last_list >= 500) || now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            last_list = now;
            if (now - last_sources >= 2000) {
                if (publish_sources)
                    sources_publish(srcs, count);
                mix_visible(srcs, count);
                last_sources = now;
            }
            if (!missing)
                last_found = now;
            for (int k = 0; k < MIX_SRC; k++) {
                struct mv_rx *r = &rx[k];
                if (!mix.src[k].set || r->recv)
                    continue;
                const NDIlib_source_t *pick = mix_find(srcs, count, k + 1);
                if (!pick)
                    continue;
                last_found = now;
                char name[128];
                snprintf(name, sizeof name, "PiNDI %s multiview %d", serial, k + 1);
                NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *pick, .color_format = mix_color(k + 1),
                                               .bandwidth = NDIlib_recv_bandwidth_lowest,
                                               .allow_video_fields = false, .p_ndi_recv_name = name };
                r->recv = ndi->recv_create_v3(&rc);
                if (!r->recv)
                    continue;
                snprintf(r->src, sizeof r->src, "%s", pick->p_ndi_name);
                LOG("mixer: multiview: source %d (%s): connecting to %s", k + 1, mix_label(k + 1), r->src);
                r->start = now;
                r->alive = now + 5000;
                r->got = false;
                r->tally = -1;
                r->lvl = MS_CONNECTING;
                mix_source_state(false, k + 1, MS_CONNECTING, NULL);
            }
            const NDIlib_source_t *gpick = gy && ga && !grx.recv ? mix_find_stream(srcs, count, mix.ovl, mix.ovl_ip)
                                                                 : NULL;
            if (gpick) {
                last_found = now;
                char name[128];
                snprintf(name, sizeof name, "PiNDI %s multiview overlay", serial);
                NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *gpick,
                                               .color_format = NDIlib_recv_color_format_UYVY_BGRA,
                                               .bandwidth = NDIlib_recv_bandwidth_lowest,
                                               .allow_video_fields = false, .p_ndi_recv_name = name };
                grx.recv = ndi->recv_create_v3(&rc);
                if (grx.recv) {
                    snprintf(grx.src, sizeof grx.src, "%s", gpick->p_ndi_name);
                    LOG("mixer: multiview: overlay: connecting to %s", grx.src);
                    grx.start = now;
                    grx.alive = now + 5000;
                    grx.got = false;
                    grx.tally = -1;
                }
            }
            if (missing && now - last_found > 30000 && now - find_created > 30000) {
                ndi->find_destroy(find); /* nothing for a while: in case the network changed */
                find = NULL;
                continue;
            }
        }

        /* The large views follow the preview and program: at once from the source's tile (coarser) until its next
         * frame comes. */
        int big_k[2] = { prev, prog };
        for (int b = 0; b < 2; b++) {
            if (vw[b].k == big_k[b])
                continue;
            vw[b].k = big_k[b];
            struct mv_view *t = big_k[b] ? &vw[1 + big_k[b]] : NULL;
            if (t && t->has) {
                uyvy_scale(t->px, t->w, t->h, t->w * 2, vw[b].px, vw[b].w, vw[b].h, vw[b].w * 2);
                vw[b].has = true;
            } else {
                uyvy_fill(vw[b].px, vw[b].w * 2, 0, 0, vw[b].w, vw[b].h, MV_Y_EMPTY, 128, 128);
                vw[b].has = false;
            }
            vw[b].dirty = true;
        }

        /* Sources on air as the overlay (the same stream also set up as a source): program tally while they are. */
        bool on_ovl[MIX_SRC] = { false };
        for (int k = 0; k < MIX_SRC && ovl && *mix.ovl; k++)
            on_ovl[k] = mix.src[k].set &&
                        ((rx[k].recv && grx.recv && !strcasecmp(rx[k].src, grx.src)) ||
                         (!strcasecmp(mix.src[k].stream, mix.ovl) && !strcmp(mix.src[k].ip, mix.ovl_ip)));

        /* New pictures: the newest of each source kept, for the drawing below. Tally to the senders. */
        for (int k = 0; k < MIX_SRC; k++) {
            struct mv_rx *r = &rx[k];
            if (!r->recv)
                continue;
            int t = (k + 1 == prog && !blank) || on_ovl[k] ? MIX_PROGRAM : k + 1 == prev ? MIX_PREVIEW : 0;
            if (r->tally != t) {
                NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM, .on_preview = t == MIX_PREVIEW };
                ndi->recv_set_tally(r->recv, &tl);
                r->tally = t;
            }
            for (int n = 0; n < 4; n++) {
                NDIlib_video_frame_v2_t v;
                NDIlib_frame_type_e ft = ndi->recv_capture_v3(r->recv, &v, NULL, NULL, 0);
                if (ft == NDIlib_frame_type_error) {
                    r->alive = 0;
                    break;
                }
                if (ft != NDIlib_frame_type_video) {
                    if (ft == NDIlib_frame_type_none)
                        break;
                    continue;
                }
                if (mix_fields(&v, k + 1)) {
                    ndi->recv_free_video_v2(r->recv, &v);
                    mv_rx_close(r);
                    break;
                }
                if (!r->got)
                    LOG("mixer: multiview: source %d: first frame after %llu ms (%dx%d)", k + 1,
                        (unsigned long long)(now - r->start), v.xres, v.yres);
                if (r->held)
                    ndi->recv_free_video_v2(r->recv, &r->last);
                r->last = v;
                r->held = r->new_tile = r->new_big = true;
                r->got = true;
                r->frame = r->alive = now;
            }
            int conns = ndi->recv_get_no_connections(r->recv);
            if (conns > 0 && now > r->alive)
                r->alive = now;
            if (r->got && now - r->frame > 3000 && r->lvl != MS_NOVIDEO) {
                r->lvl = MS_NOVIDEO;
                mix_source_state(false, k + 1, MS_NOVIDEO, NULL);
            }
            if (now > r->alive && now - r->alive > 3000) {
                LOG("mixer: multiview: source %d: lost %s", k + 1, r->src);
                mv_rx_close(r);
                r->lvl = MS_NOTFOUND;
                mix_source_state(false, k + 1, MS_NOTFOUND, NULL);
            }
        }

        /* The overlay: the newest picture kept (senders of overlays often send one only when it changes), program
         * tally to its sender while on air. */
        if (grx.recv) {
            int t = ovl ? MIX_PROGRAM : 0;
            if (grx.tally != t) {
                NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM, .on_preview = false };
                ndi->recv_set_tally(grx.recv, &tl);
                grx.tally = t;
            }
            for (int n = 0; n < 4; n++) {
                NDIlib_video_frame_v2_t v;
                NDIlib_frame_type_e ft = ndi->recv_capture_v3(grx.recv, &v, NULL, NULL, 0);
                if (ft == NDIlib_frame_type_error) {
                    grx.alive = 0;
                    break;
                }
                if (ft != NDIlib_frame_type_video) {
                    if (ft == NDIlib_frame_type_none)
                        break;
                    continue;
                }
                if (!grx.got)
                    LOG("mixer: multiview: overlay: first picture after %llu ms (%dx%d)",
                        (unsigned long long)(now - grx.start), v.xres, v.yres);
                grx.got = true;
                grx.frame = grx.alive = now;
                /* The same picture again (a still one, sent over and over): kept, nothing redrawn. */
                if (grx.held && v.FourCC == grx.last.FourCC && v.xres == grx.last.xres && v.yres == grx.last.yres &&
                    v.line_stride_in_bytes == grx.last.line_stride_in_bytes &&
                    !memcmp(v.p_data, grx.last.p_data, (size_t)v.line_stride_in_bytes * (size_t)v.yres)) {
                    ndi->recv_free_video_v2(grx.recv, &v);
                    continue;
                }
                bool alpha = mv_ovl_take(&v, gy, ga, gw, gh);
                if (!alpha && !g_noalpha_logged) {
                    LOG("mixer: multiview: overlay: no transparency (alpha) in %s's low-bandwidth stream: not "
                        "shown on the multiview", grx.src);
                    g_noalpha_logged = true;
                }
                if (grx.held)
                    ndi->recv_free_video_v2(grx.recv, &grx.last);
                grx.last = v;
                grx.held = true;
                ghas = alpha;
                if (ovl)
                    vw[0].dirty = vw[1].dirty = true;
            }
            if (ndi->recv_get_no_connections(grx.recv) > 0 && now > grx.alive)
                grx.alive = now;
            if (now > grx.alive && now - grx.alive > 3000) {
                LOG("mixer: multiview: overlay: lost %s", grx.src);
                mv_rx_close(&grx);
                ghas = false;
            }
        }
        bool ovl_now = ovl && ghas;
        if (ovl_now != ovl_shown) { /* switched on or off: the large views again */
            ovl_shown = ovl_now;
            vw[0].dirty = vw[1].dirty = true;
        }

        if (now < next_tick) {
            usleep(5000);
            continue;
        }
        next_tick = now + 1000 / MV_FPS;

        /* The newest pictures into the views: the large ones at every tick, the small ones at thumb_fps (half a
         * tick early, so 15 is every other tick). */
        bool tiles_due = now >= next_tiles;
        if (tiles_due)
            next_tiles = now + 1000 / mix_thumb_fps() - 1000 / MV_FPS / 2;
        for (int k = 0; k < MIX_SRC; k++) {
            struct mv_rx *r = &rx[k];
            if (!r->held)
                continue;
            if (tiles_due && r->new_tile) {
                r->new_tile = false;
                if (mv_take(&vw[2 + k], &r->last) && r->lvl != MS_LIVE) {
                    r->lvl = MS_LIVE;
                    mix_source_state(false, k + 1, MS_LIVE, NULL);
                }
            }
            if (r->new_big) {
                r->new_big = false;
                for (int b = 0; b < 2; b++)
                    if (vw[b].k == k + 1 && !(b == 1 && frozen))
                        mv_take(&vw[b], &r->last);
            }
        }

        /* Onto the canvas: the views whose picture or labels changed. */
        bool changed = false;
        pthread_mutex_lock(&mix.lock);
        bool vis[MIX_SRC];
        memcpy(vis, mix.visible, sizeof vis);
        pthread_mutex_unlock(&mix.lock);
        for (int i = 0; i < MV_VIEWS; i++) {
            struct mv_view *v = &vw[i];
            int k = v->k;
            struct mv_rx *r = k ? &rx[k - 1] : NULL;
            bool live = r && r->recv && r->got && now - r->frame <= 3000;
            const char *note = !k ? "" : !mix.src[k - 1].set ? "" : live ? "" :
                               r->recv && r->got ? "no video" : r->recv ? "connecting" :
                               vis[k - 1] ? "on the network" : "not found";
            if (!live && v->has && k && mix.src[k - 1].set) { /* its last picture would look live: grey */
                uyvy_fill(v->px, v->w * 2, 0, 0, v->w, v->h, MV_Y_EMPTY, 128, 128);
                v->has = false;
                v->dirty = true;
            }
            char label[200], num[16] = "";
            int tally = i == 0 ? MIX_PREVIEW : i == 1 ? MIX_PROGRAM :
                        (k == prog && !blank) || (k && on_ovl[k - 1]) ? MIX_PROGRAM : k == prev ? MIX_PREVIEW : 0;
            const uint8_t *border = tally == MIX_PROGRAM ? mv_red : tally == MIX_PREVIEW ? mv_green : mv_grey;
            if (k)
                snprintf(num, sizeof num, "%d", k);
            const char *name = k && mix.src[k - 1].set ? mix_label(k) : "";
            if (i < 2)
                snprintf(label, sizeof label, "%s   %s  %s%s", i ? "PROGRAM" : "PREVIEW", num, name,
                         i && blank ? "   BLANK" : i && frozen ? (ovl ? "   FROZEN  +  OVERLAY" : "   FROZEN")
                                                          : ovl ? "   +  OVERLAY" : "");
            else
                snprintf(label, sizeof label, "%s  %s%s", num, name, k && on_ovl[k - 1] ? "   (overlay)" : "");
            char sig[sizeof v->sig];
            snprintf(sig, sizeof sig, "%s|%s|%d", label, note, tally);
            if (!v->dirty && !strcmp(sig, v->sig))
                continue;
            snprintf(v->sig, sizeof v->sig, "%s", sig);
            v->dirty = false;
            bool over = i < 2 && ovl_shown && v->has;
            mv_compose(cv, v, face_mv, i < 2, label, i == 1 && blank ? "BLANK" : note, border, over ? gy : NULL,
                       over ? ga : NULL, i == 1 && blank);
            changed = true;
        }
        if (changed || now - last_post >= 1000) {
            NDIlib_video_frame_v2_t f = { .xres = MV_W, .yres = MV_H, .FourCC = NDIlib_FourCC_video_type_UYVY,
                                          .frame_rate_N = MV_FPS, .frame_rate_D = 1,
                                          .picture_aspect_ratio = 16.0f / 9.0f,
                                          .frame_format_type = NDIlib_frame_format_type_progressive,
                                          .timecode = 0, .p_data = cv, .line_stride_in_bytes = MV_W * 2,
                                          .timestamp = INT64_MAX };
            uint64_t us = clock_us(CLOCK_MONOTONIC);
            for (int i = 0; i < nm; i++)
                post_frame(M[i], &f, us);
            if (ndi_out_wants(NM, now))
                ndi_out_put(NM, cv, MV_FPS, 1, now);
            last_post = now;
        }
    }
    for (int k = 0; k < MIX_SRC; k++)
        if (rx[k].recv)
            mv_rx_close(&rx[k]);
    if (grx.recv)
        mv_rx_close(&grx);
    free(gy);
    free(ga);
    if (find)
        ndi->find_destroy(find);
    for (int i = 0; i < MV_VIEWS; i++) {
        free(vw[i].px);
        free(vw[i].label.a);
        free(vw[i].note.a);
    }
    if (face_mv)
        FT_Done_Face(face_mv);
    if (lib)
        FT_Done_FreeType(lib);
    free(cv);
    return NULL;
}

/* ------------------------------------------------------------------ mixer: control surfaces (Stream Deck-style keypads)
 *
 * A keypad with a screen in each key runs the mixer while plugged in (PINDI_MIXER_DECK=0: left alone). Three parts:
 *
 * - Drivers (deck_drivers[]): one per keypad model: its USB ID and HID interface, its grid, the size of its key
 *   pictures and side screens, and how to talk to it. Keys are addressed by slot: 0 .. rows * cols - 1 row by row
 *   from the top left as seen from the front, then the side screens top to bottom. Adding a model is adding a
 *   driver (and its USB ID to 90-pindi-deck.rules); nothing else changes.
 * - The layout (deck_layout): what each key shows and does, for any grid. The bottom row has the controls
 *   (Overlay, CUT, AUTO, BLANK, FREEZE, as many as fit), the rows above the sources in order (a source key sets the
 *   preview). Source keys are framed red on program and green on preview, like the multiview; Overlay, BLANK and
 *   FREEZE light up while on. Side screens show the device's state (deck_side_stats).
 * - Drawing (deck_draw, deck_draw_side): pictures of any size, 0xRRGGBB, drawn again only when what they show
 *   changes. Drivers turn them into what their keypad takes.
 *
 * The keypad is found through /sys/class/hidraw, and used through its /dev/hidraw* (open to pindi-media by
 * 90-pindi-deck.rules), so no library is needed. */

#define DECK_MAX_SLOTS 64 /* keys and side screens of the largest keypad supported */
#define DECK_MAX_PX 128   /* the largest picture */

struct deck;

struct deck_driver {
    const char *name;
    uint16_t vid, pid;
    uint16_t usage_page;      /* the HID interface to use: its report descriptor's usage page (0: any) */
    int rows, cols, key_px;   /* the grid of keys, and their pictures' size (square) */
    int side, side_px;        /* screens in a column right of the keys, and their size (0: none) */
    int keepalive_ms;         /* how often keepalive() is needed (0: never) */
    bool (*init)(struct deck *d);                                 /* wake it up, clear it */
    bool (*image)(struct deck *d, int slot, const uint32_t *px, int n); /* a picture for a slot (n x n) */
    bool (*commit)(struct deck *d);                               /* show the pictures sent (NULL: at once) */
    bool (*keepalive)(struct deck *d);
    /* An input report: the slot pressed (or released: *down false), or -1 if it isn't a key. */
    int (*key)(struct deck *d, const uint8_t *in, size_t n, bool *down);
    void (*close)(struct deck *d);                                /* clear it, before letting go */
};

struct deck {
    const struct deck_driver *drv;
    int fd;
    char path[32];
};

/* A picture as JPEG (quality 90): rgb, w x h, 3 bytes a pixel. Freed by the caller. */
static unsigned char *deck_jpeg(const uint8_t *rgb, int w, int h, unsigned long *len)
{
    struct jpeg_compress_struct ci;
    struct jpeg_error_mgr je;
    unsigned char *out = NULL;
    *len = 0;
    ci.err = jpeg_std_error(&je);
    jpeg_create_compress(&ci);
    jpeg_mem_dest(&ci, &out, len);
    ci.image_width = (JDIMENSION)w;
    ci.image_height = (JDIMENSION)h;
    ci.input_components = 3;
    ci.in_color_space = JCS_RGB;
    jpeg_set_defaults(&ci);
    jpeg_set_quality(&ci, 90, TRUE);
    jpeg_start_compress(&ci, TRUE);
    while (ci.next_scanline < ci.image_height) {
        JSAMPROW row = (JSAMPROW)rgb + (size_t)ci.next_scanline * w * 3;
        jpeg_write_scanlines(&ci, &row, 1);
    }
    jpeg_finish_compress(&ci);
    jpeg_destroy_compress(&ci);
    return out;
}

/* ---- driver: Mirabox "StreamDock" 293 family, 15 keys (sold as Streonor, Ajazz AKP153E, ...; USB 1500:3005)
 *
 * Output reports are 1024 bytes (after report ID 0): "CRT\0\0" and a command. DIS wakes it, LIG\0\0<percent> sets
 * the brightness, CLE\0\0\0<key or 0xff> clears, STP shows what was sent, CONNECT is the keep-alive (else it goes
 * back to its own pictures after a while). A picture: "BAT\0\0" <length, 2 bytes> <key>, then the JPEG in 1024-byte
 * pieces; keys take 95x95, the side screens 82x82, both turned a quarter left. A key press is an input report
 * "ACK\0\0OK\0\0" <key> <1: down, 0: up>. Its key numbers run in columns from the right, the side screens after:
 *     13 10  7  4  1 | 16
 *     14 11  8  5  2 | 17
 *     15 12  9  6  3 | 18 */

#define MB_PK 1024

static bool mb_send(struct deck *d, const uint8_t *data, size_t len)
{
    uint8_t pk[MB_PK + 1] = { 0 }; /* report ID 0, then the report */
    memcpy(pk + 1, data, len > MB_PK ? MB_PK : len);
    return write(d->fd, pk, sizeof pk) == (ssize_t)sizeof pk;
}

/* "CRT\0\0" and command c (n bytes). */
static bool mb_cmd(struct deck *d, const char *c, size_t n)
{
    uint8_t b[32] = { 'C', 'R', 'T', 0, 0 };
    memcpy(b + 5, c, n);
    return mb_send(d, b, 5 + n);
}

/* The device's number of a slot (see above). */
static int mb_key_id(int slot)
{
    return slot < 15 ? 13 - 3 * (slot % 5) + slot / 5 : 16 + (slot - 15);
}

static bool mb_init(struct deck *d)
{
    return mb_cmd(d, "DIS", 3) && mb_cmd(d, "LIG\0\0\x46", 6) /* 70 % */ && mb_cmd(d, "CLE\0\0\0\xff", 7) &&
           mb_cmd(d, "STP", 3);
}

static bool mb_image(struct deck *d, int slot, const uint32_t *px, int n)
{
    static uint8_t rgb[DECK_MAX_PX * DECK_MAX_PX * 3];
    for (int y = 0; y < n; y++) /* a quarter turn left */
        for (int x = 0; x < n; x++) {
            uint32_t p = px[x * n + (n - 1 - y)];
            uint8_t *o = rgb + (y * n + x) * 3;
            o[0] = p >> 16;
            o[1] = p >> 8;
            o[2] = p;
        }
    unsigned long len = 0;
    unsigned char *jpg = deck_jpeg(rgb, n, n, &len);
    bool ok = jpg && len > 0 && len < 65536;
    uint8_t hd[] = { 'C', 'R', 'T', 0, 0, 'B', 'A', 'T', 0, 0, (uint8_t)(len >> 8), (uint8_t)len,
                     (uint8_t)mb_key_id(slot) };
    ok = ok && mb_send(d, hd, sizeof hd);
    for (unsigned long i = 0; ok && i < len; i += MB_PK)
        ok = mb_send(d, jpg + i, len - i < MB_PK ? len - i : MB_PK);
    free(jpg);
    return ok;
}

static bool mb_commit(struct deck *d)
{
    return mb_cmd(d, "STP", 3);
}

static bool mb_keepalive(struct deck *d)
{
    return mb_cmd(d, "CONNECT", 7);
}

static int mb_key(struct deck *d, const uint8_t *in, size_t n, bool *down)
{
    (void)d;
    if (n < 11 || memcmp(in, "ACK\0\0OK\0\0", 9))
        return -1;
    *down = in[10] == 1;
    for (int slot = 0; slot < 18; slot++)
        if (mb_key_id(slot) == in[9])
            return slot;
    return -1;
}

static void mb_close(struct deck *d)
{
    mb_cmd(d, "CLE\0\0\0\xff", 7);
    mb_cmd(d, "STP", 3);
}

static const struct deck_driver deck_drivers[] = {
    { .name = "Mirabox StreamDock 15-key", .vid = 0x1500, .pid = 0x3005, .usage_page = 0xffa0, .rows = 3,
      .cols = 5, .key_px = 95, .side = 3, .side_px = 82, .keepalive_ms = 10000, .init = mb_init,
      .image = mb_image, .commit = mb_commit, .keepalive = mb_keepalive, .key = mb_key, .close = mb_close },
};

/* The first usage page in a HID report descriptor (0: none found). */
static unsigned hid_usage_page(const uint8_t *rd, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned tag = rd[i], size = tag & 3 ? 1u << ((tag & 3) - 1) : 0;
        if ((tag & 0xfc) == 0x04 && i + size < n) /* Usage Page */
            return size == 1 ? rd[i + 1] : size == 2 ? (unsigned)(rd[i + 1] | rd[i + 2] << 8) : 0;
        i += size;
    }
    return 0;
}

/* Find and open a supported keypad: d's driver, file and path. *denied: one is there, but not open to this user. */
static bool deck_open(struct deck *d, bool *denied)
{
    *denied = false;
    for (int i = 0; i < 32; i++) {
        char p[96], line[256];
        snprintf(p, sizeof p, "/sys/class/hidraw/hidraw%d/device/uevent", i);
        FILE *f = fopen(p, "r");
        if (!f)
            continue;
        unsigned bus = 0, vid = 0, pid = 0;
        while (fgets(line, sizeof line, f))
            sscanf(line, "HID_ID=%x:%x:%x", &bus, &vid, &pid);
        fclose(f);
        for (size_t k = 0; k < sizeof deck_drivers / sizeof deck_drivers[0]; k++) {
            const struct deck_driver *drv = &deck_drivers[k];
            if (vid != drv->vid || pid != drv->pid)
                continue;
            if (drv->usage_page) {
                uint8_t rd[64];
                snprintf(p, sizeof p, "/sys/class/hidraw/hidraw%d/device/report_descriptor", i);
                int fd = open(p, O_RDONLY | O_CLOEXEC);
                ssize_t got = fd >= 0 ? read(fd, rd, sizeof rd) : -1;
                if (fd >= 0)
                    close(fd);
                if (got > 0 && hid_usage_page(rd, (size_t)got) != drv->usage_page)
                    continue; /* another interface of it (a keyboard, ...) */
            }
            snprintf(d->path, sizeof d->path, "/dev/hidraw%d", i);
            d->fd = open(d->path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (d->fd >= 0) {
                d->drv = drv;
                return true;
            }
            if (errno == EACCES || errno == EPERM)
                *denied = true;
        }
    }
    return false;
}

/* ---- drawing: a picture n x n (n pixels a row), 0xRRGGBB. Sizes are given for 95 and scaled (DS). */

#define DS(v) ((v) * n / 95)
static uint32_t deck_px[DECK_MAX_PX * DECK_MAX_PX]; /* the picture being drawn (the keypad thread's) */

static void deck_fill(uint32_t *px, int n, int x0, int y0, int x1, int y1, uint32_t rgb)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            px[y * n + x] = rgb;
}

static void deck_frame(uint32_t *px, int n, int t, uint32_t rgb)
{
    deck_fill(px, n, 0, 0, n, t, rgb);
    deck_fill(px, n, 0, n - t, n, n, rgb);
    deck_fill(px, n, 0, 0, t, n, rgb);
    deck_fill(px, n, n - t, 0, n, n, rgb);
}

/* One line of text centred between x0 and x1, its middle at y; cut off if too wide. */
static void deck_line(FT_Face f, uint32_t *px, int n, const char *s, int sz, int x0, int x1, int y, uint32_t rgb)
{
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)sz);
    int w = text_width_f(f, s), asc = (int)(f->size->metrics.ascender >> 6),
        h = asc - (int)(f->size->metrics.descender >> 6);
    int x = w <= x1 - x0 ? x0 + (x1 - x0 - w) / 2 : x0;
    draw_text_f(f, px, n, n, x, y - h / 2 + asc, s, rgb);
}

/* A label as large as fits (at most sz pixels) between x0 and x1 around y: on one line, else on two. */
static void deck_label(FT_Face f, uint32_t *px, int n, const char *s, int sz, int x0, int x1, int y, uint32_t rgb)
{
    int min = DS(14) > 9 ? DS(14) : 9;
    for (int z = sz; z >= min; z -= 2) {
        FT_Set_Pixel_Sizes(f, 0, (FT_UInt)z);
        if (text_width_f(f, s) <= x1 - x0) {
            deck_line(f, px, n, s, z, x0, x1, y, rgb);
            return;
        }
    }
    /* Two lines, split at the space nearest the middle. */
    char a[64], b[64];
    int len = (int)strlen(s), cut = -1;
    for (int i = 0; i < len && i < (int)sizeof a - 1; i++)
        if (s[i] == ' ' && (cut < 0 || abs(i - len / 2) < abs(cut - len / 2)))
            cut = i;
    if (cut > 0) {
        snprintf(a, sizeof a, "%.*s", cut, s);
        snprintf(b, sizeof b, "%s", s + cut + 1);
        for (int z = sz * 3 / 4; z >= min * 3 / 4; z--) {
            FT_Set_Pixel_Sizes(f, 0, (FT_UInt)z);
            if (text_width_f(f, a) <= x1 - x0 && text_width_f(f, b) <= x1 - x0) {
                int h = (int)((f->size->metrics.ascender - f->size->metrics.descender) >> 6);
                deck_line(f, px, n, a, z, x0, x1, y - h / 2, rgb);
                deck_line(f, px, n, b, z, x0, x1, y + h / 2, rgb);
                return;
            }
        }
    }
    deck_line(f, px, n, s, min, x0, x1, y, rgb);
}

/* ---- the layout */

enum { DK_NONE, DK_SRC, DK_OVERLAY, DK_CUT, DK_AUTO, DK_BLANK, DK_FREEZE };

/* What a key shows, and so what it does: drawn again only when this changes. */
struct deck_look {
    int kind, k;     /* k: DK_SRC: the source; DK_AUTO: the crossfade's length (ms) */
    bool live, program, preview, on, dim;
    char label[64];
};

/* What every key of a rows x cols grid shows now, row by row (l: rows * cols of them). */
static void deck_layout(int rows, int cols, struct deck_look *l)
{
    memset(l, 0, sizeof(struct deck_look) * (size_t)(rows * cols));
    pthread_mutex_lock(&mix.lock);
    int prog = mix.program, prev = mix.preview, fade_ms = mix.fade_ms;
    bool ovl = mix.overlay, blank = mix.blank, frozen = mix.freeze;
    bool live[MIX_SRC];
    for (int k = 0; k < MIX_SRC; k++)
        live[k] = (mix.lvl_av[k] > mix.lvl_mv[k] ? mix.lvl_av[k] : mix.lvl_mv[k]) == MS_LIVE;
    pthread_mutex_unlock(&mix.lock);
    int src_keys = (rows - 1) * cols; /* every row but the last */
    for (int k = 1; k <= MIX_SRC && k <= src_keys; k++) {
        struct deck_look *s = &l[k - 1];
        if (!mix.src[k - 1].set)
            continue;
        s->kind = DK_SRC;
        s->k = k;
        s->live = live[k - 1];
        s->program = k == prog && !blank;
        s->preview = k == prev && !s->program;
        snprintf(s->label, sizeof s->label, "%s", mix_label(k));
    }
    static const int controls[] = { DK_OVERLAY, DK_CUT, DK_AUTO, DK_BLANK, DK_FREEZE };
    for (int c = 0; c < cols && c < (int)(sizeof controls / sizeof controls[0]); c++) {
        struct deck_look *s = &l[(rows - 1) * cols + c];
        s->kind = controls[c];
        s->on = s->kind == DK_OVERLAY ? ovl : s->kind == DK_BLANK ? blank : s->kind == DK_FREEZE && frozen;
        s->dim = s->kind == DK_OVERLAY && !*mix.ovl;
        s->k = s->kind == DK_AUTO ? fade_ms : 0;
    }
}

/* Cut (or crossfade) between program and preview: they swap. */
static void mix_cut(bool fade)
{
    pthread_mutex_lock(&mix.lock);
    int p = mix.program, v = mix.preview;
    pthread_mutex_unlock(&mix.lock);
    mix_set(v, p, -1, -1, -1, fade);
}

/* A key showing l was pressed. */
static void deck_press(const struct deck_look *l)
{
    pthread_mutex_lock(&mix.lock);
    bool g = mix.overlay, b = mix.blank, z = mix.freeze;
    pthread_mutex_unlock(&mix.lock);
    switch (l->kind) {
    case DK_SRC: mix_set(0, l->k, -1, -1, -1, false); break;
    case DK_OVERLAY:
        if (*mix.ovl)
            mix_set(0, 0, !g, -1, -1, false);
        break;
    case DK_CUT: mix_cut(false); break;
    case DK_AUTO: mix_cut(true); break;
    case DK_BLANK: mix_set(0, 0, -1, !b, -1, false); break;
    case DK_FREEZE: mix_set(0, 0, -1, -1, !z, false); break;
    default: break;
    }
}

/* Draw key l, n x n. */
static void deck_draw(FT_Face f, uint32_t *px, int n, const struct deck_look *l)
{
    const uint32_t red = 0xe0281e, green = 0x1fb83f, white = 0xffffff, muted = 0x8a9aa8;
    int m = DS(6); /* margin */
    switch (l->kind) {
    case DK_SRC: {
        deck_fill(px, n, 0, 0, n, n, l->live ? 0x1a232d : 0x101418);
        if (l->program || l->preview)
            deck_frame(px, n, DS(7), l->program ? red : green);
        if (f) {
            char num[8];
            snprintf(num, sizeof num, "%d", l->k);
            FT_Set_Pixel_Sizes(f, 0, (FT_UInt)DS(14));
            draw_text_f(f, px, n, n, DS(11), DS(24), num, l->program || l->preview ? white : muted);
            deck_label(f, px, n, l->label, DS(24), DS(10), n - DS(10), DS(55), l->live ? white : 0x707a84);
            if (!l->live)
                deck_line(f, px, n, "no video", DS(11), DS(10), n - DS(10), DS(78), 0xd0a020);
        }
        break;
    }
    case DK_OVERLAY:
        deck_fill(px, n, 0, 0, n, n, l->on ? 0xe0a000 : 0x2a3644);
        if (f)
            deck_label(f, px, n, "OVERLAY", DS(18), m, n - m, DS(47), l->dim ? 0x505a64 : l->on ? 0x000000 : white);
        break;
    case DK_CUT:
        deck_fill(px, n, 0, 0, n, n, 0x8e2c27);
        if (f)
            deck_label(f, px, n, "CUT", DS(28), m, n - m, DS(47), white);
        break;
    case DK_AUTO:
        deck_fill(px, n, 0, 0, n, n, 0x6b3a1e);
        if (f) {
            char t[24];
            snprintf(t, sizeof t, "fade %g s", l->k / 1000.0);
            deck_label(f, px, n, "AUTO", DS(26), m, n - m, DS(40), white);
            deck_line(f, px, n, t, DS(13), m, n - m, DS(70), 0xe8c8b0);
        }
        break;
    case DK_BLANK:
        deck_fill(px, n, 0, 0, n, n, l->on ? 0x000000 : 0x2a3644);
        if (l->on)
            deck_frame(px, n, DS(7), red);
        if (f)
            deck_label(f, px, n, "BLANK", DS(22), DS(8), n - DS(8), DS(47), l->on ? red : white);
        break;
    case DK_FREEZE:
        deck_fill(px, n, 0, 0, n, n, l->on ? 0xe0c000 : 0x2a3644);
        if (f)
            deck_label(f, px, n, l->on ? "FROZEN" : "FREEZE", DS(20), m, n - m, DS(47), l->on ? 0x000000 : white);
        break;
    default:
        deck_fill(px, n, 0, 0, n, n, 0x000000);
    }
}

/* ---- side screens: the device's state */

#define DECK_SIDE_STATS 3

struct deck_side {
    char title[16], value[24], sub[32];
    int level; /* 0 fine, 1 getting high, 2 too high */
    int bar;   /* 0-100: a bar along the bottom (-1: none) */
};

/* How busy the network is, in percent: of the wired ports (those with a link speed), the busiest one, in its
 * busier direction (they are full duplex), against its link speed. Over the time since the last call; -1 the first
 * time, or without a wired link. */
static int deck_net_percent(uint64_t now)
{
    static struct { char name[16]; unsigned long long rx, tx; } last[8];
    static uint64_t last_at;
    int pct = -1;
    char line[256];
    FILE *f = fopen("/proc/net/dev", "r");
    while (f && fgets(line, sizeof line, f)) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = 0;
        char *name = line;
        while (*name == ' ')
            name++;
        unsigned long long c[9];
        if (!strcmp(name, "lo") || strlen(name) >= sizeof last[0].name ||
            sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu", &c[0], &c[1], &c[2], &c[3], &c[4],
                   &c[5], &c[6], &c[7], &c[8]) != 9)
            continue;
        int slot = -1;
        for (int i = 0; i < 8 && slot < 0; i++)
            if (!strcmp(last[i].name, name))
                slot = i;
        bool known = slot >= 0;
        for (int i = 0; i < 8 && slot < 0; i++)
            if (!*last[i].name) {
                slot = i;
                snprintf(last[i].name, sizeof last[i].name, "%s", name);
            }
        if (slot < 0)
            continue;
        char path[64];
        int speed = 0; /* Mbit/s; none (-1, or no file) on Wi-Fi and while down */
        snprintf(path, sizeof path, "/sys/class/net/%s/speed", name);
        FILE *sf = fopen(path, "r");
        if (sf) {
            if (fscanf(sf, "%d", &speed) != 1)
                speed = 0;
            fclose(sf);
        }
        if (known && speed > 0 && last_at && now > last_at && c[0] >= last[slot].rx && c[8] >= last[slot].tx) {
            unsigned long long busier = c[0] - last[slot].rx > c[8] - last[slot].tx ? c[0] - last[slot].rx
                                                                                      : c[8] - last[slot].tx;
            /* bytes over ms -> kbit/s; against speed in Mbit/s */
            int p = (int)(busier * 8 / (now - last_at) * 100 / ((unsigned long long)speed * 1000));
            if (p > pct)
                pct = p > 100 ? 100 : p;
        }
        last[slot].rx = c[0];
        last[slot].tx = c[8];
    }
    if (f)
        fclose(f);
    last_at = now;
    return pct;
}

/* side[0]: CPU; side[1]: temperature and memory; side[2]: the network (deck_net_percent). From /proc and /sys; CPU
 * and network are over the time since the last call. */
static void deck_side_stats(struct deck_side side[DECK_SIDE_STATS], uint64_t now)
{
    static unsigned long long c_busy, c_all;
    memset(side, 0, sizeof(struct deck_side) * DECK_SIDE_STATS);
    /* CPU: the busy share of all time. */
    unsigned long long v[8] = { 0 }, busy = 0, all = 0;
    FILE *f = fopen("/proc/stat", "r");
    if (f && fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                    &v[6], &v[7]) == 8) {
        for (int i = 0; i < 8; i++)
            all += v[i];
        busy = all - v[3] - v[4]; /* not idle, not waiting for I/O */
    }
    if (f)
        fclose(f);
    int cpu = all > c_all && c_all ? (int)((busy - c_busy) * 100 / (all - c_all)) : -1;
    c_busy = busy;
    c_all = all;
    int temp = -1;
    f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (f && fscanf(f, "%d", &temp) == 1)
        temp = (temp + 500) / 1000;
    else
        temp = -1;
    if (f)
        fclose(f);
    /* Memory in use: all but what is available. */
    long total = 0, avail = 0;
    char line[256];
    f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f)) {
        sscanf(line, "MemTotal: %ld", &total);
        sscanf(line, "MemAvailable: %ld", &avail);
    }
    if (f)
        fclose(f);
    int mem = total > 0 ? (int)((total - avail) * 100 / total) : -1;
    int net = deck_net_percent(now);

    snprintf(side[0].title, sizeof side[0].title, "CPU");
    if (cpu >= 0)
        snprintf(side[0].value, sizeof side[0].value, "%d%%", cpu);
    side[0].level = cpu >= 95 ? 2 : cpu >= 85 ? 1 : 0;
    side[0].bar = cpu;
    if (mix_is_behind()) { /* the preview and the multiview slowed down */
        snprintf(side[0].sub, sizeof side[0].sub, "BEHIND");
        side[0].level = 2;
    }
    snprintf(side[1].title, sizeof side[1].title, "TEMP");
    if (temp >= 0)
        snprintf(side[1].value, sizeof side[1].value, "%d°C", temp);
    if (mem >= 0)
        snprintf(side[1].sub, sizeof side[1].sub, "RAM %d%%", mem);
    int lt = temp >= 80 ? 2 : temp >= 70 ? 1 : 0, lm = mem >= 93 ? 2 : mem >= 85 ? 1 : 0;
    side[1].level = lt > lm ? lt : lm;
    side[1].bar = -1;
    snprintf(side[2].title, sizeof side[2].title, "NET");
    if (net >= 0)
        snprintf(side[2].value, sizeof side[2].value, "%d%%", net);
    side[2].level = net >= 85 ? 2 : net >= 70 ? 1 : 0;
    side[2].bar = net;
}

/* Draw side screen t, n x n. */
static void deck_draw_side(FT_Face f, uint32_t *px, int n, const struct deck_side *t)
{
    static const uint32_t bg[3] = { 0x10161c, 0x6a4a00, 0x7a1410 };
    deck_fill(px, n, 0, 0, n, n, bg[t->level < 0 || t->level > 2 ? 0 : t->level]);
    if (!f)
        return;
    deck_line(f, px, n, t->title, DS(14), DS(2), n - DS(2), DS(13), 0x8a9aa8);
    deck_label(f, px, n, *t->value ? t->value : "-", DS(28), DS(3), n - DS(3), DS(44), 0xffffff);
    if (*t->sub)
        deck_line(f, px, n, t->sub, DS(14), DS(2), n - DS(2), DS(73), 0xd0d8e0);
    if (t->bar >= 0) {
        int w = (n - 2 * DS(7)) * (t->bar > 100 ? 100 : t->bar) / 100;
        deck_fill(px, n, DS(7), n - DS(16), n - DS(7), n - DS(9), 0x2a3644);
        deck_fill(px, n, DS(7), n - DS(16), DS(7) + w, n - DS(9),
                  t->level == 2 ? 0xff5040 : t->level == 1 ? 0xffc040 : 0x2bb3a3);
    }
}

/* ---- the keypad thread: finds a keypad (every 2 s while there is none), keeps its keys up to date (side screens
 * every 2 s), acts on its key presses. */

static void *mix_deck_thread(void *arg)
{
    (void)arg;
    FT_Library lib = NULL;
    FT_Face f = NULL;
    if (FT_Init_FreeType(&lib) ||
        (FT_New_Face(lib, "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0, &f) &&
         FT_New_Face(lib, cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), 0, &f)))
        f = NULL;
    struct deck d = { .fd = -1 };
    struct deck_look looks[DECK_MAX_SLOTS], shown[DECK_MAX_SLOTS];
    struct deck_side side_shown[DECK_SIDE_STATS];
    bool known[DECK_MAX_SLOTS];
    bool denied_logged = false;
    uint64_t next_scan = 0, alive = 0, side_at = 0;
    while (running) {
        uint64_t now = now_ms();
        if (d.fd < 0) {
            if (now < next_scan) {
                usleep(200000);
                continue;
            }
            next_scan = now + 2000;
            bool denied;
            if (!deck_open(&d, &denied)) {
                if (denied && !denied_logged)
                    LOG("mixer: a keypad is plugged in, but %s is not open to the player (90-pindi-deck.rules)",
                        d.path);
                denied_logged = denied;
                continue;
            }
            const struct deck_driver *drv = d.drv;
            if (drv->rows * drv->cols + drv->side > DECK_MAX_SLOTS || drv->key_px > DECK_MAX_PX ||
                drv->side_px > DECK_MAX_PX || !drv->init(&d)) {
                close(d.fd);
                d.fd = -1;
                continue;
            }
            LOG("mixer: keypad %s on %s", drv->name, d.path);
            memset(known, 0, sizeof known);
            alive = now;
            side_at = 0;
        }
        const struct deck_driver *drv = d.drv;
        int keys = drv->rows * drv->cols;
        bool lost = false;

        /* Key presses. */
        struct pollfd pf = { .fd = d.fd, .events = POLLIN };
        int pr = poll(&pf, 1, 40);
        if (pr > 0 && (pf.revents & (POLLERR | POLLHUP | POLLNVAL)))
            lost = true;
        else if (pr > 0 && (pf.revents & POLLIN)) {
            uint8_t in[1024];
            ssize_t n;
            while ((n = read(d.fd, in, sizeof in)) > 0) {
                bool down = false;
                int slot = drv->key(&d, in, (size_t)n, &down);
                if (slot >= 0 && slot < keys && down && known[slot])
                    deck_press(&shown[slot]); /* what the key showed when pressed */
            }
            if (n < 0 && errno != EAGAIN && errno != EINTR)
                lost = true;
        }

        /* The keys whose picture changed. */
        bool sent = false;
        deck_layout(drv->rows, drv->cols, looks);
        for (int slot = 0; slot < keys && !lost; slot++) {
            if (known[slot] && !memcmp(&looks[slot], &shown[slot], sizeof looks[slot]))
                continue;
            deck_draw(f, deck_px, drv->key_px, &looks[slot]);
            if (!drv->image(&d, slot, deck_px, drv->key_px)) {
                lost = true;
                break;
            }
            shown[slot] = looks[slot];
            known[slot] = true;
            sent = true;
        }
        /* The side screens, every 2 s. */
        if (!lost && drv->side && now - side_at >= 2000) {
            struct deck_side side[DECK_SIDE_STATS];
            deck_side_stats(side, now);
            side_at = now;
            for (int i = 0; i < drv->side && i < DECK_SIDE_STATS && !lost; i++) {
                int slot = keys + i;
                if (known[slot] && !memcmp(&side[i], &side_shown[i], sizeof side[i]))
                    continue;
                deck_draw_side(f, deck_px, drv->side_px, &side[i]);
                if (!drv->image(&d, slot, deck_px, drv->side_px)) {
                    lost = true;
                    break;
                }
                side_shown[i] = side[i];
                known[slot] = true;
                sent = true;
            }
        }
        if (!lost && sent && drv->commit)
            lost = !drv->commit(&d);
        if (!lost && drv->keepalive_ms && now - alive >= (uint64_t)drv->keepalive_ms) {
            lost = !drv->keepalive(&d);
            alive = now;
        }
        if (lost) {
            LOG("mixer: keypad on %s gone", d.path);
            close(d.fd);
            d.fd = -1;
            next_scan = now + 1000;
        }
    }
    if (d.fd >= 0) {
        if (d.drv->close)
            d.drv->close(&d);
        close(d.fd);
    }
    if (f)
        FT_Done_Face(f);
    if (lib)
        FT_Done_FreeType(lib);
    return NULL;
}

/* After configure_output() on every output: mixer mode's settings and each output's role. */
static void configure_mixer(void)
{
    mix.on = !strcmp(cfg("PINDI_MIXER", "0"), "1");
    int nsrc = 0, first = 0, second = 0;
    for (int k = 1; k <= MIX_SRC; k++) {
        char key[48];
        snprintf(key, sizeof key, "PINDI_MIXER_SRC%d", k);
        const char *s = cfg(key, "");
        if (!*s)
            continue;
        mix.src[k - 1].set = true;
        snprintf(mix.src[k - 1].stream, sizeof mix.src[k - 1].stream, "%s", s);
        snprintf(key, sizeof key, "PINDI_MIXER_SRC%d_IP", k);
        snprintf(mix.src[k - 1].ip, sizeof mix.src[k - 1].ip, "%s", cfg(key, ""));
        snprintf(key, sizeof key, "PINDI_MIXER_SRC%d_LABEL", k);
        snprintf(mix.src[k - 1].label, sizeof mix.src[k - 1].label, "%s", cfg(key, ""));
        nsrc++;
        if (!first)
            first = k;
        else if (!second)
            second = k;
    }
    snprintf(mix.ovl, sizeof mix.ovl, "%s", cfg("PINDI_MIXER_OVERLAY", ""));
    snprintf(mix.ovl_ip, sizeof mix.ovl_ip, "%s", cfg("PINDI_MIXER_OVERLAY_IP", ""));
    int roles = 0;
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        const char *r = ocfg(o->n, "MIXER", "");
        o->mix_role = MIX_NONE;
        for (int j = MIX_PROGRAM; j <= MIX_MULTIVIEW && mix.on && !o->disabled; j++)
            if (!strcasecmp(r, mix_role_names[j]))
                o->mix_role = j;
        roles += o->mix_role != MIX_NONE;
    }
    /* The NDI outputs (PINDI_MIXER_NDI_PROGRAM, _PREVIEW, _MULTIVIEW: on unless 0). */
    static const char *const ndi_names[3] = { "PROGRAM", "PREVIEW", "MULTIVIEW" };
    int nndi = 0;
    for (int i = 0; i < 3; i++) {
        if (mix.ndi[i].started)
            continue;
        char key[48];
        snprintf(key, sizeof key, "PINDI_MIXER_NDI_%s", ndi_names[i]);
        snprintf(mix.ndi[i].name, sizeof mix.ndi[i].name, "%s", ndi_names[i]);
        mix.ndi[i].on = mix.on && strcmp(cfg(key, "1"), "0");
        mix.ndi[i].max_fps = 0; /* PREVIEW: mix.preview_fps, below */
        nndi += mix.ndi[i].on;
    }
    if (mix.on && (!nsrc || (!roles && !nndi))) {
        LOG("mixer: on, but %s: mixer off", !nsrc ? "no sources are set up"
                                                  : "no output has a mixer role and the NDI outputs are off");
        for (int i = 0; i < 3; i++)
            mix.ndi[i].on = false;
        mix.on = false;
        for (int i = 0; i < nout; i++)
            outs[i].mix_role = MIX_NONE;
    }
    if (!mix.on)
        return;
    mix.program = first;
    mix.preview = second ? second : first;
    mix.overlay = false;
    mix.blank = false;
    mix.freeze = false;
    mix.fade_ms = atoi(cfg("PINDI_MIXER_FADE_MS", "1000"));
    if (mix.fade_ms < 0 || mix.fade_ms > 5000)
        mix.fade_ms = 1000;
    /* The preview and the multiview's small views are for the operator: fewer pictures a second, less work. */
    mix.preview_fps = atoi(cfg("PINDI_MIXER_PREVIEW_FPS", "30"));
    if (mix.preview_fps < 0 || mix.preview_fps > 60)
        mix.preview_fps = 30;
    mix.ndi[1].max_fps = mix.preview_fps;
    /* The program (its screens and NDI PROGRAM): as received (0), or at most 30 a second: a 60p source then
     * costs half to show, blend and compress. (PINDI_MIXER_NDI_PROGRAM_FPS: its first name, NDI PROGRAM only.) */
    mix.program_fps = atoi(cfg("PINDI_MIXER_PROGRAM_FPS", cfg("PINDI_MIXER_NDI_PROGRAM_FPS", "0")));
    if (mix.program_fps < 0 || mix.program_fps > 60)
        mix.program_fps = 0;
    mix.ndi[0].max_fps = mix.program_fps;
    mix.thumb_fps = atoi(cfg("PINDI_MIXER_THUMB_FPS", "15"));
    if (mix.thumb_fps < 1 || mix.thumb_fps > MV_FPS)
        mix.thumb_fps = 15;
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->mix_role == MIX_NONE)
            continue;
        /* The mixer decides what these show: their own stream settings are not used. Program and preview have the
         * lowest delay (the room hears the sound live); a display without video stays on. */
        o->low_delay = true;
        o->pacing = false;
        o->standby_min = 0;
        o->backup[0] = 0;
        if (o->mix_role == MIX_PROGRAM && *mix.ovl) {
            snprintf(o->ov_target, sizeof o->ov_target, "%s", mix.ovl);
            snprintf(o->ov_ip, sizeof o->ov_ip, "%s", mix.ovl_ip);
            if (!mix_ovl_out && !o->disabled && mix.ndi[0].on) {
                mix.ovl_y = malloc(NDI_OUT_SZ);
                mix.ovl_a = malloc((size_t)1920 * 1080);
                if (mix.ovl_y && mix.ovl_a)
                    mix_ovl_out = o;
            }
        } else if (o->mix_role != MIX_PROGRAM) {
            o->ov_target[0] = 0; /* the overlay goes on program only */
        }
        snprintf(o->target, sizeof o->target, "%s", o->mix_role == MIX_MULTIVIEW ? "Multiview" : mix.src[first - 1].stream);
        o->source_ip[0] = 0;
        LOG("output %d: mixer %s%s%s", o->n, mix_role_names[o->mix_role],
            o->mix_role == MIX_PROGRAM && *mix.ovl ? ", overlay " : "", o->mix_role == MIX_PROGRAM ? mix.ovl : "");
    }
    for (int k = 1; k <= MIX_SRC; k++)
        if (mix.src[k - 1].set)
            LOG("mixer: source %d: %s%s%s%s%s", k, mix.src[k - 1].stream, *mix.src[k - 1].ip ? " from " : "",
                mix.src[k - 1].ip, *mix.src[k - 1].label ? " - " : "", mix.src[k - 1].label);
    mix_poll(); /* the last state the web UI asked for (it outlives a restart of the player) */
    /* ... unless changed since on the Stream Deck: the state this player last reached, if newer. */
    struct stat sc, sr;
    int rp, rv, rg, rb, rz;
    unsigned t;
    if (!stat(RUN_DIR "/mixer", &sr) && (stat(CTL_DIR "/mixer", &sc) ||
                                         sr.st_mtim.tv_sec > sc.st_mtim.tv_sec ||
                                         (sr.st_mtim.tv_sec == sc.st_mtim.tv_sec && sr.st_mtim.tv_nsec > sc.st_mtim.tv_nsec)) &&
        mix_read(RUN_DIR "/mixer", &rp, &rv, &rg, &rb, &rz, &t))
        mix_set(rp, rv, rg, rb, rz, false);
    pthread_mutex_lock(&mix.lock);
    bool g = mix.overlay && !mix.blank;
    mix.fade_req = false; /* nothing to fade from yet */
    pthread_mutex_unlock(&mix.lock);
    mix_overlay_apply(g);
    mix_publish();
}

static void mix_start(void)
{
    if (!mix.on)
        return;
    bool av = false, mv = false;
    for (int i = 0; i < nout; i++) {
        av |= outs[i].mix_role == MIX_PROGRAM || outs[i].mix_role == MIX_PREVIEW;
        mv |= outs[i].mix_role == MIX_MULTIVIEW;
    }
    for (int i = 0; i < 3; i++) /* before the threads that feed them */
        ndi_out_start(&mix.ndi[i]);
    av |= mix.ndi[0].started || mix.ndi[1].started;
    mv |= mix.ndi[2].started;
    mix_publish();
    if (av && !mix.av_started && !pthread_create(&mix.av_thr, NULL, mix_av_thread, NULL))
        mix.av_started = true;
    if (mv && !mix.mv_started && !pthread_create(&mix.mv_thr, NULL, mix_mv_thread, NULL))
        mix.mv_started = true;
    if (strcmp(cfg("PINDI_MIXER_DECK", "1"), "0") && !mix.deck_started &&
        !pthread_create(&mix.deck_thr, NULL, mix_deck_thread, NULL))
        mix.deck_started = true;
}

/* ------------------------------------------------------------------ preview for the web UI */

#define THUMB_W 384

/* Pixel (x, y) of buffer b as 0xRRGGBB. Dumb buffers are write-combined: only sample what we need. */
static uint32_t buf_pixel(const struct buf *b, int x, int y)
{
    const uint8_t *row = b->map + (size_t)y * b->pitch;
    int Y, U, V;
    switch (b->fmt) {
    case DRM_FORMAT_XRGB8888: { const uint8_t *p = row + x * 4; return p[2] << 16 | p[1] << 8 | p[0]; }
    case DRM_FORMAT_XBGR8888: { const uint8_t *p = row + x * 4; return p[0] << 16 | p[1] << 8 | p[2]; }
    case DRM_FORMAT_UYVY: { const uint8_t *p = row + (x & ~1) * 2; U = p[0]; V = p[2]; Y = p[1 + (x & 1) * 2]; break; }
    case DRM_FORMAT_NV16: {
        const uint8_t *uv = b->map + b->uv_off + (size_t)y * b->pitch + (x & ~1);
        Y = row[x]; U = uv[0]; V = uv[1]; break;
    }
    case DRM_FORMAT_NV12: {
        const uint8_t *uv = b->map + b->uv_off + (size_t)(y / 2) * b->pitch + (x & ~1);
        Y = row[x]; U = uv[0]; V = uv[1]; break;
    }
    default: return 0;
    }
    /* BT.709 limited range (NDI's HD colour space). */
    int c = Y - 16, d = U - 128, e = V - 128;
    int r = (298 * c + 459 * e + 128) >> 8, g = (298 * c - 55 * d - 136 * e + 128) >> 8, bl = (298 * c + 541 * d + 128) >> 8;
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    bl = bl < 0 ? 0 : bl > 255 ? 255 : bl;
    return (uint32_t)r << 16 | g << 8 | bl;
}

/* While the web UI asks for it (touches out<n>.thumbreq), write out<n>.jpg: what is on screen now. */
static void thumb_publish(struct output *o)
{
    char path[64], tmp[72];
    struct stat st;
    snprintf(path, sizeof path, WEB_RUN "/out%d.thumbreq", o->n);
    if (stat(path, &st) || time(NULL) - st.st_mtime > 15)
        return;

    /* Preview thread: pin the buffers (output_disable / reallocation wait for thumb_reading). A buffer
     * may get a newer frame written into it while we sample it - harmless for a preview. */
    pthread_mutex_lock(&o->lock);
    if (!o->usable) {
        pthread_mutex_unlock(&o->lock);
        return;
    }
    o->thumb_reading = true;
    struct buf *b = (!o->on_splash && o->scanout >= 0) ? &o->vid[o->scanout] : NULL;
    double ar = b ? o->vaspect[o->scanout] : 0;
    const uint32_t *comp = o->comp;
    int W = o->W, sw = b ? b->w : o->W, sh = b ? b->h : o->H;
    struct output *L = NULL; /* showing another output's buffer (decode once): pin that one instead */
    int li = -1;
    if (!b && !o->on_splash) {
        pthread_mutex_lock(&share_mu);
        L = o->ext_scanout_of;
        li = o->ext_scanout;
        pthread_mutex_unlock(&share_mu);
    }
    pthread_mutex_unlock(&o->lock);
    if (L) {
        struct output *lo = L;
        pthread_mutex_lock(&lo->lock);
        if (lo->usable && lo->vstate[li] != B_NONE) {
            lo->thumb_reading = true; /* this thread does one output at a time: never L's own preview now */
            b = &lo->vid[li];
            ar = lo->vaspect[li];
            sw = b->w;
            sh = b->h;
        } else {
            L = NULL;
        }
        pthread_mutex_unlock(&lo->lock);
    }
    if (!ar)
        ar = (double)sw / sh;
    int tw = THUMB_W, th = (int)(THUMB_W / ar + 0.5);
    uint8_t *rgb = th >= 16 && th <= THUMB_W * 2 ? malloc((size_t)tw * th * 3) : NULL;
    if (!rgb) {
        pthread_mutex_lock(&o->lock);
        o->thumb_reading = false;
        pthread_mutex_unlock(&o->lock);
        return;
    }
    uint64_t t0 = clock_us(CLOCK_MONOTONIC);
    for (int y = 0; y < th; y++) {
        int sy = (int)(((long)y * sh + sh / 2) / th);
        for (int x = 0; x < tw; x++) {
            int sx = (int)(((long)x * sw + sw / 2) / tw);
            uint32_t p = b ? buf_pixel(b, sx, sy) : comp[(size_t)sy * W + sx];
            uint8_t *d = rgb + ((size_t)y * tw + x) * 3;
            d[0] = p >> 16;
            d[1] = p >> 8;
            d[2] = p;
        }
    }
    pthread_mutex_lock(&o->lock);
    o->thumb_reading = false;
    pthread_mutex_unlock(&o->lock);
    if (L) {
        pthread_mutex_lock(&L->lock);
        L->thumb_reading = false;
        pthread_mutex_unlock(&L->lock);
    }

    struct jpeg_compress_struct ci;
    struct jpeg_error_mgr je;
    unsigned char *out = NULL;
    unsigned long out_len = 0;
    ci.err = jpeg_std_error(&je);
    jpeg_create_compress(&ci);
    jpeg_mem_dest(&ci, &out, &out_len);
    ci.image_width = tw;
    ci.image_height = th;
    ci.input_components = 3;
    ci.in_color_space = JCS_RGB;
    jpeg_set_defaults(&ci);
    jpeg_set_quality(&ci, 75, TRUE);
    jpeg_start_compress(&ci, TRUE);
    while (ci.next_scanline < ci.image_height) {
        JSAMPROW row = rgb + (size_t)ci.next_scanline * tw * 3;
        jpeg_write_scanlines(&ci, &row, 1);
    }
    jpeg_finish_compress(&ci);
    jpeg_destroy_compress(&ci);
    free(rgb);
    static bool timed;
    if (!timed) {
        LOG("preview: output %d: %dx%d in %.1f ms", o->n, tw, th, (clock_us(CLOCK_MONOTONIC) - t0) / 1000.0);
        timed = true;
    }

    snprintf(path, sizeof path, RUN_DIR "/out%d.jpg", o->n);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (f) {
        fwrite(out, 1, out_len, f);
        fclose(f);
        rename(tmp, path);
    }
    free(out);
}

/* /run/pindi-ctl/identify (written by the web UI): first line the output number (0 = all), then the
 * text to show. Shown for 15 s after the file was written. */
static void identify_poll(const char *ip)
{
    struct stat st;
    char buf[sizeof outs[0].ident + 16] = "";
    int which = -1;
    if (!stat(CTL_DIR "/identify", &st) && time(NULL) - st.st_mtime < 15) {
        FILE *f = fopen(CTL_DIR "/identify", "r");
        if (f) {
            size_t len = fread(buf, 1, sizeof buf - 1, f);
            buf[len] = 0;
            fclose(f);
            which = atoi(buf);
        }
    }
    const char *text = strchr(buf, '\n');
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        bool on = which == 0 || which == o->n;
        char want[sizeof o->ident];
        snprintf(want, sizeof want, "%s", on && text ? text + 1 : "");
        if (on == o->identify && !strcmp(want, o->ident))
            continue;
        pthread_mutex_lock(&o->lock);
        o->identify = on;
        if (!on)
            o->restore_video = true;
        pthread_mutex_unlock(&o->lock);
        snprintf(o->ident, sizeof o->ident, "%s", want);
        LOG("display: output %d: identify %s", o->n, on ? "on" : "off");
        splash_update_text(o, ip, true);
        wake();
    }
}

/* Low priority: sampling write-combined buffers is slow and must not delay page flips. */
static void *thumb_thread(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)gettid(), 15);
    while (running) {
        for (int i = 0; i < 20 && running; i++)
            usleep(100000);
        for (int i = 0; i < nout && running; i++)
            thumb_publish(&outs[i]);
    }
    return NULL;
}

/* ------------------------------------------------------------------ main */

static bool load_ndi(void)
{
    /* libndi is large; it is loaded only after the splash so it doesn't delay it. */
    /* The NDI Advanced SDK's library is libndi_advanced.so.6 (its soname). */
    void *lib = dlopen(NDILIB_LIBRARY_NAME, RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        lib = dlopen("libndi_advanced.so.6", RTLD_NOW | RTLD_LOCAL);
    const NDIlib_v6 *(*ndi_load)(void) = lib ? (const NDIlib_v6 *(*)(void))dlsym(lib, "NDIlib_v6_load") : NULL;
    ndi = ndi_load ? ndi_load() : NULL;
    if (!ndi) {
        LOG("ndi: cannot load %s: %s - splash only", NDILIB_LIBRARY_NAME, lib ? "no NDIlib_v6_load" : dlerror());
        return false;
    }
    if (!ndi->initialize()) {
        LOG("ndi: NDIlib_initialize failed (unsupported CPU?) - splash only");
        return false;
    }
    /* The standard SDK decodes only Full NDI (SpeedHQ); NDI|HX needs libndihx.so, which it does not
       ship. Without it, software senders fall back to SpeedHQ and HX-only cameras show no picture.
       The Advanced SDK decodes HX with FFmpeg's libavcodec.so.61 instead. */
    void *hx = dlopen("libndihx.so", RTLD_LAZY | RTLD_LOCAL);
    void *adv = hx ? NULL : dlopen("libndi_advanced.so.6", RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    if (adv) {
        dlclose(adv);
        hx = dlopen("libavcodec.so.61", RTLD_LAZY | RTLD_LOCAL);
    }
    if (hx)
        dlclose(hx);
    hx_decode = hx != NULL;
    if (hx_decode)
        ndi_request_keyframe = (void (*)(NDIlib_recv_instance_t))dlsym(lib, "NDIlib_recv_request_keyframe");
    hwdec_find(); /* for NDI|HX and H.264 RTP */
    char buf[256];
    snprintf(buf, sizeof buf, "version=%s\nhx_receive=%d\n", ndi->version ? ndi->version() : "", hx != NULL);
    write_file_atomic(RUN_DIR "/ndi", buf);
    LOG("ndi: %s, NDI|HX decoding %s", ndi->version ? ndi->version() : "?", hx ? "available" : "not available");
    return true;
}

static void start_receivers(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        /* An output with a mixer role is fed by the mixer's threads (mix_start), not a receiver of its own. */
        if (!o->mix_role && !o->thr_started && !pthread_create(&o->thr, NULL, receiver, o))
            o->thr_started = true;
        if (!*o->ov_target || o->disabled || o->ov_thr_started)
            continue;
        if (!o->ov_plane)
            ov_status(o, "off: no free display plane for it", "", "");
        else if (!pthread_create(&o->ov_thr, NULL, ov_thread, o))
            o->ov_thr_started = true;
    }
    mix_start();
}

/* HDMI-CEC device of this output's port (cec0 = HDMI-A-1, cec1 = HDMI-A-2). */
static void cec_dev(const struct output *o, char *dev, size_t n)
{
    int port = 1;
    sscanf(o->conn_name, "HDMI-A-%d", &port);
    snprintf(dev, n, "/dev/cec%d", port > 0 ? port - 1 : 0);
}

enum { CEC_TX_WAKE = 1, CEC_TX_STANDBY = 2 };

/* HDMI-CEC to the TV on this output's port, in the background: cec-ctl first claims a playback-device address,
 * then sends the command. With the remote control on, its thread owns the device and sends it (tx). */
static void cec_send(struct output *o, const char *cmd, int tx)
{
    if (!o->cec)
        return;
    if (o->cec_remote) {
        LOG("cec: output %d: %s", o->n, cmd);
        __atomic_store_n(&o->cec_tx, tx, __ATOMIC_RELAXED);
        return;
    }
    char dev[32], line[256];
    cec_dev(o, dev, sizeof dev);
    if (access(dev, F_OK)) {
        LOG("cec: output %d: %s not present", o->n, dev);
        return;
    }
    snprintf(line, sizeof line, "cec-ctl -d %s --playback -o PiNDI >/dev/null 2>&1; cec-ctl -d %s --to 0 %s "
             ">/dev/null 2>&1", dev, dev, cmd);
    LOG("cec: output %d: %s", o->n, cmd);
    if (fork() == 0) {
        execl("/bin/sh", "sh", "-c", line, (char *)NULL);
        _exit(1);
    }
}

/* ------------------------------------------------------------------ remote control over HDMI-CEC
 *
 * Experimental, per output (PINDI_OUT<n>_CEC_REMOTE=1). A thread claims a playback-device address on the
 * output's CEC device once, answers what TVs ask a playback device before they pass it the remote's buttons
 * (name, power status, menu status, active source), and runs the action each button is mapped to in
 * CEC_REMOTE_FILE, one line per mapping, tab separated:
 *   <output> key <UI command code, hex> <source|next|previous|home|blank|splash> [<stream> <source IP>]
 *   <output> channel <stream> <source IP>     (Next / Previous go through these; none: the visible sources)
 * The last button received is in /run/pindi/out<n>.cec (seq counts them), for the web UI's Learn. */

enum { RC_SOURCE = 1, RC_NEXT, RC_PREVIOUS, RC_HOME, RC_BLANK, RC_SPLASH };
#define RC_MAX_KEYS 128
#define RC_MAX_CHANNELS 64

struct rc_entry { int code, action; char stream[160], ip[64]; };
struct rc_map {
    struct rc_entry keys[RC_MAX_KEYS], ch[RC_MAX_CHANNELS];
    int nkeys, nch;
    uint64_t stamp; /* the file's modification time when read (1 = not read yet, 0 = no file) */
};

struct rc_state {
    int fd;
    int la;            /* our logical address, -1 = not configured */
    uint16_t pa;       /* our physical address (0xffff = none: no TV connected) */
    bool active;       /* we are the TV's active source (what it sends the remote's buttons to) */
    int last_ui;       /* button held: the TV repeats its press */
    bool released;
    uint64_t last_ms;
    unsigned seq;      /* buttons received */
    int key;           /* the last one, -1 = none yet */
    char state[160], shown[320];
};

static const char *rc_action_name(int a)
{
    static const char *names[] = { "", "source", "next", "previous", "home", "blank", "splash" };
    return a > 0 && a <= RC_SPLASH ? names[a] : "";
}

/* CEC thread: (re)read the mappings for output o if the file changed. */
static void rc_load(const struct output *o, struct rc_map *m)
{
    struct stat st;
    uint64_t stamp = stat(CEC_REMOTE_FILE, &st) ? 0 :
                     (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    if (stamp == m->stamp)
        return;
    m->stamp = stamp;
    m->nkeys = m->nch = 0;
    FILE *f = stamp ? fopen(CEC_REMOTE_FILE, "r") : NULL;
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *field[6] = { 0 }, *p = line;
        int nf = 0;
        while (nf < 6 && p)
            field[nf++] = strsep(&p, "\t");
        if (nf < 3 || line[0] == '#' || atoi(field[0]) != o->n)
            continue;
        if (!strcmp(field[1], "key") && nf >= 4 && m->nkeys < RC_MAX_KEYS) {
            struct rc_entry *e = &m->keys[m->nkeys];
            memset(e, 0, sizeof *e);
            e->code = (int)strtol(field[2], NULL, 16) & 0xff;
            for (int a = RC_SOURCE; a <= RC_SPLASH; a++)
                if (!strcmp(field[3], rc_action_name(a)))
                    e->action = a;
            snprintf(e->stream, sizeof e->stream, "%s", nf > 4 ? field[4] : "");
            snprintf(e->ip, sizeof e->ip, "%s", nf > 5 ? field[5] : "");
            if (e->action && (e->action != RC_SOURCE || *e->stream))
                m->nkeys++;
        } else if (!strcmp(field[1], "channel") && *field[2] && m->nch < RC_MAX_CHANNELS) {
            struct rc_entry *e = &m->ch[m->nch++];
            memset(e, 0, sizeof *e);
            snprintf(e->stream, sizeof e->stream, "%s", field[2]);
            snprintf(e->ip, sizeof e->ip, "%s", nf > 3 ? field[3] : "");
        }
    }
    if (f)
        fclose(f);
    LOG("cec: output %d: %d button%s mapped, %d channel%s%s", o->n, m->nkeys, m->nkeys == 1 ? "" : "s", m->nch,
        m->nch == 1 ? "" : "s", m->nch ? "" : " (Next / Previous: the visible sources)");
}

/* CEC thread: /run/pindi/out<n>.cec for the web UI, when it changed. */
static void rc_publish(struct output *o, struct rc_state *r)
{
    char buf[320], path[64];
    pthread_mutex_lock(&o->lock);
    int hold = o->hold;
    pthread_mutex_unlock(&o->lock);
    char key[8] = ""; /* "" = no button yet */
    if (r->key >= 0)
        snprintf(key, sizeof key, "%02x", (unsigned)r->key & 0xffu); /* a CEC key code is one byte */
    snprintf(buf, sizeof buf, "state=%s\nseq=%u\nkey=%s\nhold=%s\n", r->state, r->seq, key,
             hold == HOLD_BLANK ? "blank" : hold == HOLD_SPLASH ? "splash" : "");
    if (!strcmp(buf, r->shown))
        return;
    snprintf(r->shown, sizeof r->shown, "%s", buf);
    snprintf(path, sizeof path, RUN_DIR "/out%d.cec", o->n);
    write_file_atomic(path, buf);
}

static void rc_state_set(struct output *o, struct rc_state *r, const char *state)
{
    if (strcmp(r->state, state))
        LOG("cec: output %d: %s", o->n, state);
    snprintf(r->state, sizeof r->state, "%s", state);
    rc_publish(o, r);
}

static void cec_tx_msg(struct rc_state *r, int to, const uint8_t *data, int len)
{
    if (r->la < 0 || len < 1 || len > 15)
        return;
    struct cec_msg m;
    memset(&m, 0, sizeof m);
    m.len = 1 + (uint32_t)len;
    m.msg[0] = (uint8_t)(r->la << 4 | (to & 0xf));
    memcpy(m.msg + 1, data, (size_t)len);
    ioctl(r->fd, CEC_TRANSMIT, &m); /* non-blocking: the result comes back through CEC_RECEIVE (ignored) */
}

/* Tell everyone we are the source to show (the TV then sends us the remote's buttons). */
static void cec_announce(struct rc_state *r)
{
    uint8_t d[] = { CEC_MSG_ACTIVE_SOURCE, (uint8_t)(r->pa >> 8), (uint8_t)r->pa };
    cec_tx_msg(r, CEC_LOG_ADDR_BROADCAST, d, sizeof d);
    r->active = true;
}

/* Ask the receiver thread for a switch (the remote's Blank or Splash ends with it). */
static void rc_request(struct output *o, const char *stream, const char *ip, const char *backup)
{
    pthread_mutex_lock(&o->lock);
    snprintf(o->rc_stream, sizeof o->rc_stream, "%s", stream);
    snprintf(o->rc_ip, sizeof o->rc_ip, "%s", ip);
    snprintf(o->rc_backup, sizeof o->rc_backup, "%s", backup);
    o->rc_pending = true;
    if (o->hold) {
        __atomic_store_n(&o->hold, HOLD_NONE, __ATOMIC_RELAXED);
        o->restore_video = true;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
}

static int rc_entry_cmp(const void *a, const void *b)
{
    return strcasecmp(((const struct rc_entry *)a)->stream, ((const struct rc_entry *)b)->stream);
}

/* Next (dir 1) or previous (-1): through the channel list, else the visible NDI sources by name. */
static void rc_step(struct output *o, const struct rc_map *m, int dir)
{
    static struct rc_entry vis[RC_MAX_CHANNELS]; /* the CEC threads take turns (rc_step_mu) */
    static pthread_mutex_t rc_step_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&rc_step_mu);
    const struct rc_entry *list = m->ch;
    int n = m->nch;
    if (!n) {
        FILE *f = fopen(RUN_DIR "/sources", "r");
        char line[512];
        while (f && n < RC_MAX_CHANNELS && fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *url = strchr(line, '\t');
            if (url)
                *url++ = 0;
            size_t len;
            const char *st = stream_part(line, &len);
            if (!len)
                continue;
            struct rc_entry *e = &vis[n++];
            memset(e, 0, sizeof *e);
            snprintf(e->stream, sizeof e->stream, "%.*s", (int)len, st);
            if (url) /* "192.168.1.5:5961": the host */
                snprintf(e->ip, sizeof e->ip, "%.*s", (int)strcspn(url, ":"), url);
        }
        if (f)
            fclose(f);
        qsort(vis, (size_t)n, sizeof vis[0], rc_entry_cmp);
        /* The host only where two senders have a stream of the same name: a source IP restarts discovery. */
        for (int i = 0; i < n; i++)
            if ((i == 0 || strcasecmp(vis[i - 1].stream, vis[i].stream)) &&
                (i == n - 1 || strcasecmp(vis[i + 1].stream, vis[i].stream)))
                vis[i].ip[0] = 0;
        list = vis;
    }
    if (!n) {
        pthread_mutex_unlock(&rc_step_mu);
        LOG("cec: output %d: %s: no sources to choose from", o->n, dir > 0 ? "next" : "previous");
        return;
    }
    char cur[160], cur_ip[64], backup[160];
    pthread_mutex_lock(&o->lock);
    snprintf(cur, sizeof cur, "%s", o->cur_stream);
    snprintf(cur_ip, sizeof cur_ip, "%s", o->cur_ip);
    snprintf(backup, sizeof backup, "%s", o->home_backup);
    pthread_mutex_unlock(&o->lock);
    int at = -1;
    for (int i = 0; i < n && at < 0; i++)
        if (!strcasecmp(list[i].stream, cur) && (!*list[i].ip || !*cur_ip || !strcmp(list[i].ip, cur_ip)))
            at = i;
    int to = at < 0 ? (dir > 0 ? 0 : n - 1) : (at + dir + n) % n;
    struct rc_entry pick = list[to];
    pthread_mutex_unlock(&rc_step_mu);
    rc_request(o, pick.stream, pick.ip, backup);
}

static void rc_action(struct output *o, const struct rc_map *m, const struct rc_entry *e)
{
    switch (e->action) {
    case RC_BLANK:
    case RC_SPLASH: {
        int want = e->action == RC_BLANK ? HOLD_BLANK : HOLD_SPLASH;
        pthread_mutex_lock(&o->lock);
        bool off = o->hold == want; /* pressed again: the picture back */
        __atomic_store_n(&o->hold, off ? HOLD_NONE : want, __ATOMIC_RELAXED);
        if (off)
            o->restore_video = true;
        pthread_mutex_unlock(&o->lock);
        LOG("cec: output %d: %s %s", o->n, rc_action_name(e->action), off ? "off" : "on");
        wake();
        break;
    }
    case RC_HOME: {
        char st[160], ip[64], bk[160];
        pthread_mutex_lock(&o->lock);
        snprintf(st, sizeof st, "%s", o->home_stream);
        snprintf(ip, sizeof ip, "%s", o->home_ip);
        snprintf(bk, sizeof bk, "%s", o->home_backup);
        pthread_mutex_unlock(&o->lock);
        rc_request(o, st, ip, bk);
        break;
    }
    case RC_SOURCE: {
        char bk[160];
        pthread_mutex_lock(&o->lock);
        snprintf(bk, sizeof bk, "%s", o->home_backup);
        pthread_mutex_unlock(&o->lock);
        rc_request(o, e->stream, e->ip, bk);
        break;
    }
    case RC_NEXT:
    case RC_PREVIOUS:
        rc_step(o, m, e->action == RC_NEXT ? 1 : -1);
        break;
    }
}

/* A button: once per press (a held button repeats its press until released). */
static void rc_press(struct output *o, struct rc_state *r, const struct rc_map *m, int ui)
{
    uint64_t now = now_ms();
    bool repeat = ui == r->last_ui && !r->released && now - r->last_ms < 800;
    r->last_ui = ui;
    r->released = false;
    r->last_ms = now;
    if (repeat)
        return;
    r->seq++;
    r->key = ui;
    const struct rc_entry *e = NULL;
    for (int i = 0; i < m->nkeys && !e; i++)
        if (m->keys[i].code == ui)
            e = &m->keys[i];
    LOG("cec: output %d: button 0x%02x%s%s", o->n, ui, e ? ": " : " (not mapped)", e ? rc_action_name(e->action) : "");
    if (e)
        rc_action(o, m, e);
    rc_publish(o, r);
}

/* A message for us (or broadcast) from the TV or another device. */
static void rc_receive(struct output *o, struct rc_state *r, const struct rc_map *m, const struct cec_msg *msg)
{
    if (msg->len < 2 || r->la < 0)
        return;
    int from = msg->msg[0] >> 4, to = msg->msg[0] & 0xf, op = msg->msg[1];
    bool bcast = to == CEC_LOG_ADDR_BROADCAST;
    uint16_t a2 = msg->len >= 4 ? (uint16_t)(msg->msg[2] << 8 | msg->msg[3]) : 0xffff;
    switch (op) {
    case CEC_MSG_USER_CONTROL_PRESSED:
        if (msg->len >= 3)
            rc_press(o, r, m, msg->msg[2]);
        break;
    case CEC_MSG_USER_CONTROL_RELEASED:
        r->released = true;
        break;
    case CEC_MSG_GIVE_OSD_NAME:
        if (!bcast) {
            uint8_t d[] = { CEC_MSG_SET_OSD_NAME, 'P', 'i', 'N', 'D', 'I' };
            cec_tx_msg(r, from, d, sizeof d);
        }
        break;
    case CEC_MSG_GIVE_DEVICE_POWER_STATUS:
        if (!bcast) {
            uint8_t d[] = { CEC_MSG_REPORT_POWER_STATUS, CEC_OP_POWER_STATUS_ON };
            cec_tx_msg(r, from, d, sizeof d);
        }
        break;
    case CEC_MSG_MENU_REQUEST: /* some TVs pass the buttons on only to a device whose menu is "activated" */
        if (!bcast) {
            uint8_t d[] = { CEC_MSG_MENU_STATUS, CEC_OP_MENU_STATE_ACTIVATED };
            cec_tx_msg(r, from, d, sizeof d);
        }
        break;
    case CEC_MSG_REQUEST_ACTIVE_SOURCE:
        if (r->active)
            cec_announce(r);
        break;
    case CEC_MSG_SET_STREAM_PATH: /* the TV switched to our input (or another one) */
    case CEC_MSG_ROUTING_INFORMATION:
        if (a2 == r->pa)
            cec_announce(r);
        else if (a2 != 0xffff)
            r->active = false;
        break;
    case CEC_MSG_ROUTING_CHANGE: {
        uint16_t to_pa = msg->len >= 6 ? (uint16_t)(msg->msg[4] << 8 | msg->msg[5]) : 0xffff;
        if (to_pa == r->pa)
            cec_announce(r);
        else if (to_pa != 0xffff)
            r->active = false;
        break;
    }
    case CEC_MSG_ACTIVE_SOURCE:
        if (a2 != r->pa)
            r->active = false;
        break;
    case CEC_MSG_FEATURE_ABORT:
    case CEC_MSG_STANDBY:
    case CEC_MSG_INACTIVE_SOURCE:
    case CEC_MSG_REPORT_PHYSICAL_ADDR:
    case CEC_MSG_DEVICE_VENDOR_ID:
    case CEC_MSG_REPORT_POWER_STATUS:
    case CEC_MSG_SET_OSD_NAME:
    case CEC_MSG_CEC_VERSION:
        break;
    default:
        if (!bcast) { /* what a playback device need not do: say so, as the standard asks */
            uint8_t d[] = { CEC_MSG_FEATURE_ABORT, (uint8_t)op, CEC_OP_ABORT_UNRECOGNIZED_OP };
            cec_tx_msg(r, from, d, sizeof d);
        }
    }
}

/* Claim a playback-device address named PiNDI, unless the device already has exactly that (cec-ctl). */
static bool cec_configure(int fd)
{
    struct cec_log_addrs la;
    memset(&la, 0, sizeof la);
    if (!ioctl(fd, CEC_ADAP_G_LOG_ADDRS, &la) && la.num_log_addrs == 1 &&
        la.log_addr_type[0] == CEC_LOG_ADDR_TYPE_PLAYBACK && !strcmp(la.osd_name, "PiNDI"))
        return true;
    memset(&la, 0, sizeof la);
    ioctl(fd, CEC_ADAP_S_LOG_ADDRS, &la); /* clear first: the kernel refuses to change a configured one */
    la.cec_version = CEC_OP_CEC_VERSION_1_4;
    la.vendor_id = CEC_VENDOR_ID_NONE;
    la.num_log_addrs = 1;
    la.flags = CEC_LOG_ADDRS_FL_ALLOW_UNREG_FALLBACK;
    snprintf(la.osd_name, sizeof la.osd_name, "PiNDI");
    la.log_addr_type[0] = CEC_LOG_ADDR_TYPE_PLAYBACK;
    la.primary_device_type[0] = CEC_OP_PRIM_DEVTYPE_PLAYBACK;
    la.all_device_types[0] = CEC_OP_ALL_DEVTYPE_PLAYBACK;
    return !ioctl(fd, CEC_ADAP_S_LOG_ADDRS, &la);
}

static void *cec_thread(void *arg)
{
    struct output *o = arg;
    struct rc_map *m = calloc(1, sizeof *m);
    struct rc_state r = { .fd = -1, .la = -1, .pa = 0xffff, .last_ui = -1, .key = -1 };
    if (!m)
        return NULL;
    m->stamp = 1;
    char dev[32], text[160];
    cec_dev(o, dev, sizeof dev);
    while (running) {
        rc_load(o, m);
        r.fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        uint32_t mode = CEC_MODE_INITIATOR | CEC_MODE_FOLLOWER;
        struct cec_caps caps;
        memset(&caps, 0, sizeof caps);
        if (r.fd < 0 || ioctl(r.fd, CEC_ADAP_G_CAPS, &caps) || !(caps.capabilities & CEC_CAP_LOG_ADDRS) ||
            ioctl(r.fd, CEC_S_MODE, &mode) || !cec_configure(r.fd)) {
            snprintf(text, sizeof text, "no HDMI-CEC on %s (%s)", dev, r.fd < 0 ? strerror(errno) : "cannot use it");
            rc_state_set(o, &r, text);
            if (r.fd >= 0)
                close(r.fd);
            r.fd = -1;
            for (int i = 0; i < 50 && running; i++)
                usleep(100000);
            continue;
        }
        while (running) {
            struct pollfd pfd = { .fd = r.fd, .events = POLLIN | POLLPRI };
            int n = poll(&pfd, 1, 250);
            rc_load(o, m);
            if (n > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                break; /* device gone */
            struct cec_event ev;
            while (n > 0 && (pfd.revents & POLLPRI) && !ioctl(r.fd, CEC_DQEVENT, &ev)) {
                if (ev.event != CEC_EVENT_STATE_CHANGE)
                    continue;
                int la = ev.state_change.log_addr_mask ? __builtin_ctz(ev.state_change.log_addr_mask) : -1;
                bool was = r.la >= 0;
                r.la = la;
                r.pa = ev.state_change.phys_addr;
                if (la >= 0) {
                    snprintf(text, sizeof text, "ready, physical address %x.%x.%x.%x%s", r.pa >> 12, r.pa >> 8 & 0xf,
                             r.pa >> 4 & 0xf, r.pa & 0xf, la == CEC_LOG_ADDR_UNREGISTERED ?
                             " (no playback-device address left: the TV may not send buttons)" : "");
                    rc_state_set(o, &r, text);
                    if (!was)
                        cec_announce(&r); /* many TVs send the buttons to the active source only */
                } else {
                    r.active = false;
                    rc_state_set(o, &r, r.pa == CEC_PHYS_ADDR_INVALID ? "waiting for the TV (no HDMI-CEC connection)"
                                                                       : "claiming an address");
                }
            }
            struct cec_msg msg;
            while (n > 0 && (pfd.revents & POLLIN)) {
                memset(&msg, 0, sizeof msg);
                if (ioctl(r.fd, CEC_RECEIVE, &msg))
                    break;
                if (!msg.sequence) /* not the result of one of our own transmits */
                    rc_receive(o, &r, m, &msg);
            }
            int tx = __atomic_exchange_n(&o->cec_tx, 0, __ATOMIC_RELAXED);
            if (tx == CEC_TX_STANDBY) {
                uint8_t d[] = { CEC_MSG_STANDBY };
                cec_tx_msg(&r, CEC_LOG_ADDR_TV, d, sizeof d);
            } else if (tx == CEC_TX_WAKE) {
                uint8_t d[] = { CEC_MSG_IMAGE_VIEW_ON };
                cec_tx_msg(&r, CEC_LOG_ADDR_TV, d, sizeof d);
                cec_announce(&r);
            }
            rc_publish(o, &r); /* a hold ended by a switch from the web UI, ... */
        }
        close(r.fd);
        r.fd = -1;
        r.la = -1;
        r.active = false;
    }
    free(m);
    return NULL;
}

static void cec_start(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->cec_remote && !o->disabled && !o->cec_thr_started &&
            !pthread_create(&o->cec_thr, NULL, cec_thread, o))
            o->cec_thr_started = true;
    }
}

/* Display standby: signal off after standby_min minutes of splash; back on when the receiver
 * sees our stream (wake_request) or for Identify. */
static void standby_service(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    bool wake_req = o->wake_request || o->identify;
    o->wake_request = false;
    pthread_mutex_unlock(&o->lock);
    if (o->standby) {
        if (wake_req) {
            LOG("display: output %d: waking up from standby", o->n);
            cec_send(o, "--image-view-on", CEC_TX_WAKE);
            o->standby = false;
            o->enable_retry_at = 0;
            if (!output_enable(o))
                o->enable_retry_at = now_ms() + 5000;
        }
        return;
    }
    pthread_mutex_lock(&o->lock);
    bool held = o->hold != HOLD_NONE; /* the remote's Blank or Splash was chosen: not "no video" */
    pthread_mutex_unlock(&o->lock);
    if (o->active && o->standby_min > 0 && o->splash_since && !o->identify && !held && o->pending == P_NONE &&
        now_ms() - o->splash_since > (uint64_t)o->standby_min * 60000) {
        LOG("display: output %d: no video for %d min, display off (standby)", o->n, o->standby_min);
        cec_send(o, "--standby", CEC_TX_STANDBY);
        output_disable(o);
        o->standby = true;
        pthread_mutex_lock(&o->lock);
        o->wake_request = false;
        pthread_mutex_unlock(&o->lock);
    }
}

/* Called about once a second: follows HDMI hotplug on every output. */
static void hotplug_poll(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->pending != P_NONE || o->disabled)
            continue;
        drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, o->conn_id);
        bool connected = c && c->connection == DRM_MODE_CONNECTED;
        drmModeFreeConnector(c);
        if (connected && !o->active && !o->standby) {
            /* A monitor that can't be set up (bad EDID, unsupported mode): retry every 5 s, not every second. */
            if (now_ms() >= o->enable_retry_at && !output_enable(o))
                o->enable_retry_at = now_ms() + 5000;
        } else if (!connected && o->active) {
            LOG("display: output %d: monitor disconnected", o->n);
            output_disable(o);
        } else if (!connected && o->standby) {
            o->standby = false; /* unplugged while asleep: a new monitor starts normally */
        }
        standby_service(o);
    }
    outputs_publish();
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* auto-reap modprobe */

    start_ms = now_ms();
    read_serial(serial, sizeof serial);
    mkdir(RUN_DIR, 0755);
    if (pipe2(wake_pipe, O_CLOEXEC | O_NONBLOCK)) {
        LOG("pipe: %s", strerror(errno));
        return 1;
    }

    /* Splash first - everything else can wait. (pindi.service loads the display drivers early,
     * as root: the player itself runs unprivileged.) */
    if (load_jpeg(cfg("PINDI_SPLASH", "/usr/share/pindi/splash.jpg"), &splash_img))
        trim_edges(&splash_img, image_bg(&splash_img));
    splash_info = strcmp(cfg("PINDI_SPLASH_INFO", "1"), "0") != 0;
    font_ok = !FT_Init_FreeType(&ft) &&
              !FT_New_Face(ft, cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), 0, &face);
    if (!font_ok)
        LOG("text: font not available, splash will have no text");

    while (running && drm_fd < 0 && now_ms() - start_ms < 30000) {
        if (!display_open(now_ms() - start_ms > 10000))
            usleep(50000);
    }
    if (drm_fd >= 0) {
        discover_outputs();
        for (int i = 0; i < nout; i++) {
            configure_output(&outs[i]);
            if (outs[i].disabled) {
                output_off(&outs[i]);
                continue;
            }
            drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, outs[i].conn_id);
            if (c && c->connection == DRM_MODE_CONNECTED)
                output_enable(&outs[i]);
            drmModeFreeConnector(c);
        }
        configure_mixer(); /* after every output is configured: it sets the roles */
        outputs_publish();
        LOG("splash up after %llu ms (%d output%s)", (unsigned long long)(now_ms() - start_ms), nout,
            nout == 1 ? "" : "s");
    } else {
        LOG("display: no KMS device found");
    }

    pthread_t thumb_thr;
    bool thumb_ok = !pthread_create(&thumb_thr, NULL, thumb_thread, NULL);
    bool ndi_ok = load_ndi();
    if (ndi_ok)
        start_receivers();
    cec_start();

    drmEventContext ev = { .version = 4, .page_flip_handler2 = on_flip, .sequence_handler = on_vblank };
    uint64_t last_poll = now_ms(), last_ip = 0;
    char ip[64] = "";

    while (running) {
        struct pollfd pfd[2] = { { .fd = wake_pipe[0], .events = POLLIN }, { .fd = drm_fd, .events = POLLIN } };
        int n = poll(pfd, drm_fd >= 0 ? 2 : 1, 200);
        if (n > 0 && (pfd[0].revents & POLLIN)) {
            char drain[64];
            while (read(wake_pipe[0], drain, sizeof drain) > 0) { }
        }
        if (n > 0 && drm_fd >= 0 && (pfd[1].revents & POLLIN))
            drmHandleEvent(drm_fd, &ev);

        for (int i = 0; i < nout; i++)
            output_service(&outs[i]);

        uint64_t now = now_ms();
        for (int i = 0; i < nout; i++)
            latency_publish(&outs[i], now);
        if (drm_fd < 0 && now - last_poll >= 1000) {
            /* Display driver appeared late: set up now. */
            last_poll = now;
            if (display_open(true)) {
                discover_outputs();
                for (int i = 0; i < nout; i++)
                    configure_output(&outs[i]);
                configure_mixer();
                if (ndi_ok)
                    start_receivers();
                cec_start();
            }
        }
        if (drm_fd >= 0 && now - last_poll >= 1000) {
            last_poll = now;
            hotplug_poll();
        }
        if (now - last_ip >= 1000) {
            last_ip = now;
            read_ip(ip, sizeof ip);
            identify_poll(ip);
        }
        for (int i = 0; i < nout; i++)
            splash_update_text(&outs[i], ip, false); /* only redraws on a change */
    }

    LOG("shutting down");
    for (int i = 0; i < nout; i++) {
        if (outs[i].thr_started)
            pthread_join(outs[i].thr, NULL);
        if (outs[i].ov_thr_started)
            pthread_join(outs[i].ov_thr, NULL);
    }
    if (mix.av_started)
        pthread_join(mix.av_thr, NULL);
    if (mix.mv_started)
        pthread_join(mix.mv_thr, NULL);
    if (mix.deck_started)
        pthread_join(mix.deck_thr, NULL);
    for (int i = 0; i < 3; i++)
        ndi_out_stop(&mix.ndi[i]);
    if (thumb_ok)
        pthread_join(thumb_thr, NULL);
    for (int i = 0; i < nout; i++)
        if (outs[i].cec_thr_started)
            pthread_join(outs[i].cec_thr, NULL);
    if (ndi_ok)
        ndi->destroy();
    for (int i = 0; i < nout; i++)
        if (outs[i].active)
            output_disable(&outs[i]);
    if (drm_fd >= 0)
        close(drm_fd);
    return 0;
}
