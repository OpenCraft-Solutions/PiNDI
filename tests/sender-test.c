/* Sender test without a capture device: the decode workers (worker_frame) turn captured frames into this device's
 * own display picture (the local feed) and NDI's, and publish them in order. Raw UYVY and YUYV, MJPEG at 4:2:2 and
 * 4:2:0, damaged frames, frames nobody takes, and a black picture.
 * Every module is included here, as one unit, so the test can reach the sender's internal (static) parts: a new
 * module goes in this list too. */
#define main sender_main
#include "../agent/sender/alt_send.c"
#include "../agent/sender/audio.c"
#include "../agent/sender/audio_card.c"
#include "../agent/sender/audio_clock.c"
#include "../agent/sender/audio_dev.c"
#include "../agent/sender/audio_report.c"
#include "../agent/sender/black.c"
#include "../agent/sender/camera_ctrl.c"
#include "../agent/sender/cap_frame.c"
#include "../agent/sender/cap_open.c"
#include "../agent/sender/cap_report.c"
#include "../agent/sender/cap_start.c"
#include "../agent/sender/capture.c"
#include "../agent/sender/capture_mode.c"
#include "../agent/sender/common.c"
#include "../agent/sender/csi.c"
#include "../agent/sender/csi_graph.c"
#include "../agent/sender/deflicker.c"
#include "../agent/sender/device.c"
#include "../agent/sender/df_turn.c"
#include "../agent/sender/eval_watch.c"
#include "../agent/sender/hwenc.c"
#include "../agent/sender/hwenc_send.c"
#include "../agent/sender/hx_step.c"
#include "../agent/sender/input_thread.c"
#include "../agent/sender/local_feed.c"
#include "../agent/sender/main.c"
#include "../agent/sender/ndi_send.c"
#include "../agent/sender/pixel.c"
#include "../agent/sender/rtp_out.c"
#include "../agent/sender/rtp_packet.c"
#include "../agent/sender/rtp_send.c"
#include "../agent/sender/srt.c"
#include "../agent/sender/srt_lib.c"
#include "../agent/sender/srt_peer.c"
#include "../agent/sender/srt_send.c"
#include "../agent/sender/srt_url.c"
#include "../agent/sender/status.c"
#include "../agent/sender/thumb.c"
#include "../agent/sender/ts_mux.c"
#include "../agent/sender/worker.c"
#include "../agent/sender/worker_mjpeg.c"
#include "../agent/sender/worker_publish.c"
#include "../agent/sender/worker_raw.c"
#undef main

#define W 64
#define H 32

static int fails;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); fails++; } putchar('\n'); } while (0)

static struct input in;
static struct pipeline pl;
static struct worker wk;

/* A fresh input with a local feed, and a pipeline for frames of this format, as run_device sets them up. */
static void setup(uint32_t fourcc)
{
    memset(&in, 0, sizeof in);
    in.n = 1;
    in.thumb_ms = now_ms(); /* no preview due */
    pthread_mutex_init(&in.lock, NULL);
    in.lf = calloc(1, sizeof *in.lf);
    in.lf->slot_size = W * H * 2;
    in.lf_frames = calloc(LOCAL_SLOTS, W * H * 2);
    memset(&pl, 0, sizeof pl);
    pl = (struct pipeline){ .in = &in, .next = 1, .df_next = 1, .pending = -1, .enc = { .fd = -1 }, .alt = { .fd = -1 } };
    pthread_mutex_init(&pl.mu, NULL);
    pthread_cond_init(&pl.cv, NULL);
    pl.m = (struct mode){ .fourcc = fourcc, .w = W, .h = H, .num = 1, .den = 30, .bpl = W * 2 };
    pl.nw = 1;
    pl.out_stride = W * 2;
    for (int i = 0; i < NOUT; i++)
        pl.out[i] = calloc(1, W * H * 4);
    memset(&wk, 0, sizeof wk);
    wk.pl = &pl;
    wk.tj = tjInitDecompress();
}

static void teardown(void)
{
    for (int i = 0; i < NOUT; i++)
        free(pl.out[i]);
    tjDestroy(wk.tj);
    free(wk.planes);
    free(in.lf_frames);
    free(in.lf);
}

/* Frame seq through a worker: src (len bytes), for NDI and/or this device's display. */
static void decode(uint64_t seq, const uint8_t *src, size_t len, bool ndi, bool local)
{
    free(wk.src);
    wk.src = malloc(len ? len : 1);
    memcpy(wk.src, src, len);
    wk.len = len;
    wk.cap = len;
    wk.seq = seq;
    wk.time = 1000 + (int64_t)seq;
    wk.ndi = ndi;
    wk.local = local;
    wk.busy = true;
    if (!wk.planes)
        wk.planes = malloc(W * H * 2);
    worker_frame(&wk);
}

/* A W x H JPEG of one colour (RGB), subsampled as sub. */
static uint8_t *jpeg(int r, int g, int b, int sub, unsigned long *len)
{
    uint8_t rgb[W * H * 3];
    for (int i = 0; i < W * H; i++) {
        rgb[i * 3] = (uint8_t)r;
        rgb[i * 3 + 1] = (uint8_t)g;
        rgb[i * 3 + 2] = (uint8_t)b;
    }
    tjhandle t = tjInitCompress();
    uint8_t *j = NULL;
    *len = 0;
    tjCompress2(t, rgb, W, W * 3, H, TJPF_RGB, &j, len, sub, 95, 0);
    tjDestroy(t);
    return j;
}

static const uint8_t *slot_of(uint64_t seq)
{
    return in.lf_frames + (size_t)(seq % LOCAL_SLOTS) * in.lf->slot_size;
}

