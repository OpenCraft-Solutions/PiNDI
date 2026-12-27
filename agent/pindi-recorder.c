/*
 * pindi-recorder - PiNDI recording of this device's own inputs to a USB drive.
 *
 * Started when a USB drive is mounted at /media/pindi (pindi-usb@.service, from a udev rule), stopped when
 * the drive goes away. Each input that pindi-sender captures (PINDI_IN<n>_ENABLED=1) is recorded unless
 * PINDI_IN<n>_RECORD=0:
 *   pictures and sound from pindi-sender's shared memory (/run/pindi/in<n>.local, as pindi-player shows an
 *   input of this device) -> the Pi 3/4 hardware H.264 encoder -> an MPEG transport stream file
 *   /media/pindi/PiNDI/<YYYY-MM-DD_HH-MM-SS>_<input name>.ts
 * The audio is 48 kHz stereo PCM as SMPTE 302M (as over SRT): VLC and ffmpeg play it.
 *
 * Made to be switched off by pulling the plug: the file is synced to the drive every second, so a power
 * cut loses at most the last second, and a transport stream that ends anywhere still plays up to there.
 * A new file starts every 30 minutes (and before 3.5 GB, the FAT32 limit is 4 GB), when the picture comes
 * back after the HDMI source was unplugged, and when the capture mode changes.
 *
 * Settings (/etc/default/pindi): PINDI_REC=0 records nothing; PINDI_REC_KBPS the video bit rate (default
 * about 10 Mbit/s at 1080p30). Status for the web UI: /run/pindi/rec.status (the drive) and
 * /run/pindi/in<n>.rec (each input). When the drive is nearly full (256 MB left) recording stops.
 *
 * For testing: PINDI_RUN_DIR (default /run/pindi) and PINDI_REC_MOUNT (default /media/pindi).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <linux/videodev2.h>

#define LOG(...) do { printf(__VA_ARGS__); putchar('\n'); } while (0)
#define MAX_IN 8
#define AUDIO_RATE 48000
#define SEGMENT_MS (30 * 60 * 1000ULL)  /* a new file every 30 minutes */
#define SEGMENT_BYTES (3500ULL << 20)   /* and before 3.5 GB: FAT32 files end at 4 GB */
#define RESERVE_BYTES (256ULL << 20)    /* stop with this much left on the drive */
#define SYNC_MS 1000                    /* the file is synced to the drive this often */
#define QUEUE_BYTES (16u << 20)         /* per input: about 13 s at 10 Mbit/s for a slow drive to catch up */
#define NO_SIGNAL_MS 3000               /* no picture for this long: the file is closed */
#define FILLER_MS 500                   /* frames further apart than this are the sender's "no signal" black */
#define ENC_IN 4
#define ENC_OUT 4

static volatile sig_atomic_t running = 1;
static void on_signal(int sig) { (void)sig; running = 0; }
static char serial[64];
static char run_dir[128] = "/run/pindi", mount_dir[128] = "/media/pindi", rec_dir[160];
static char enc_dev[32]; /* "" = no hardware H.264 encoder (Pi 5) */
static int rec_kbps;     /* PINDI_REC_KBPS, 0 = automatic */

/* Set when the drive is full or can't be written: every input stops (until the next start). */
static pthread_mutex_t drive_mu = PTHREAD_MUTEX_INITIALIZER;
static char drive_stop[192];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static int64_t now_100ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 10000000 + ts.tv_nsec / 100;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do
        r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r;
}

static void read_serial(void)
{
    FILE *f = fopen("/sys/firmware/devicetree/base/serial-number", "rb");
    size_t len = f ? fread(serial, 1, sizeof serial - 1, f) : 0, j = 0;
    if (f)
        fclose(f);
    for (size_t i = 0; i < len; i++)
        if (isalnum((unsigned char)serial[i]))
            serial[j++] = serial[i];
    serial[j] = 0;
    if (!serial[0] && (f = fopen("/etc/pindi/serial", "r"))) { /* a PC: made by install.sh */
        if (fscanf(f, "%63s", serial) != 1)
            serial[0] = 0;
        fclose(f);
    }
    if (!serial[0])
        snprintf(serial, sizeof serial, "unknown");
}

static const char *icfg(int n, const char *key, const char *def)
{
    char k[64];
    snprintf(k, sizeof k, "PINDI_IN%d_%s", n, key);
    const char *v = getenv(k);
    return (v && *v) ? v : def;
}

static void write_file_atomic(const char *path, const char *data)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fputs(data, f);
    if (fclose(f))
        unlink(tmp);
    else
        rename(tmp, path);
}

static void set_drive_stop(const char *why)
{
    pthread_mutex_lock(&drive_mu);
    if (!*drive_stop) {
        snprintf(drive_stop, sizeof drive_stop, "%s", why);
        LOG("recording stopped: %s", why);
    }
    pthread_mutex_unlock(&drive_mu);
}

static bool drive_stopped(char *why, size_t n)
{
    pthread_mutex_lock(&drive_mu);
    bool s = *drive_stop;
    if (s && why)
        snprintf(why, n, "%s", drive_stop);
    pthread_mutex_unlock(&drive_mu);
    return s;
}

/* ------------------------------------------------------------------ pindi-sender's shared memory */

/* Keep in sync with sender/local_feed.[ch]. Frames: LOCAL_SLOTS slots of slot_size bytes from LOCAL_DATA, planar
 * Y, U, V. A slot's slot_seq is 0 while it is being written. */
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

/* ------------------------------------------------------------------ hardware H.264 encoder */

/* The Pi 3/4 encoder (bcm2835-codec, a V4L2 memory-to-memory device), fed planar 4:2:0: the sender's
 * pictures are 4:2:0 already (most MJPEG cards) or 4:2:2, whose every other chroma line is taken. */
struct enc {
    int fd;
    int w, h, bpl, ph; /* the picture, the Y line length and plane height in the encoder's buffers */
    uint8_t *in_map[ENC_IN];
    size_t in_len[ENC_IN];
    bool in_busy[ENC_IN];
    uint8_t *out_map[ENC_OUT];
    size_t out_len[ENC_OUT];
    int bps;
};

