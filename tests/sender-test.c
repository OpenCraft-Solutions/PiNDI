/* Sender test without a capture device: the decode workers (worker_frame) turn captured frames into this device's
 * own display picture (the local feed) and NDI's, and publish them in order. Raw UYVY and YUYV, MJPEG at 4:2:2 and
 * 4:2:0, damaged frames, frames nobody takes, and a black picture. Then the tally: TSL UMD messages, and from fake switchers over NDI, UDP and TCP.
 * And the TVs' remote buttons from decoders, over NDI, SRT and this device's socket, to a fake cec-client and to
 * the Bluetooth remote's socket.
 * Every module is included here, as one unit, so the test can reach the sender's internal (static) parts: a new
 * module goes in this list too. */
#define main sender_main
#define BT_REMOTE_SOCKET "/tmp/pindi-bt-test.sock"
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
#include "../agent/sender/cec_out.c"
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
#include "../agent/sender/tally.c"
#include "../agent/sender/tally_net.c"
#include "../agent/sender/thumb.c"
#include "../agent/sender/ts_mux.c"
#include "../agent/sender/tsl.c"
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

/* TSL UMD: what the messages say, one letter per display: address, then P(rogram), V (preview) or - . */
static char told[256];
static void tell(void *ctx, int address, int tally)
{
    (void)ctx;
    size_t k = strlen(told);
    snprintf(told + k, sizeof told - k, "%d%c ", address, "-VP"[tally]);
}

static const char *datagram(const void *p, size_t n, int v31_program)
{
    static struct tsl t;
    t = (struct tsl){ .fn = tell, .v31_program = v31_program };
    told[0] = 0;
    tsl_datagram(&t, p, n);
    return told;
}

/* As a TCP stream, in pieces of this size. */
static const char *stream(const void *p, size_t n, size_t piece)
{
    static struct tsl t;
    t = (struct tsl){ .fn = tell, .v31_program = 2 };
    told[0] = 0;
    for (size_t i = 0; i < n; i += piece)
        tsl_stream(&t, (const uint8_t *)p + i, n - i < piece ? n - i : piece);
    return told;
}

#define V31(a, c) a c "CAM 1           "
#define V4(a, c, l) V31(a, c) "\x10\x02" l "\x00"
#define SAYS(want, got) CHECK(!strcmp(got, want), "TSL: %s: \"%s\"", #got, told)
static void test_tsl(void)
{
    static const char p[] = V31("\x83", "\x32"), v[] = V31("\x83", "\x31"), two[] = V31("\x83", "\x30") V31("\x84", "\x33"),
        v4[] = V4("\x83", "\x30", "\x10") V4("\x84", "\x30", "\x02") V4("\x85", "\x30", "\x0c"),
        a126[] = V31("\xfe", "\x02"), cmd[] = V31("\x83", "\x72"),
        /* V5.0: screen 0, display 3 red right lamp "CAM", display 254 green text lamp, no name */
        v5[] = "\x13\x00\x00\x00\x00\x00" "\x03\x00\xc1\x00\x03\x00" "CAM" "\xfe\x00\xc8\x00\x00\x00",
        w5[] = "\xfe\x02\x13\x00\x00\x00\x00\x00" "\x03\x00\xc1\x00\x03\x00" "CAM" "\xfe\xfe\x00\xc8\x00\x00\x00",
        all[] = "\x0a\x00\x00\x00\x00\x00" "\xff\xff\x30\x00\x00\x00",
        /* one display with a 4-letter name: 18 bytes with the wrapping, as a V3.1 message */
        w18[] = "\xfe\x02\x0e\x00\x00\x00\x00\x00" "\x03\x00\x01\x00\x04\x00" "CAM1",
        bad5[] = "\x0a\x00\x00\x00\x00\x00" "\x03\x00\x01\x00\xff\xff";
#define N(x) x, sizeof x - 1
    SAYS("3P ", datagram(N(p), 2));
    SAYS("3V ", datagram(N(v), 2));
    SAYS("3V ", datagram(N(p), 1));
    SAYS("3P ", datagram(N(v), 1));
    SAYS("3- 4P ", datagram(N(two), 2));
    SAYS("3P 4V 5P ", datagram(N(v4), 2));
    SAYS("126P ", datagram(N(a126), 2));
    SAYS("", datagram(N(cmd), 2));
    SAYS("", datagram(p, 17, 2));
    SAYS("3P 254V ", datagram(N(v5), 2));
    SAYS("3P 254V ", datagram(N(w5), 2));
    SAYS("65535P ", datagram(N(all), 2));
    SAYS("3P ", datagram(N(bad5), 2));
    static char x18[18];
    memcpy(x18, w18, 18);
    SAYS("3P ", datagram(x18, 18, 2));
    SAYS("3- 4P ", stream(N(two), 1));
    SAYS("3- 4P ", stream(N(two), 100));
    SAYS("3P 4V 5P ", stream(N(v4), 100));
    SAYS("3P 254V ", stream(N(w5), 1));
    SAYS("3P 254V ", stream(N(w5), 7));
    stream(N(v4), 1); /* the plain part is told first, then its colours */
    CHECK(strstr(told, "3P ") && strstr(told, "4V ") && strstr(told, "5P "), "TSL: V4.0 byte by byte: \"%s\"", told);
    static struct tsl t;
    t = (struct tsl){ .fn = tell, .v31_program = 2 };
    unsigned seed = 1;
    for (int i = 0; i < 200000; i++) { /* noise, with many DLEs: only that it survives */
        uint8_t r[80];
        size_t n = (size_t)(rand_r(&seed) % (int)sizeof r);
        for (size_t k = 0; k < n; k++)
            r[k] = rand_r(&seed) % 5 ? (uint8_t)rand_r(&seed) : rand_r(&seed) % 2 ? DLE : STX;
        told[0] = 0;
        if (i % 2)
            tsl_stream(&t, r, n);
        else
            tsl_datagram(&t, r, n);
    }
    CHECK(true, "TSL: 200000 pieces of noise");
}