static void test_raw(void)
{
    uint8_t f[W * H * 2];
    for (int i = 0; i < W * H * 2; i += 4) { /* UYVY: U 100, Y 50, V 200, Y 60 */
        f[i] = 100;
        f[i + 1] = 50;
        f[i + 2] = 200;
        f[i + 3] = 60;
    }
    setup(V4L2_PIX_FMT_UYVY);
    decode(1, f, sizeof f, true, true);
    const uint8_t *p = slot_of(1);
    CHECK(LOAD(in.lf->seq) == 1 && LOAD(in.lf->slot_seq[1]) == 1 && in.lf->fmt == LOCAL_422P &&
              in.lf->slot_time[1] == 1001,
          "raw UYVY: published to the local feed as frame 1 (4:2:2, its capture time)");
    CHECK(p[0] == 50 && p[1] == 60 && p[W * H] == 100 && p[W * H + W * H / 2] == 200,
          "raw UYVY: the local feed's planes (Y %d %d, U %d, V %d)", p[0], p[1], p[W * H], p[W * H + W * H / 2]);
    CHECK(pl.pending == 0 && pl.ostate[0] == O_PENDING && pl.pframe.FourCC == NDIlib_FourCC_video_type_UYVY &&
              pl.pframe.line_stride_in_bytes == W * 2 && !memcmp(pl.out[0], f, sizeof f) && pl.out_time[0] == 1001,
          "raw UYVY: to NDI as it came");
    CHECK(pl.frames == 1 && pl.damaged == 0 && pl.next == 2 && !wk.busy, "raw UYVY: counted, the next frame's turn");

    decode(2, f, sizeof f, true, false);
    CHECK(pl.pending == 1 && pl.ostate[0] == O_FREE && pl.ostate[1] == O_PENDING && LOAD(in.lf->seq) == 1,
          "a newer frame for NDI replaces the one still waiting; not for the local feed when it isn't shown");
    for (int i = 0; i < NOUT; i++)
        pl.ostate[i] = O_SENDING;
    pl.pending = -1;
    decode(3, f, sizeof f, true, true);
    CHECK(pl.pending == -1 && LOAD(in.lf->seq) == 3, "NDI's buffers all busy: the local feed only");
    decode(4, f, sizeof f - 1000, true, true);
    CHECK(pl.damaged == 1 && LOAD(in.lf->seq) == 3 && pl.next == 5, "a short raw frame: damaged, not published");
    for (int i = 0; i < NOUT; i++)
        pl.ostate[i] = O_FREE;
    int frames = pl.frames;
    decode(5, f, sizeof f, false, false);
    CHECK(pl.frames == frames && pl.next == 6 && pl.pending == -1, "nobody takes it: skipped, its turn passed on");
    teardown();

    for (int i = 0; i < W * H * 2; i += 4) { /* YUYV: Y 50, U 100, Y 60, V 200 */
        f[i] = 50;
        f[i + 1] = 100;
        f[i + 2] = 60;
        f[i + 3] = 200;
    }
    setup(V4L2_PIX_FMT_YUYV);
    decode(1, f, sizeof f, true, true);
    p = slot_of(1);
    const uint8_t *o = pl.out[0];
    CHECK(p[0] == 50 && p[1] == 60 && p[W * H] == 100 && o[0] == 100 && o[1] == 50 && o[2] == 200 && o[3] == 60,
          "raw YUYV: planes for the local feed, UYVY for NDI");
    teardown();
}

static void test_mjpeg(void)
{
    unsigned long len;
    uint8_t *j = jpeg(200, 200, 200, TJSAMP_422, &len);
    setup(V4L2_PIX_FMT_MJPEG);
    decode(1, j, len, true, true);
    const uint8_t *p = slot_of(1);
    /* Full range 200 -> video range 16 + 200 * 219 / 255 = 188 */
    CHECK(in.lf->fmt == LOCAL_422P && p[0] >= 186 && p[0] <= 190 && p[W * H] >= 126 && p[W * H] <= 130,
          "MJPEG 4:2:2: to the local feed in video range (Y %d, U %d)", p[0], p[W * H]);
    CHECK(pl.pframe.FourCC == NDIlib_FourCC_video_type_UYVY && pl.out[0][1] == p[0] && pl.out[0][0] == p[W * H],
          "MJPEG 4:2:2: UYVY for NDI");
    CHECK(!wk.dark && !pl.black_since, "a grey picture is not dark");
    teardown();
    tjFree(j);

    j = jpeg(0, 0, 0, TJSAMP_420, &len);
    setup(V4L2_PIX_FMT_MJPEG);
    decode(1, j, len, true, true);
    p = slot_of(1);
    CHECK(in.lf->fmt == LOCAL_420P && p[0] >= 15 && p[0] <= 17, "MJPEG 4:2:0: to the local feed (Y %d)", p[0]);
    CHECK(pl.pframe.FourCC == NDIlib_FourCC_video_type_I420 && pl.pframe.line_stride_in_bytes == W &&
              !memcmp(pl.out[0], p, W * H * 3 / 2),
          "MJPEG 4:2:0: as I420 for NDI (the same layout)");
    CHECK(wk.dark && pl.black_since == 1001, "a black picture: dark, from its capture time");
    uint8_t *g = jpeg(200, 200, 200, TJSAMP_420, &len);
    decode(2, g, len, true, true);
    CHECK(!pl.black_since, "the picture again: no longer black");
    decode(3, g, len / 2, true, true);
    CHECK(pl.damaged == 1 && LOAD(in.lf->seq) == 2, "a truncated JPEG: damaged, not published");
    teardown();
    tjFree(j);
    tjFree(g);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    test_raw();
    test_mjpeg();
    printf("%s: %d failure%s\n", fails ? "FAILED" : "PASSED", fails, fails == 1 ? "" : "s");
    return fails != 0;
}