static void hwenc_find(void)
{
    for (int i = 0; i < 64 && !*enc_dev; i++) {
        char path[64], name[64] = "";
        snprintf(path, sizeof path, "/sys/class/video4linux/video%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(name, sizeof name, f) && !strncmp(name, "bcm2835-codec-encode", 20) && !strstr(name, "image"))
            snprintf(enc_dev, sizeof enc_dev, "/dev/video%d", i);
        fclose(f);
    }
}

static void enc_ctrl(int fd, uint32_t id, int value)
{
    struct v4l2_control c = { .id = id, .value = value };
    xioctl(fd, VIDIOC_S_CTRL, &c);
}

static void enc_close(struct enc *e)
{
    if (e->fd < 0)
        return;
    int t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(e->fd, VIDIOC_STREAMOFF, &t);
    t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(e->fd, VIDIOC_STREAMOFF, &t);
    for (int i = 0; i < ENC_IN; i++)
        if (e->in_map[i])
            munmap(e->in_map[i], e->in_len[i]);
    for (int i = 0; i < ENC_OUT; i++)
        if (e->out_map[i])
            munmap(e->out_map[i], e->out_len[i]);
    close(e->fd);
    memset(e, 0, sizeof *e);
    e->fd = -1;
}

static bool enc_open(struct enc *e, int n, int w, int h, int fps_n, int fps_d)
{
    memset(e, 0, sizeof *e);
    e->fd = open(enc_dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (e->fd < 0)
        goto fail;
    struct v4l2_format in = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
    in.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_YUV420;
    in.fmt.pix_mp.width = (uint32_t)w;
    in.fmt.pix_mp.height = (uint32_t)h;
    in.fmt.pix_mp.num_planes = 1;
    struct v4l2_format out = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
    out.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    out.fmt.pix_mp.width = (uint32_t)w;
    out.fmt.pix_mp.height = (uint32_t)h;
    out.fmt.pix_mp.num_planes = 1;
    out.fmt.pix_mp.plane_fmt[0].sizeimage = 4 << 20;
    if (xioctl(e->fd, VIDIOC_S_FMT, &in) || xioctl(e->fd, VIDIOC_S_FMT, &out))
        goto fail;
    if (in.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_YUV420) {
        errno = EINVAL;
        goto fail;
    }
    e->w = w;
    e->h = h;
    e->bpl = (int)in.fmt.pix_mp.plane_fmt[0].bytesperline;
    /* Y, then U and V at half the line length: the plane height (the picture's, rounded up for the encoder's
     * macroblocks) follows from the buffer size. */
    size_t size = in.fmt.pix_mp.plane_fmt[0].sizeimage;
    e->ph = e->bpl > 0 ? (int)(size * 2 / 3 / (size_t)e->bpl) & ~1 : 0;
    if (e->bpl < w || e->ph < h) {
        errno = EINVAL;
        goto fail;
    }
    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
    sp.parm.output.timeperframe.numerator = (uint32_t)fps_d;
    sp.parm.output.timeperframe.denominator = (uint32_t)fps_n;
    xioctl(e->fd, VIDIOC_S_PARM, &sp);
    double fps = fps_d > 0 ? (double)fps_n / fps_d : 30;
    if (fps > 30)
        fps = 30; /* the encoder manages about 1080p30: the bit rate for what it delivers */
    e->bps = rec_kbps > 0 ? rec_kbps * 1000 : (int)((double)w * h * fps * 0.16); /* ~10 Mbit/s at 1080p30 */
    if (e->bps > 25000000)
        e->bps = 25000000;
    if (e->bps < 500000)
        e->bps = 500000;
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE, e->bps);
    /* A keyframe every second: seeking, and a damaged stretch heals within a second. Parameter sets with each,
     * so the file can be cut anywhere. */
    int period = (int)(fps + 0.5);
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, period > 0 ? period : 30);
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1);
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH);
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_4_2);

    struct v4l2_requestbuffers rb = { .count = ENC_IN, .type = in.type, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(e->fd, VIDIOC_REQBUFS, &rb) || rb.count < ENC_IN)
        goto fail;
    for (int i = 0; i < ENC_IN; i++) {
        struct v4l2_plane pl = { 0 };
        struct v4l2_buffer b = { .index = (uint32_t)i, .type = in.type, .memory = V4L2_MEMORY_MMAP, .m.planes = &pl,
                                 .length = 1 };
        if (xioctl(e->fd, VIDIOC_QUERYBUF, &b))
            goto fail;
        e->in_len[i] = pl.length;
        e->in_map[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd, pl.m.mem_offset);
        if (e->in_map[i] == MAP_FAILED) {
            e->in_map[i] = NULL;
            goto fail;
        }
        if (e->in_len[i] < (size_t)e->bpl * (size_t)e->ph * 3 / 2) {
            errno = EINVAL;
            goto fail;
        }
    }
    struct v4l2_requestbuffers ro = { .count = ENC_OUT, .type = out.type, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(e->fd, VIDIOC_REQBUFS, &ro) || ro.count < 1)
        goto fail;
    for (int i = 0; i < (int)ro.count && i < ENC_OUT; i++) {
        struct v4l2_plane pl = { 0 };
        struct v4l2_buffer b = { .index = (uint32_t)i, .type = out.type, .memory = V4L2_MEMORY_MMAP,
                                 .m.planes = &pl, .length = 1 };
        if (xioctl(e->fd, VIDIOC_QUERYBUF, &b))
            goto fail;
        e->out_len[i] = pl.length;
        e->out_map[i] = mmap(NULL, pl.length, PROT_READ, MAP_SHARED, e->fd, pl.m.mem_offset);
        if (e->out_map[i] == MAP_FAILED) {
            e->out_map[i] = NULL;
            goto fail;
        }
        if (xioctl(e->fd, VIDIOC_QBUF, &b))
            goto fail;
    }
    int t = in.type;
    if (xioctl(e->fd, VIDIOC_STREAMON, &t))
        goto fail;
    t = out.type;
    if (xioctl(e->fd, VIDIOC_STREAMON, &t))
        goto fail;
    LOG("input %d: hardware H.264 encoder %s, %dx%d, %.1f Mbit/s", n, enc_dev, w, h, e->bps / 1e6);
    return true;
fail:
    LOG("input %d: hardware H.264 encoder: %s", n, strerror(errno));
    enc_close(e);
    return false;
}