/* A switcher (fake) that changes the tally while the thread waits for it. */
static int fake_prog, fake_prev, fake_conns;
static bool fake_tally(NDIlib_send_instance_t s, NDIlib_tally_t *t, uint32_t ms)
{
    (void)s;
    for (uint32_t i = 0; i < ms; i++) {
        if (t->on_program != !!LOAD(fake_prog) || t->on_preview != !!LOAD(fake_prev)) {
            t->on_program = LOAD(fake_prog);
            t->on_preview = LOAD(fake_prev);
            return true;
        }
        usleep(1000);
    }
    return false;
}
static int fake_connections(NDIlib_send_instance_t s, uint32_t ms) { (void)s; (void)ms; return LOAD(fake_conns); }

static int tally_after(int ms)
{
    usleep(ms * 1000);
    return LOAD(in.tally);
}

static void test_tally(void)
{
    CHECK(led_colour(TALLY_PROGRAM, false) == LED_RED && led_colour(TALLY_PREVIEW, true) == LED_GREEN &&
              led_colour(TALLY_NONE, false) == LED_BLUE && led_colour(TALLY_NONE, true) == -1,
          "tally light: red on air, green on preview, blue without a picture, else off");
    memset(&in, 0, sizeof in);
    in.n = 1;
    pthread_mutex_init(&in.lock, NULL);
    setenv("PINDI_IN1_LED_RED", "17", 1);
    setenv("PINDI_IN1_LED_GREEN", "99", 1);
    setenv("PINDI_IN1_LED_COMMON", "anode", 1);
    setenv("PINDI_IN1_TALLY", "3", 1);
    tally_settings(&in);
    CHECK(in.led_pin[0] == 17 && in.led_pin[1] == -1 && in.led_pin[2] == -1 && in.led_anode && in.tally_address == 3,
          "tally light: settings, a wrong pin left out");
    in.led_pin[0] = -1; /* no pins are touched here */
    static NDIlib_v6 fake;
    fake.send_get_tally = fake_tally;
    fake.send_get_no_connections = fake_connections;
    ndi = &fake;
    in.send = (NDIlib_send_instance_t)&fake;
    STORE(fake_conns, 1);
    pthread_t thr;
    pthread_create(&thr, NULL, tally_thread, &in);
    CHECK(tally_after(50) == TALLY_NONE, "tally: none");
    STORE(fake_prev, 1);
    CHECK(tally_after(60) == TALLY_PREVIEW, "tally: preview, at once");
    STORE(fake_prog, 1);
    CHECK(tally_after(60) == TALLY_PROGRAM, "tally: on air, at once");
    STORE(fake_conns, 0);
    CHECK(tally_after(400) == TALLY_NONE, "tally: none once the switcher is gone");

    /* A switcher on the network: a free port, over UDP, then TCP. */
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    int probe = socket(AF_INET, SOCK_DGRAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
    char port[8];
    if (bind(probe, (struct sockaddr *)&a, al) || getsockname(probe, (struct sockaddr *)&a, &al))
        a.sin_port = 0;
    snprintf(port, sizeof port, "%d", ntohs(a.sin_port));
    setenv("PINDI_TALLY_PORT", port, 1);
    CHECK(!tally_net_start(&in, 1) && strstr(in.tally_why, "something else uses its port"), "tally port taken: %s",
          in.tally_why);
    close(probe);
    setenv("PINDI_TALLY_FROM", "192.0.2.1", 1);
    CHECK(tally_net_start(&in, 1), "tally from the network: on");
    sendto(u, V31("\x83", "\x32"), 18, 0, (struct sockaddr *)&a, al);
    CHECK(tally_after(100) == TALLY_NONE, "another sender than the switcher set up: ignored");
    running = 0;
    tally_net_stop();
    pthread_join(thr, NULL);
    running = 1;
    unsetenv("PINDI_TALLY_FROM");
    tally_net_start(&in, 1);
    pthread_create(&thr, NULL, tally_thread, &in);
    sendto(u, V31("\x84", "\x32"), 18, 0, (struct sockaddr *)&a, al);
    CHECK(tally_after(60) == TALLY_NONE, "UDP: another address: ignored");
    sendto(u, V31("\x83", "\x32"), 18, 0, (struct sockaddr *)&a, al);
    CHECK(tally_after(60) == TALLY_PROGRAM, "UDP: on air, at once");
    sendto(u, V31("\x83", "\x30"), 18, 0, (struct sockaddr *)&a, al);
    CHECK(tally_after(60) == TALLY_NONE, "UDP: off");
    if (connect(c, (struct sockaddr *)&a, al) || send(c, V31("\x83", "\x31"), 18, 0) != 18)
        perror("tcp");
    CHECK(tally_after(60) == TALLY_PREVIEW, "TCP: preview, at once");
    close(c);
    CHECK(tally_after(60) == TALLY_PREVIEW, "TCP: kept once the connection is closed");
    STORE(fake_conns, 1);
    CHECK(tally_after(400) == TALLY_PROGRAM, "on air over NDI wins over preview from the network");
    close(u);
    running = 0;
    tally_net_stop();
    pthread_join(thr, NULL);
    ndi = NULL;
}

/* HDMI-CEC: a cec-client (fake) that writes down what it is told, and buttons from decoders. */
#define BTN(m) "<pindi_cec version=\"1\" message=\"" m "\"/>"
static char cec_dir[] = "/tmp/pindi-cec-XXXXXX";

static int parsed(const char *s)
{
    uint8_t msg[16];
    return cec_parse(s, strlen(s), msg);
}

static const char *cec_log(void)
{
    static char buf[8192];
    char path[64];
    snprintf(path, sizeof path, "%s/log", cec_dir);
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    buf[n] = 0;
    if (f)
        fclose(f);
    return buf;
}

static bool cec_told(const char *what)
{
    for (int i = 0; i < 150; i++, usleep(20000))
        if (strstr(cec_log(), what))
            return true;
    return false;
}

static bool cec_is(const char *what)
{
    for (int i = 0; i < 150; i++, usleep(20000)) {
        pthread_mutex_lock(&in.lock);
        bool is = strstr(in.cec_state, what) != NULL;
        pthread_mutex_unlock(&in.lock);
        if (is)
            return true;
    }
    return false;
}

static char *fake_md; /* the next metadata from a receiver */
static NDIlib_frame_type_e fake_send_capture(NDIlib_send_instance_t s, NDIlib_metadata_frame_t *md, uint32_t ms)
{
    (void)s;
    (void)ms;
    char *p = __atomic_exchange_n(&fake_md, NULL, __ATOMIC_ACQ_REL);
    if (!p)
        return NDIlib_frame_type_none;
    md->p_data = p;
    return NDIlib_frame_type_metadata;
}
static void fake_free_md(NDIlib_send_instance_t s, const NDIlib_metadata_frame_t *md) { (void)s; (void)md; }

static void cec_local(const char *m)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = RUN_DIR "/in1.cec" };
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (sendto(fd, m, strlen(m), 0, (struct sockaddr *)&a, sizeof a) < 0)
        perror(a.sun_path);
    close(fd);
}