/* Pictures the encoder is done with become free again. */
static void enc_reclaim(struct enc *e)
{
    for (;;) {
        struct v4l2_plane p = { 0 };
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                 .m.planes = &p, .length = 1 };
        if (xioctl(e->fd, VIDIOC_DQBUF, &b))
            break;
        if (b.index < ENC_IN)
            e->in_busy[b.index] = false;
    }
}

static int enc_free_buffer(struct enc *e)
{
    enc_reclaim(e);
    for (int i = 0; i < ENC_IN; i++)
        if (!e->in_busy[i])
            return i;
    return -1;
}

/* One of the sender's planar pictures into encoder buffer i (4:2:0). */
static void enc_fill(struct enc *e, int i, const uint8_t *src, bool is420)
{
    int w = e->w, h = e->h, cw = w / 2, cbpl = e->bpl / 2;
    uint8_t *y = e->in_map[i], *u = y + (size_t)e->bpl * e->ph, *v = u + (size_t)cbpl * (e->ph / 2);
    const uint8_t *sy = src, *su = src + (size_t)w * h, *sv = su + (size_t)cw * (is420 ? h / 2 : h);
    for (int r = 0; r < h; r++)
        memcpy(y + (size_t)r * e->bpl, sy + (size_t)r * w, (size_t)w);
    for (int r = 0; r < h / 2; r++) {
        size_t from = (size_t)(is420 ? r : r * 2) * cw;
        memcpy(u + (size_t)r * cbpl, su + from, (size_t)cw);
        memcpy(v + (size_t)r * cbpl, sv + from, (size_t)cw);
    }
}

static bool enc_queue(struct enc *e, int i, int64_t t)
{
    struct v4l2_plane p = { .bytesused = (uint32_t)e->in_len[i], .length = (uint32_t)e->in_len[i] };
    struct v4l2_buffer b = { .index = (uint32_t)i, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
                             .memory = V4L2_MEMORY_MMAP, .m.planes = &p, .length = 1 };
    b.timestamp.tv_sec = t / 10000000;
    b.timestamp.tv_usec = t % 10000000 / 10;
    if (xioctl(e->fd, VIDIOC_QBUF, &b))
        return false;
    e->in_busy[i] = true;
    return true;
}

/* ------------------------------------------------------------------ the file and its writer thread */

/* The muxer hands whole TS packets to a ring; this thread writes them to the file and syncs it every second,
 * so a slow drive (a flash drive's sync can take a few hundred ms) never holds up the encoding. */
struct writer {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *q;
    size_t head, len;
    int fd;           /* -1 = no file */
    bool busy, dirty, quit;
    int err;          /* errno of a failed write or sync */
    uint64_t synced_ms;
    pthread_t thr;
};

static void *writer_thread(void *arg)
{
    struct writer *w = arg;
    pthread_mutex_lock(&w->mu);
    for (;;) {
        while (!w->quit && !w->len && !(w->dirty && now_ms() - w->synced_ms >= SYNC_MS)) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&w->cv, &w->mu, &ts);
        }
        if (w->quit && !w->len)
            break;
        int fd = w->fd;
        size_t chunk = w->len < QUEUE_BYTES - w->head ? w->len : QUEUE_BYTES - w->head;
        bool sync = w->dirty && now_ms() - w->synced_ms >= SYNC_MS;
        const uint8_t *p = w->q + w->head;
        w->busy = true;
        pthread_mutex_unlock(&w->mu);
        int err = 0;
        for (size_t at = 0; fd >= 0 && at < chunk;) {
            ssize_t r = write(fd, p + at, chunk - at);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0) {
                err = r < 0 ? errno : EIO;
                break;
            }
            at += (size_t)r;
        }
        if (!err && sync && fd >= 0 && fdatasync(fd))
            err = errno;
        pthread_mutex_lock(&w->mu);
        w->head = (w->head + chunk) % QUEUE_BYTES;
        w->len -= chunk;
        w->dirty = (w->dirty || chunk) && !sync;
        if (sync)
            w->synced_ms = now_ms();
        if (err && !w->err)
            w->err = err;
        w->busy = false;
        pthread_cond_broadcast(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

/* Data for the file: false if the ring has no room (the drive is too slow) or writing failed. */
static bool writer_push(struct writer *w, const uint8_t *d, size_t n)
{
    pthread_mutex_lock(&w->mu);
    bool ok = !w->err && w->fd >= 0 && QUEUE_BYTES - w->len >= n;
    if (ok) {
        size_t tail = (w->head + w->len) % QUEUE_BYTES, first = n < QUEUE_BYTES - tail ? n : QUEUE_BYTES - tail;
        memcpy(w->q + tail, d, first);
        memcpy(w->q, d + first, n - first);
        w->len += n;
        pthread_cond_broadcast(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
    return ok;
}

/* Everything written and synced, then the file closed. Returns the write error (0 = none). */
static int writer_close(struct writer *w)
{
    pthread_mutex_lock(&w->mu);
    while (w->len || w->busy)
        pthread_cond_wait(&w->cv, &w->mu);
    int fd = w->fd, err = w->err;
    w->fd = -1;
    w->dirty = false;
    pthread_mutex_unlock(&w->mu);
    if (fd >= 0) {
        if (!err && fdatasync(fd))
            err = errno;
        if (close(fd) && !err)
            err = errno;
    }
    return err;
}

static void writer_open(struct writer *w, int fd)
{
    pthread_mutex_lock(&w->mu);
    w->fd = fd;
    w->err = 0;
    w->synced_ms = now_ms();
    pthread_mutex_unlock(&w->mu);
}

static int writer_error(struct writer *w)
{
    pthread_mutex_lock(&w->mu);
    int e = w->err;
    pthread_mutex_unlock(&w->mu);
    return e;
}

/* ------------------------------------------------------------------ MPEG transport stream */

/* As pindi-sender's SRT output: H.264 (PID 0x100, the PCR too) and SMPTE 302M audio (PID 0x101), the service
 * provider "PiNDI" and the input's name in the SDT. Timestamps are the capture times, from 1 s before the
 * file's first picture. */
#define TS_PID_PMT 0x1000
#define TS_PID_SDT 0x11
#define TS_PID_VIDEO 0x100
#define TS_PID_AUDIO 0x101
#define TS_PCR_BEHIND 36000  /* the PCR is 400 ms behind the picture's time: room in a player's buffer */
#define TS_AUDIO_MAX 960     /* frames per audio PES (20 ms) */

struct tsbuf {
    uint8_t *b;
    size_t len, cap;
};

static bool tsbuf_room(struct tsbuf *t, size_t n)
{
    if (t->len + n <= t->cap)
        return true;
    size_t cap = (t->len + n) * 2 + 65536;
    uint8_t *b = realloc(t->b, cap);
    if (!b)
        return false;
    t->b = b;
    t->cap = cap;
    return true;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t crc32_mpeg(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffff;
    while (n--) {
        c ^= (uint32_t)*p++ << 24;
        for (int k = 0; k < 8; k++)
            c = c & 0x80000000 ? c << 1 ^ 0x04c11db7 : c << 1;
    }
    return c;
}

/* One TS packet: up to n bytes of p (returns how many), with an adaptation field for af_flags (0x40 random
 * access, 0x10 with the PCR pcr) or to fill the packet. */
static size_t ts_packet(struct tsbuf *t, uint16_t pid, uint8_t *cc, bool start, int af_flags, int64_t pcr,
                        const uint8_t *p, size_t n)
{
    if (!tsbuf_room(t, 188))
        return n; /* out of memory: the data is lost, the stream goes on */
    uint8_t *o = t->b + t->len;
    size_t hdr = af_flags ? (af_flags & 0x10 ? 7 : 1) : 0;
    size_t room = 184 - (hdr ? 1 + hdr : 0);
    size_t take = n < room ? n : room, left = room - take;
    size_t af = hdr ? 1 + hdr + left : left;
    o[0] = 0x47;
    o[1] = (uint8_t)((start ? 0x40 : 0) | pid >> 8);
    o[2] = (uint8_t)pid;
    o[3] = (uint8_t)((af ? 0x30 : 0x10) | (*cc & 15));
    (*cc)++;
    if (af) {
        o[4] = (uint8_t)(af - 1);
        if (af >= 2) {
            o[5] = (uint8_t)af_flags;
            size_t at = 6;
            if (af_flags & 0x10) {
                uint64_t b = (uint64_t)pcr & 0x1ffffffffULL;
                o[6] = (uint8_t)(b >> 25);
                o[7] = (uint8_t)(b >> 17);
                o[8] = (uint8_t)(b >> 9);
                o[9] = (uint8_t)(b >> 1);
                o[10] = (uint8_t)((b & 1) << 7 | 0x7e);
                o[11] = 0;
                at = 12;
            }
            memset(o + at, 0xff, 4 + af - at);
        }
    }
    memcpy(o + 4 + af, p, take);
    t->len += 188;
    return take;
}

static void ts_section(struct tsbuf *t, uint16_t pid, uint8_t *cc, uint8_t *sec, size_t len)
{
    put32(sec + len, crc32_mpeg(sec, len));
    uint8_t p[184];
    memset(p, 0xff, sizeof p);
    p[0] = 0;
    memcpy(p + 1, sec, len + 4);
    ts_packet(t, pid, cc, true, 0, 0, p, sizeof p);
}

struct mux {
    uint8_t cc_pat, cc_pmt, cc_sdt, cc_v, cc_a;
    bool audio;
    char name[128];
    int64_t base;      /* capture time (100 ns UTC) that is time 0 in the file */
    int64_t a_base;    /* audio: capture time of a_frames' frame 0 */
    uint64_t a_frames;
};

static void ts_psi(struct tsbuf *t, struct mux *m)
{
    uint8_t sec[180];
    static const uint8_t pat[] = { 0x00, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe0 | TS_PID_PMT >> 8, TS_PID_PMT & 0xff };
    memcpy(sec, pat, sizeof pat);
    ts_section(t, 0, &m->cc_pat, sec, sizeof pat);

    size_t n = 0;
    uint8_t *p = sec;
    p[n++] = 0x02;
    n += 2;
    p[n++] = 0;
    p[n++] = 1;
    p[n++] = 0xc1;
    p[n++] = 0;
    p[n++] = 0;
    p[n++] = 0xe0 | TS_PID_VIDEO >> 8; /* PCR PID */
    p[n++] = TS_PID_VIDEO & 0xff;
    p[n++] = 0xf0;
    p[n++] = 0;
    p[n++] = 0x1b; /* H.264 */
    p[n++] = 0xe0 | TS_PID_VIDEO >> 8;
    p[n++] = TS_PID_VIDEO & 0xff;
    p[n++] = 0xf0;
    p[n++] = 0;
    if (m->audio) {
        static const uint8_t a[] = { 0x06, 0xe0 | TS_PID_AUDIO >> 8, TS_PID_AUDIO & 0xff, 0xf0, 6,
                                     0x05, 4, 'B', 'S', 'S', 'D' }; /* registration: SMPTE 302M */
        memcpy(p + n, a, sizeof a);
        n += sizeof a;
    }
    p[1] = (uint8_t)(0xb0 | (n + 4 - 3) >> 8);
    p[2] = (uint8_t)(n + 4 - 3);
    ts_section(t, TS_PID_PMT, &m->cc_pmt, sec, n);

    size_t nl = strlen(m->name) > 64 ? 64 : strlen(m->name);
    n = 0;
    p[n++] = 0x42;
    n += 2;
    p[n++] = 0;
    p[n++] = 1;
    p[n++] = 0xc1;
    p[n++] = 0;
    p[n++] = 0;
    p[n++] = 0xff;
    p[n++] = 0x01;
    p[n++] = 0xff;
    p[n++] = 0;
    p[n++] = 1;
    p[n++] = 0xfc;
    size_t dl = 2 + 3 + 5 + nl;
    p[n++] = (uint8_t)(0x80 | dl >> 8);
    p[n++] = (uint8_t)dl;
    p[n++] = 0x48;
    p[n++] = (uint8_t)(dl - 2);
    p[n++] = 0x01;
    p[n++] = 5;
    memcpy(p + n, "PiNDI", 5);
    n += 5;
    p[n++] = (uint8_t)nl;
    memcpy(p + n, m->name, nl);
    n += nl;
    p[1] = (uint8_t)(0xf0 | (n + 4 - 3) >> 8);
    p[2] = (uint8_t)(n + 4 - 3);
    ts_section(t, TS_PID_SDT, &m->cc_sdt, sec, n);
}

static void pes_pts(uint8_t *p, int64_t pts)
{
    uint64_t v = (uint64_t)pts & 0x1ffffffffULL;
    p[0] = (uint8_t)(0x21 | (v >> 29 & 0x0e));
    p[1] = (uint8_t)(v >> 22);
    p[2] = (uint8_t)(v >> 14 | 1);
    p[3] = (uint8_t)(v >> 7);
    p[4] = (uint8_t)(v << 1 | 1);
}

static void ts_pes(struct tsbuf *t, uint16_t pid, uint8_t *cc, uint8_t sid, int64_t pts90, int af_flags, int64_t pcr,
                   const uint8_t *d1, size_t n1, const uint8_t *d2, size_t n2)
{
    uint8_t h[14] = { 0, 0, 1, sid, 0, 0, 0x84, 0x80, 5 };
    size_t n = n1 + n2, len = n + 8;
    if (len <= 0xffff) {
        h[4] = (uint8_t)(len >> 8);
        h[5] = (uint8_t)len;
    }
    pes_pts(h + 9, pts90);
    /* The payload is d1 then d2 (an access unit delimiter, then the encoder's data): walked without copying. */
    uint8_t first[184];
    size_t room = 184 - (af_flags ? (af_flags & 0x10 ? 8 : 2) : 0) - sizeof h, at = 0;
    memcpy(first, h, sizeof h);
    size_t k = 0;
    while (k < room && at < n) {
        size_t take = at < n1 ? n1 - at : n - at;
        if (take > room - k)
            take = room - k;
        memcpy(first + sizeof h + k, at < n1 ? d1 + at : d2 + (at - n1), take);
        k += take;
        at += take;
    }
    ts_packet(t, pid, cc, true, af_flags, pcr, first, sizeof h + k);
    while (at < n) {
        if (at < n1)
            at += ts_packet(t, pid, cc, false, 0, 0, d1 + at, n1 - at);
        else
            at += ts_packet(t, pid, cc, false, 0, 0, d2 + (at - n1), n - at);
    }
}

static int64_t ts90(int64_t t100ns)
{
    return t100ns * 9 / 1000;
}

static bool has_aud(const uint8_t *d, size_t n)
{
    for (size_t i = 0; i + 4 < n && i < 64; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)
            return (d[i + 3] & 0x1f) == 9;
    return false;
}

/* One encoded picture (Annex B), captured at t. */
static void mux_video(struct tsbuf *t, struct mux *m, const uint8_t *d, size_t n, int64_t tc, bool key)
{
    static const uint8_t aud[] = { 0, 0, 0, 1, 0x09, 0xf0 };
    if (key)
        ts_psi(t, m);
    int64_t pts = ts90(tc - m->base);
    bool a = !has_aud(d, n);
    ts_pes(t, TS_PID_VIDEO, &m->cc_v, 0xe0, pts, 0x10 | (key ? 0x40 : 0), pts - TS_PCR_BEHIND, a ? aud : NULL,
           a ? sizeof aud : 0, d, n);
}

static uint8_t rev8(uint8_t b)
{
    b = (uint8_t)((b & 0xf0) >> 4 | (b & 0x0f) << 4);
    b = (uint8_t)((b & 0xcc) >> 2 | (b & 0x33) << 2);
    return (uint8_t)((b & 0xaa) >> 1 | (b & 0x55) << 1);
}

/* k (up to TS_AUDIO_MAX) frames of 48 kHz stereo as SMPTE 302M, the first captured at start (100 ns UTC). */
static void mux_audio(struct tsbuf *t, struct mux *m, const int16_t *smp, int k, int64_t start)
{
    int64_t expect = m->a_base + (int64_t)(m->a_frames * 10000000 / AUDIO_RATE);
    if (!m->a_base || llabs(expect - start) > 400000) { /* kept on a frame count, taken again past 40 ms */
        m->a_base = start;
        m->a_frames = 0;
    }
    uint8_t buf[4 + TS_AUDIO_MAX * 5];
    put32(buf, (uint32_t)(k * 5) << 16);
    uint8_t *o = buf + 4;
    for (int i = 0; i < k; i++, o += 5) {
        uint16_t l = (uint16_t)smp[i * 2], r = (uint16_t)smp[i * 2 + 1];
        uint8_t f = (m->a_frames + (uint64_t)i) % 192 ? 0 : 0x10;
        o[0] = rev8((uint8_t)l);
        o[1] = rev8((uint8_t)(l >> 8));
        o[2] = (uint8_t)(rev8((uint8_t)((r & 0x0f) << 4)) | f);
        o[3] = rev8((uint8_t)(r >> 4));
        o[4] = rev8((uint8_t)(r >> 12));
    }
    int64_t ta = m->a_base + (int64_t)(m->a_frames * 10000000 / AUDIO_RATE);
    if (ta >= m->base) /* sound from before the file's time 0 isn't in it */
        ts_pes(t, TS_PID_AUDIO, &m->cc_a, 0xbd, ts90(ta - m->base), 0, 0, buf, 4 + (size_t)k * 5, NULL, 0);
    m->a_frames += (uint64_t)k;
}

/* ------------------------------------------------------------------ one input */

struct rec {
    int n;
    char name[128];
    bool audio_on;
    pthread_t thr;
    struct writer w;
    struct tsbuf ts;
    struct mux mux;
    struct enc e;
    /* the file */
    bool open;
    char file[PATH_MAX];
    uint64_t file_ms, file_bytes;
    time_t file_start;
    int64_t last_tc;        /* the last encoded picture's capture time (a clock step starts a new file) */
    bool want_key, rotate;  /* a keyframe is wanted (to start the file / the next file) */
    const char *close_why;
    int files;
    /* counters for the status (last 2 s) and the log (last minute) */
    int st_frames, st_bytes, log_frames, log_dropped, log_slow, log_torn, log_busy;
    uint64_t st_ms, log_ms;
    double fps, kbps;
};

static void rec_status(struct rec *r, const char *state)
{
    char buf[1024], path[192];
    snprintf(buf, sizeof buf, "state=%s\nfile=%s\nsince=%lld\nseconds=%llu\nbytes=%llu\nfps=%.1f\nkbps=%.0f\n"
             "files=%d\n", state, r->open ? strrchr(r->file, '/') + 1 : "", r->open ? (long long)r->file_start : 0LL,
             r->open ? (unsigned long long)((now_ms() - r->file_ms) / 1000) : 0ULL,
             r->open ? (unsigned long long)r->file_bytes : 0ULL, r->open ? r->fps : 0.0, r->open ? r->kbps : 0.0,
             r->files);
    snprintf(path, sizeof path, "%s/in%d.rec", run_dir, r->n);
    write_file_atomic(path, buf);
}

/* A name that works on every file system the drive may have (FAT has the most rules). */
static void safe_name(const char *s, char *d, size_t n)
{
    size_t j = 0;
    for (; *s && j + 1 < n && j < 60; s++)
        d[j++] = isalnum((unsigned char)*s) || strchr(" _-.()", *s) ? *s : '_';
    while (j && (d[j - 1] == ' ' || d[j - 1] == '.'))
        j--;
    d[j] = 0;
    if (!j)
        snprintf(d, n, "input");
}

static bool file_open(struct rec *r)
{
    char name[80], stamp[32];
    safe_name(r->name, name, sizeof name);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &tm);
    mkdir(rec_dir, 0755);
    int fd = -1;
    for (int i = 1; i < 100 && fd < 0; i++) { /* the clock may be wrong (no network time): never overwrite */
        if (i == 1)
            snprintf(r->file, sizeof r->file, "%s/%s_%s.ts", rec_dir, stamp, name);
        else
            snprintf(r->file, sizeof r->file, "%s/%s_%s_%d.ts", rec_dir, stamp, name, i);
        fd = open(r->file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0 && errno != EEXIST)
            break;
    }
    if (fd < 0) {
        int err = errno;
        LOG("input %d: cannot create a file in %s: %s", r->n, rec_dir, strerror(err));
        if (err == ENOSPC) {
            set_drive_stop("the drive is full");
        } else {
            char why[192];
            snprintf(why, sizeof why, "cannot write to the drive (%s)", strerror(err));
            set_drive_stop(why);
        }
        return false;
    }
    int dfd = open(rec_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC); /* the new name on the drive too */
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    writer_open(&r->w, fd);
    r->open = true;
    r->file_ms = now_ms();
    r->file_start = now;
    r->file_bytes = 0;
    r->files++;
    r->st_frames = r->st_bytes = 0;
    r->st_ms = now_ms();
    r->fps = r->kbps = 0;
    r->mux.a_base = 0;
    LOG("input %d: recording to %s (%dx%d, %.1f Mbit/s)", r->n, r->file + strlen(mount_dir) + 1, r->e.w, r->e.h,
        r->e.bps / 1e6);
    return true;
}

static void file_close(struct rec *r, const char *why)
{
    if (!r->open)
        return;
    int err = writer_close(&r->w);
    r->open = false;
    uint64_t secs = (now_ms() - r->file_ms) / 1000;
    LOG("input %d: recording stopped (%s): %s, %02llu:%02llu:%02llu, %.0f MB%s%s", r->n, why,
        r->file + strlen(mount_dir) + 1, (unsigned long long)(secs / 3600), (unsigned long long)(secs / 60 % 60),
        (unsigned long long)(secs % 60), r->file_bytes / 1e6, err ? " - writing failed: " : "",
        err ? strerror(err) : "");
    if (!r->file_bytes)
        unlink(r->file); /* nothing in it */
}

/* Encoded pictures out of the encoder, into the file. */
static void rec_drain(struct rec *r, bool allowed)
{
    struct enc *e = &r->e;
    for (;;) {
        struct v4l2_plane p = { 0 };
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                 .m.planes = &p, .length = 1 };
        if (xioctl(e->fd, VIDIOC_DQBUF, &b))
            break;
        if (p.bytesused > p.data_offset && b.index < ENC_OUT) {
            int64_t tc = ((int64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec) * 10;
            const uint8_t *d = e->out_map[b.index] + p.data_offset;
            size_t n = p.bytesused - p.data_offset;
            bool key = b.flags & V4L2_BUF_FLAG_KEYFRAME;
            /* The capture clock jumped (the clock was set): timestamps in a file must run on. */
            if (r->open && r->last_tc && (tc < r->last_tc || tc - r->last_tc > 50000000)) {
                file_close(r, "the clock changed");
                r->want_key = true;
            }
            if (r->open && r->rotate && key) {
                file_close(r, "next file");
                r->rotate = false;
            }
            if (!r->open && key && allowed && file_open(r)) {
                r->mux.base = tc - 10000000;
                r->want_key = false;
            }
            if (r->open) {
                r->ts.len = 0;
                mux_video(&r->ts, &r->mux, d, n, tc, key);
                if (writer_push(&r->w, r->ts.b, r->ts.len)) {
                    r->file_bytes += r->ts.len;
                    r->st_bytes += (int)r->ts.len;
                    r->st_frames++;
                    r->log_frames++;
                } else {
                    r->log_slow++;
                }
                r->last_tc = tc;
            }
        }
        xioctl(e->fd, VIDIOC_QBUF, &b);
    }
    if (r->want_key) { /* once: the encoder makes one every second anyway */
        enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
        r->want_key = false;
    }
}

/* New sound since *rd, into the file in 20 ms pieces. */
static void rec_audio(struct rec *r, struct local_feed *lf, uint64_t *rd)
{
    uint64_t wr = LOAD(lf->audio_wr);
    if (!*rd || wr < *rd || wr - *rd > LOCAL_AUDIO / 2)
        *rd = wr; /* start (or fell behind): at the newest */
    if (!r->open) {
        *rd = wr;
        return;
    }
    int16_t buf[TS_AUDIO_MAX * 2];
    while (wr - *rd >= TS_AUDIO_MAX) {
        for (int i = 0; i < TS_AUDIO_MAX; i++) {
            size_t at = (size_t)((*rd + (uint64_t)i) % LOCAL_AUDIO) * 2;
            buf[i * 2] = lf->audio[at];
            buf[i * 2 + 1] = lf->audio[at + 1];
        }
        /* The newest frame is about now: this piece started (wr - rd) frames before. */
        int64_t start = now_100ns() - (int64_t)((wr - *rd) * 10000000 / AUDIO_RATE);
        r->ts.len = 0;
        mux_audio(&r->ts, &r->mux, buf, TS_AUDIO_MAX, start);
        if (r->ts.len && writer_push(&r->w, r->ts.b, r->ts.len)) {
            r->file_bytes += r->ts.len;
            r->st_bytes += (int)r->ts.len;
        }
        *rd += TS_AUDIO_MAX;
    }
}

static void *rec_thread(void *arg)
{
    struct rec *r = arg;
    char path[192];
    snprintf(path, sizeof path, "%s/in%d.local", run_dir, r->n);
    int fd = -1;
    uint8_t *map = NULL;
    size_t len = 0;
    uint64_t last_seq = 0, audio_rd = 0, last_frame_ms = 0, last_real_ms = 0, last_status = 0;
    int cur_w = 0, cur_h = 0, cur_fn = 0, cur_fd = 0;
    char state[256] = "waiting for the input", stopped[192];
    bool enc_failed = false;
    r->e.fd = -1;
    r->st_ms = r->log_ms = now_ms();
    rec_status(r, state);
    while (running) {
        uint64_t now = now_ms();
        if (now - last_status >= 1000) {
            if (r->open) {
                double secs = (now - r->st_ms) / 1000.0;
                if (secs >= 2) {
                    r->fps = r->st_frames / secs;
                    r->kbps = r->st_bytes * 8 / secs / 1000;
                    r->st_frames = r->st_bytes = 0;
                    r->st_ms = now;
                }
                int err = writer_error(&r->w);
                if (err) {
                    char why[192];
                    snprintf(why, sizeof why, err == ENOSPC ? "the drive is full" : "cannot write to the drive (%s)",
                             strerror(err));
                    set_drive_stop(why);
                }
                if (!drive_stopped(NULL, 0)) {
                    char ss[64];
                    uint64_t secs_in = (now - r->file_ms) / 1000;
                    snprintf(ss, sizeof ss, "recording (%02llu:%02llu:%02llu)", (unsigned long long)(secs_in / 3600),
                             (unsigned long long)(secs_in / 60 % 60), (unsigned long long)(secs_in % 60));
                    snprintf(state, sizeof state, "%s", ss);
                }
                if (!r->rotate && (now - r->file_ms >= SEGMENT_MS || r->file_bytes >= SEGMENT_BYTES))
                    r->rotate = r->want_key = true; /* the next file starts at the next (forced) keyframe */
            }
            if (drive_stopped(stopped, sizeof stopped)) {
                file_close(r, stopped);
                enc_close(&r->e);
                snprintf(state, sizeof state, "%s: recording stopped", stopped);
            }
            rec_status(r, state);
            last_status = now;
        }
        if (now - r->log_ms >= 60000) {
            if (r->log_slow || r->log_busy || r->log_torn)
                LOG("input %d: last minute: %d pictures recorded, %d lost (the drive is too slow), %d skipped (the "
                    "encoder was busy), %d skipped (copied too late)", r->n, r->log_frames, r->log_slow, r->log_busy,
                    r->log_torn);
            r->log_frames = r->log_slow = r->log_busy = r->log_torn = 0;
            r->log_ms = now;
        }
        if (fd < 0) {
            fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0) {
                snprintf(state, sizeof state, "waiting for the input");
                usleep(500000);
                continue;
            }
        }
        struct stat st;
        if (fstat(fd, &st))
            goto lost;
        if ((size_t)st.st_size != len) { /* new capture mode: the sender resized the frame slots */
            if (map)
                munmap(map, len);
            len = (size_t)st.st_size;
            map = len >= LOCAL_DATA ? mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : NULL;
            if (map == MAP_FAILED)
                map = NULL;
            if (!map)
                goto lost;
        }
        struct local_feed *lf = (struct local_feed *)map;
        if (LOAD(lf->magic) != LOCAL_MAGIC)
            goto lost;
        now = now_ms(); /* the work above may have taken a while: the sender's heartbeat can be newer than now was */
        STORE(lf->reader_ms, now); /* the sender decodes (and publishes the sound) only while someone reads */
        uint64_t wms = LOAD(lf->writer_ms);
        if (!wms || (now > wms && now - wms > 5000)) {
            if (r->open || r->e.fd >= 0) {
                file_close(r, "the input stopped");
                enc_close(&r->e);
            }
            snprintf(state, sizeof state, "waiting for the input");
            usleep(200000);
            continue;
        }
        bool allowed = *enc_dev && !drive_stopped(NULL, 0) && !enc_failed;

        uint64_t s = LOAD(lf->seq);
        if (s && s != last_seq) {
            last_seq = s;
            int slot = (int)(s % LOCAL_SLOTS);
            uint32_t ssz = LOAD(lf->slot_size);
            int w = lf->w, h = lf->h, fn = lf->fps_n, fdn = lf->fps_d;
            bool is420 = lf->fmt == LOCAL_420P;
            int64_t tc = lf->slot_time[slot];
            /* The sender's "no signal" pictures come once a second: not recorded. */
            bool real = last_frame_ms && now - last_frame_ms < FILLER_MS;
            last_frame_ms = now;
            if (real)
                last_real_ms = now;
            if (real && allowed && LOAD(lf->slot_seq[slot]) == s && w >= 16 && h >= 16 && w <= 4096 && h <= 4096 &&
                !(w & 1) && !(h & 1) && ssz >= (uint32_t)w * h * 2 && LOCAL_DATA + (size_t)ssz * LOCAL_SLOTS <= len) {
                if (w != cur_w || h != cur_h || fn != cur_fn || fdn != cur_fd) {
                    if (r->open)
                        file_close(r, "the capture mode changed");
                    enc_close(&r->e);
                    cur_w = w;
                    cur_h = h;
                    cur_fn = fn;
                    cur_fd = fdn;
                }
                if (r->e.fd < 0) {
                    if (!enc_open(&r->e, r->n, w, h, fn, fdn)) {
                        enc_failed = true;
                        snprintf(state, sizeof state, "cannot record: the hardware H.264 encoder failed (see the log)");
                        continue;
                    }
                    r->want_key = true;
                }
                const uint8_t *base = map + LOCAL_DATA + (size_t)slot * ssz;
                int i = enc_free_buffer(&r->e);
                if (i < 0) {
                    r->log_busy++; /* the encoder can't keep up (e.g. 1080p60): the next picture then */
                } else {
                    enc_fill(&r->e, i, base, is420); /* straight into the encoder's buffer */
                    if (LOAD(lf->slot_seq[slot]) != s)
                        r->log_torn++; /* overwritten while copying: a mixed picture, not recorded */
                    else
                        enc_queue(&r->e, i, tc);
                }
            }
        }
        if (r->e.fd >= 0) {
            rec_drain(r, allowed);
            if (!r->open && !drive_stopped(NULL, 0))
                snprintf(state, sizeof state, "starting");
        }
        rec_audio(r, lf, &audio_rd);
        if ((r->open || r->e.fd >= 0) && now - last_real_ms > NO_SIGNAL_MS) {
            file_close(r, "no signal");
            enc_close(&r->e);
        }
        if (!r->open && r->e.fd < 0 && !drive_stopped(NULL, 0)) {
            if (!*enc_dev)
                snprintf(state, sizeof state, "cannot record: needs the hardware H.264 encoder of a Pi 3 or 4");
            else if (!enc_failed)
                snprintf(state, sizeof state, last_real_ms ? "no signal" : "waiting for a picture");
        }
        if (r->e.fd >= 0) {
            struct pollfd pf = { .fd = r->e.fd, .events = POLLIN };
            poll(&pf, 1, 4);
        } else {
            usleep(10000);
        }
        continue;
lost:
        file_close(r, "the input stopped");
        enc_close(&r->e);
        if (map)
            munmap(map, len);
        map = NULL;
        len = 0;
        if (fd >= 0)
            close(fd);
        fd = -1;
        last_seq = 0;
        snprintf(state, sizeof state, "waiting for the input");
        usleep(500000);
    }
    file_close(r, "stopped");
    enc_close(&r->e);
    if (map)
        munmap(map, len);
    if (fd >= 0)
        close(fd);
    return NULL;
}

/* ------------------------------------------------------------------ the drive */

static void drive_status(int nrec, const char *state)
{
    struct statvfs sv;
    unsigned long long free_b = 0, total = 0;
    if (!statvfs(mount_dir, &sv)) {
        free_b = (unsigned long long)sv.f_bavail * sv.f_frsize;
        total = (unsigned long long)sv.f_blocks * sv.f_frsize;
    }
    char buf[512], path[192], stopped[192];
    if (drive_stopped(stopped, sizeof stopped))
        state = stopped;
    snprintf(buf, sizeof buf, "state=%s\nfree=%llu\ntotal=%llu\ninputs=%d\nencoder=%s\n", state, free_b, total, nrec,
             *enc_dev ? enc_dev : "");
    snprintf(path, sizeof path, "%s/rec.status", run_dir);
    write_file_atomic(path, buf);
    if (total && free_b < RESERVE_BYTES)
        set_drive_stop("the drive is full");
}

static void env_dir(const char *key, char *d, size_t n)
{
    const char *v = getenv(key);
    if (v && *v)
        snprintf(d, n, "%s", v);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    env_dir("PINDI_RUN_DIR", run_dir, sizeof run_dir);
    env_dir("PINDI_REC_MOUNT", mount_dir, sizeof mount_dir);
    snprintf(rec_dir, sizeof rec_dir, "%s/PiNDI", mount_dir);
    read_serial();
    rec_kbps = atoi(getenv("PINDI_REC_KBPS") ? getenv("PINDI_REC_KBPS") : "0");
    if (rec_kbps < 0 || rec_kbps > 25000)
        rec_kbps = 0;
    hwenc_find();

    static struct rec recs[MAX_IN];
    int nrec = 0;
    const char *on = getenv("PINDI_REC");
    bool off = on && !strcmp(on, "0");
    for (int n = 1; n <= MAX_IN && !off; n++) {
        char path[192];
        snprintf(path, sizeof path, "%s/in%d.rec", run_dir, n);
        unlink(path);
        if (strcmp(icfg(n, "ENABLED", "0"), "1") || !*icfg(n, "DEVICE", "") || !strcmp(icfg(n, "RECORD", "1"), "0"))
            continue;
        struct rec *r = &recs[nrec++];
        memset(r, 0, sizeof *r);
        r->n = n;
        char def[96];
        if (n == 1)
            snprintf(def, sizeof def, "IN_%s", serial);
        else
            snprintf(def, sizeof def, "IN_%s_%d", serial, n);
        snprintf(r->name, sizeof r->name, "%s", icfg(n, "NAME", def));
        r->audio_on = strcasecmp(icfg(n, "AUDIO", "auto"), "off") != 0;
        r->mux.audio = r->audio_on;
        memcpy(r->mux.name, r->name, sizeof r->mux.name);
        r->w.fd = -1;
        pthread_mutex_init(&r->w.mu, NULL);
        pthread_cond_init(&r->w.cv, NULL);
        r->w.q = malloc(QUEUE_BYTES);
        if (!r->w.q || pthread_create(&r->w.thr, NULL, writer_thread, &r->w)) {
            LOG("input %d: out of memory", n);
            nrec--;
        }
    }
    const char *state = off ? "off" : !nrec ? "no input to record" : !*enc_dev ?
                        "cannot record: needs the hardware H.264 encoder of a Pi 3 or 4" : "ready";
    struct statvfs sv;
    if (!statvfs(mount_dir, &sv))
        LOG("drive at %s: %.1f GB free of %.1f GB; %s", mount_dir, (double)sv.f_bavail * sv.f_frsize / 1e9,
            (double)sv.f_blocks * sv.f_frsize / 1e9,
            off ? "recording is off (PINDI_REC=0)" : !nrec ? "no input to record" : "recording");
    if (!*enc_dev && nrec)
        LOG("cannot record: no hardware H.264 encoder (a Pi 5 has none)");
    for (int i = 0; i < nrec; i++)
        if (pthread_create(&recs[i].thr, NULL, rec_thread, &recs[i]))
            LOG("input %d: cannot start", recs[i].n);
    while (running) {
        drive_status(nrec, state);
        for (int i = 0; i < 50 && running; i++)
            usleep(100000);
    }
    for (int i = 0; i < nrec; i++) {
        if (recs[i].thr)
            pthread_join(recs[i].thr, NULL);
        pthread_mutex_lock(&recs[i].w.mu);
        recs[i].w.quit = true;
        pthread_cond_broadcast(&recs[i].w.cv);
        pthread_mutex_unlock(&recs[i].w.mu);
        pthread_join(recs[i].w.thr, NULL);
        char path[192];
        snprintf(path, sizeof path, "%s/in%d.rec", run_dir, recs[i].n);
        unlink(path);
    }
    char path[192];
    snprintf(path, sizeof path, "%s/rec.status", run_dir);
    unlink(path);
    LOG("stopped");
    return 0;
}