static void test_cec(void)
{
    CHECK(parsed(BTN("44:01")) == 2 && parsed(BTN("45")) == 1 && parsed(BTN("41:24")) == 2 &&
              parsed(BTN("42:03")) == 2 && parsed(BTN("44:67:01:02")) == 4,
          "cec: buttons, their release, play and deck control are taken");
    CHECK(!parsed(BTN("44:40")) && !parsed(BTN("44:41")) && !parsed(BTN("44:43")) && !parsed(BTN("44:6c")) &&
              !parsed(BTN("44:34")) && !parsed(BTN("44:69")), "cec: power, volume, mute and input selection never");
    CHECK(!parsed(BTN("36")) && !parsed(BTN("04")) && !parsed(BTN("82:10:00")) && !parsed(BTN("44")) &&
              !parsed(BTN("45:01")), "cec: no other message (standby, active source, ...)");
    CHECK(!parsed("") && !parsed(BTN("")) && !parsed(BTN("44:01\n36")) && !parsed(BTN("44:1")) &&
              !parsed(CEC_OFFER) && !parsed("<pindi_cec version=\"1\" message=\"44:01") &&
              !parsed("<pindi_cec version=\"1\" message=\"44:") &&
              !parsed(BTN("44:67:01:02:03:04:05:06:07:08:09:0a:0b:0c:0d:0e")), "cec: malformed ones are refused");

    char path[128], env[4096];
    if (!mkdtemp(cec_dir) || (mkdir(RUN_DIR, 0755) && errno != EEXIST)) {
        CHECK(false, "cec: no folder for the test: %s", strerror(errno));
        return;
    }
    snprintf(path, sizeof path, "%s/cec-client", cec_dir);
    FILE *f = fopen(path, "w");
    fprintf(f, "#!/bin/sh\necho \"args $*\" >> %s/log\necho 'waiting for input'\n"
               "while read -r l; do echo \"$l\" >> %s/log\n"
               "[ \"$l\" = 'tx 0f:85' ] && printf 'TRAFFIC: [  12]\\t>> 8f:82:10:00\\n'\ndone\n", cec_dir, cec_dir);
    fchmod(fileno(f), 0755);
    fclose(f);
    char *keep = strdup(getenv("PATH"));
    snprintf(env, sizeof env, "%s:%s", cec_dir, keep);
    setenv("PATH", env, 1);

    memset(&in, 0, sizeof in);
    in.n = 1;
    pthread_mutex_init(&in.lock, NULL);
    in.remote = REMOTE_CEC;
    snprintf(in.cec_dev, sizeof in.cec_dev, "/nonexistent/adapter");
    static NDIlib_v6 fake;
    fake.send_capture = fake_send_capture;
    fake.send_free_metadata = fake_free_md;
    ndi = &fake;
    in.send = (NDIlib_send_instance_t)&fake;
    pthread_t thr;
    pthread_create(&thr, NULL, cec_thread, &in);
    CHECK(cec_is("not connected"), "cec: no adapter: \"%s\"", in.cec_state);
    running = 0;
    pthread_join(thr, NULL);
    running = 1;

    bool srt_ok = srt_open(&in.s, 1, "srt://:19471", "CAM", false);
    snprintf(in.cec_dev, sizeof in.cec_dev, "/dev/null"); /* stands in for the adapter */
    pthread_create(&thr, NULL, cec_thread, &in);
    CHECK(cec_is("CEC address 8"), "cec: the device's address from what it says: \"%s\"", in.cec_state);
    CHECK(cec_told("args -t x -o PiNDI -d 9 /dev/null"), "cec: cec-client is started on the adapter, as a TV");
    cec_local(BTN("44:40"));
    cec_local(BTN("44:01"));
    cec_local(BTN("45"));
    CHECK(cec_told("tx 08:45") && strstr(cec_log(), "tx 08:44:01\ntx 08:45\n") && !strstr(cec_log(), "44:40"),
          "cec: a button from this device's display, and its release; power is not passed on");
    __atomic_store_n(&fake_md, (char *)BTN("44:02"), __ATOMIC_RELEASE);
    CHECK(cec_told("tx 08:44:02"), "cec: a button over NDI");
    if (srt_ok) {
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(19471),
                                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        int c = -1, k = -1;
        for (int i = 0; i < 50 && k < 0; i++) { /* (until the sender listens) */
            c = srt.create_socket();
            k = srt.connect(c, (struct sockaddr *)&a, sizeof a);
            if (k < 0) {
                srt.close(c);
                usleep(50000);
            }
        }
        const char *m = BTN("44:03");
        bool sent = k >= 0 && srt.sendmsg2(c, m, (int)strlen(m), NULL) == (int)strlen(m);
        CHECK(sent && cec_told("tx 08:44:03"), "cec: a button over an SRT receiver's connection");
        if (k >= 0)
            srt.close(c);
    } else {
        CHECK(false, "cec: the sender can't listen for SRT: %s", in.s.state);
    }
    size_t before = strlen(cec_log());
    for (int i = 0; i < 200; i++) /* a flood of different buttons */
        cec_local(i % 2 ? BTN("44:04") : BTN("44:05"));
    cec_local(BTN("45"));
    for (int i = 0; i < 100 && !strstr(cec_log() + before, "tx 08:45\n"); i++)
        usleep(20000);
    size_t sent = (strlen(cec_log()) - before) / strlen("tx 08:44:04\n");
    CHECK(sent >= 5 && sent <= 2 * CEC_PER_SECOND + 2, "cec: a flood is held back (%zu of 200 sent)", sent);
    CHECK(strstr(cec_log() + before, "tx 08:45\n"), "cec: but the release comes through");
    running = 0;
    pthread_join(thr, NULL);
    CHECK(access(RUN_DIR "/in1.cec", F_OK), "cec: its socket is gone at the end");
    srt_close(&in.s);
    running = 1;
    setenv("PATH", "/nonexistent", 1);
    pthread_create(&thr, NULL, cec_thread, &in);
    CHECK(cec_is("not installed"), "cec: without cec-client: \"%s\"", in.cec_state);
    running = 0;
    pthread_join(thr, NULL);
    running = 1;
    setenv("PATH", keep, 1);
    free(keep);
    unlink(path);
    snprintf(path, sizeof path, "%s/log", cec_dir);
    unlink(path);
    rmdir(cec_dir);

    /* The Bluetooth remote: the same buttons, as "key ..." to its socket; no cec-client. */
    in.remote = REMOTE_BT;
    unlink(BT_REMOTE_SOCKET);
    pthread_create(&thr, NULL, cec_thread, &in);
    CHECK(cec_is("Bluetooth remote"), "bluetooth: ready: \"%s\"", in.cec_state);
    cec_local(BTN("44:01"));
    CHECK(cec_is("not running"), "bluetooth: its service not there: \"%s\"", in.cec_state);
    struct sockaddr_un ba = { .sun_family = AF_UNIX, .sun_path = BT_REMOTE_SOCKET };
    int bs = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct timeval tv = { .tv_sec = 2 };
    setsockopt(bs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    bool bound = !bind(bs, (struct sockaddr *)&ba, sizeof ba);
    usleep(200000); /* (past the 150 ms in which the same button again counts as held) */
    cec_local(BTN("44:40"));
    cec_local(BTN("44:01"));
    cec_local(BTN("45"));
    char got[2][64] = { "", "" };
    for (int i = 0; i < 2; i++) {
        ssize_t n = bound ? recv(bs, got[i], sizeof got[i] - 1, 0) : -1;
        got[i][n > 0 ? n : 0] = 0;
    }
    CHECK(bound && !strcmp(got[0], "key 44:01") && !strcmp(got[1], "key 45"),
          "bluetooth: a button and its release go to the remote, power doesn't (\"%s\", \"%s\")", got[0], got[1]);
    CHECK(cec_is("passing buttons"), "bluetooth: says so: \"%s\"", in.cec_state);
    __atomic_store_n(&fake_md, (char *)BTN("44:02"), __ATOMIC_RELEASE);
    ssize_t n = bound ? recv(bs, got[0], sizeof got[0] - 1, 0) : -1;
    got[0][n > 0 ? n : 0] = 0;
    CHECK(!strcmp(got[0], "key 44:02"), "bluetooth: a button over NDI (\"%s\")", got[0]);
    running = 0;
    pthread_join(thr, NULL);
    running = 1;
    close(bs);
    unlink(BT_REMOTE_SOCKET);
    in.remote = REMOTE_OFF;
    ndi = NULL;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN); /* as the sender's main() */
    setvbuf(stdout, NULL, _IOLBF, 0);
    test_raw();
    test_mjpeg();
    test_tsl();
    test_cec();
    test_tally(); /* the last: it stops the sender's threads */
    printf("%s: %d failure%s\n", fails ? "FAILED" : "PASSED", fails, fails == 1 ? "" : "s");
    return fails != 0;
}
