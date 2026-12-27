/* Mixer test without a Pi: the player (agent/player) with a fake NDI library (sources sending solid-colour frames)
 * and outputs backed by plain memory instead of DRM buffers. The main thread's display work does not run: frames
 * collect as "ready" in each output's pool, and the test reads them there. At the end, an output without a mixer
 * role plays its own stream (receiver.c): switches, the backup, searching.
 * Every module is included here, as one unit, so the test can reach the player's internal (static) parts: a new
 * module goes in this list too. */
#define main player_main
#include "../agent/player/adec.c"
#include "../agent/player/gpu_scanout.c"
#include "../agent/player/mav_assign.c"
#include "../agent/player/mav_capture.c"
#include "../agent/player/mav_connect.c"
#include "../agent/player/mav_fade.c"
#include "../agent/player/mav_health.c"
#include "../agent/player/mav_idle.c"
#include "../agent/player/mav_overlay.c"
#include "../agent/player/mav_program.c"
#include "../agent/player/mav_setup.c"
#include "../agent/player/audio_out.c"
#include "../agent/player/audio_play.c"
#include "../agent/player/buffer.c"
#include "../agent/player/cec.c"
#include "../agent/player/codec_probe.c"
#include "../agent/player/common.c"
#include "../agent/player/configure_output.c"
#include "../agent/player/deck.c"
#include "../agent/player/deck_draw.c"
#include "../agent/player/deck_layout.c"
#include "../agent/player/deck_mirabox.c"
#include "../agent/player/deck_side.c"
#include "../agent/player/deck_thread.c"
#include "../agent/player/device.c"
#include "../agent/player/display.c"
#include "../agent/player/forward.c"
#include "../agent/player/frame.c"
#include "../agent/player/h264_rx.c"
#include "../agent/player/h264_sps.c"
#include "../agent/player/hwdec.c"
#include "../agent/player/hwdec_capture.c"
#include "../agent/player/hwdec_stream.c"
#include "../agent/player/image.c"
#include "../agent/player/kms_prop.c"
#include "../agent/player/latency.c"
#include "../agent/player/local_input.c"
#include "../agent/player/local_play.c"
#include "../agent/player/main.c"
#include "../agent/player/mix_av.c"
#include "../agent/player/mix_compose.c"
#include "../agent/player/mix_rx.c"
#include "../agent/player/mix_keys.c"
#include "../agent/player/mix_sources.c"
#include "../agent/player/mix_state.c"
#include "../agent/player/mixer_start.c"
#include "../agent/player/modes.c"
#include "../agent/player/multiview.c"
#include "../agent/player/mv_draw.c"
#include "../agent/player/mv_frames.c"
#include "../agent/player/mv_receive.c"
#include "../agent/player/mv_setup.c"
#include "../agent/player/mv_text.c"
#include "../agent/player/ndi_lib.c"
#include "../agent/player/ndi_out.c"
#include "../agent/player/osd.c"
#include "../agent/player/output.c"
#include "../agent/player/output_power.c"
#include "../agent/player/output_service.c"
#include "../agent/player/overlay_blend.c"
#include "../agent/player/overlay_plane.c"
#include "../agent/player/overlay_rx.c"
#include "../agent/player/pacing.c"
#include "../agent/player/play_watch.c"
#include "../agent/player/plane.c"
#include "../agent/player/receiver.c"
#include "../agent/player/remote.c"
#include "../agent/player/rtp.c"
#include "../agent/player/rtp_depack.c"
#include "../agent/player/rtp_net.c"
#include "../agent/player/rtp_play.c"
#include "../agent/player/rx_capture.c"
#include "../agent/player/rx_common.c"
#include "../agent/player/rx_connect.c"
#include "../agent/player/rx_discover.c"
#include "../agent/player/rx_follow.c"
#include "../agent/player/rx_health.c"
#include "../agent/player/rx_hx.c"
#include "../agent/player/rx_offer.c"
#include "../agent/player/rx_search.c"
#include "../agent/player/rx_sources.c"
#include "../agent/player/rx_standby.c"
#include "../agent/player/s302m.c"
#include "../agent/player/share.c"
#include "../agent/player/soft_scanout.c"
#include "../agent/player/source_switch.c"
#include "../agent/player/splash.c"
#include "../agent/player/srt.c"
#include "../agent/player/srt_conn.c"
#include "../agent/player/srt_lib.c"
#include "../agent/player/srt_offer.c"
#include "../agent/player/srt_play.c"
#include "../agent/player/srt_rx.c"
#include "../agent/player/srt_url.c"
#include "../agent/player/status.c"
#include "../agent/player/swdec.c"
#include "../agent/player/text.c"
#include "../agent/player/thumb.c"
#include "../agent/player/ts_demux.c"
#include "../agent/player/uyvy.c"
#undef main

#include <assert.h>

/* ---- fake NDI */
static int src_of(int Y);
#define NSRC 4
static NDIlib_source_t fsrc[NSRC] = {
    { .p_ndi_name = "HOSTA (CAM 1)", .p_url_address = "10.0.0.1:5961" },
    { .p_ndi_name = "HOSTB (CAM 2)", .p_url_address = "10.0.0.2:5961" },
    { .p_ndi_name = "HOSTC (CAM 3)", .p_url_address = "10.0.0.3:5961" },
    { .p_ndi_name = "PROPRES (Lower thirds)", .p_url_address = "10.0.0.9:5961" },
};
static int fsrc_count = NSRC;
static int fields_src = -1; /* this source is interlaced: in the "fastest" colour format, its fields come apart */
static int stall_src = -1;  /* this source sends no video (connected) */
static const uint8_t src_y[NSRC] = { 81, 145, 41, 210 }; /* each source's luma: what a frame came from */

struct frecv {
    int src, bw;
    int id;
    uint64_t next;
    NDIlib_tally_t tally;
    bool alive;
    bool ovl; /* the overlay's receiver for NDI PROGRAM (not counted with the sources') */
    int color; /* the colour format asked for */
    uint8_t *buf;
};
static pthread_mutex_t flock = PTHREAD_MUTEX_INITIALIZER;
static int n_created_full, n_created_low, n_destroyed;
static struct frecv *frecvs[64];
static int nfrecv;

static NDIlib_find_instance_t f_find_create(const NDIlib_find_create_t *c) { (void)c; return (NDIlib_find_instance_t)1; }
static void f_find_destroy(NDIlib_find_instance_t f) { (void)f; }
static const NDIlib_source_t *f_find_sources(NDIlib_find_instance_t f, uint32_t *n) { (void)f; *n = (uint32_t)fsrc_count; return fsrc; }
static bool f_find_wait(NDIlib_find_instance_t f, uint32_t ms) { (void)f; usleep(ms * 1000); return true; }

static NDIlib_recv_instance_t f_recv_create(const NDIlib_recv_create_v3_t *c)
{
    struct frecv *r = calloc(1, sizeof *r);
    for (int i = 0; i < NSRC; i++)
        if (!strcmp(c->source_to_connect_to.p_ndi_name, fsrc[i].p_ndi_name))
            r->src = i;
    r->bw = c->bandwidth;
    r->color = c->color_format;
    r->alive = true;
    r->ovl = c->p_ndi_recv_name && strstr(c->p_ndi_recv_name, "overlay");
    pthread_mutex_lock(&flock);
    r->id = nfrecv;
    frecvs[nfrecv++] = r;
    if (r->bw == NDIlib_recv_bandwidth_lowest)
        n_created_low++;
    else if (!r->ovl)
        n_created_full++;
    pthread_mutex_unlock(&flock);
    return (NDIlib_recv_instance_t)r;
}
static void f_recv_destroy(NDIlib_recv_instance_t p)
{
    struct frecv *r = (struct frecv *)p;
    pthread_mutex_lock(&flock);
    n_destroyed++;
    r->alive = false;
    pthread_mutex_unlock(&flock);
}

/* A frame every 16 ms (full) or 33 ms (low bandwidth): solid luma src_y[src] at full quality; colour bars with the
 * source's luma in the low-bandwidth one (BGRA for the overlay source, to test that path). */
static NDIlib_frame_type_e f_capture(NDIlib_recv_instance_t p, NDIlib_video_frame_v2_t *v, NDIlib_audio_frame_v3_t *a,
                                     NDIlib_metadata_frame_t *m, uint32_t timeout)
{
    (void)a; (void)m;
    struct frecv *r = (struct frecv *)p;
    uint64_t now = now_ms();
    if (!v || now < r->next || r->src == stall_src) {
        if (timeout)
            usleep(timeout < 2 ? timeout * 1000 : 2000);
        return NDIlib_frame_type_none;
    }
    bool low = r->bw == NDIlib_recv_bandwidth_lowest;
    bool still = !low && r->src == 2; /* CAM 3 at full quality: a still picture, 1280x720 BGRA, once a second */
    r->next = now + (low ? 33 : still ? 1000 : 16);
    memset(v, 0, sizeof *v);
    v->xres = low ? 640 : still ? 1280 : 1920;
    v->yres = low ? 360 : still ? 720 : 1080;
    v->frame_rate_N = 60000;
    v->frame_rate_D = 1001;
    v->picture_aspect_ratio = 16.0f / 9;
    v->timestamp = INT64_MAX;
    v->frame_format_type = NDIlib_frame_format_type_progressive;
    if (r->src == fields_src && r->color == NDIlib_recv_color_format_fastest) {
        v->frame_format_type = NDIlib_frame_format_type_field_0;
        v->yres /= 2;
    }
    bool bgra = r->src == 3 || still; /* the lower thirds: BGRA with alpha, at any quality */
    v->FourCC = bgra ? NDIlib_FourCC_video_type_BGRA : NDIlib_FourCC_video_type_UYVY;
    v->line_stride_in_bytes = v->xres * (bgra ? 4 : 2);
    uint8_t *b = malloc((size_t)v->line_stride_in_bytes * v->yres);
    static const uint8_t bars[8][3] = { { 235, 128, 128 }, { 219, 16, 138 }, { 188, 154, 16 }, { 173, 42, 26 },
                                        { 78, 214, 230 }, { 63, 102, 240 }, { 32, 240, 118 }, { 16, 128, 128 } };
    for (int y = 0; y < v->yres; y++)
        for (int x = 0; x < v->xres; x += 2) {
            uint8_t *q = b + (size_t)y * v->line_stride_in_bytes + (size_t)x * (bgra ? 4 : 2);
            if (still) { /* grey 29: luma 41 (src_y[2]) once made video range */
                memset(q, 29, 8);
                continue;
            }
            if (bgra) { /* a translucent box in the middle third, else clear */
                bool box = y > v->yres / 3 && y < 2 * v->yres / 3;
                for (int i = 0; i < 2; i++) {
                    q[i * 4] = box ? 200 : 0; q[i * 4 + 1] = box ? 60 : 0; q[i * 4 + 2] = box ? 30 : 0; q[i * 4 + 3] = box ? 200 : 0;
                }
                continue;
            }
            int bar = x * 8 / v->xres;
            bool top = !low || y < v->yres * 2 / 3;
            q[0] = top && low ? bars[bar][1] : 128;
            q[1] = top && low ? bars[bar][0] : src_y[r->src];
            q[2] = top && low ? bars[bar][2] : 128;
            q[3] = q[1];
        }
    v->p_data = b;
    return NDIlib_frame_type_video;
}
static void f_free_video(NDIlib_recv_instance_t p, const NDIlib_video_frame_v2_t *v) { (void)p; free(v->p_data); }
static void f_free_audio(NDIlib_recv_instance_t p, const NDIlib_audio_frame_v3_t *a) { (void)p; (void)a; }
static bool f_set_tally(NDIlib_recv_instance_t p, const NDIlib_tally_t *t)
{
    struct frecv *r = (struct frecv *)p;
    pthread_mutex_lock(&flock);
    r->tally = *t;
    pthread_mutex_unlock(&flock);
    return true;
}
static int f_conns(NDIlib_recv_instance_t p) { (void)p; return 1; }
static long long fake_dropped; /* every receiver's dropped frames, of 60 a second received */
static void f_perf(NDIlib_recv_instance_t p, NDIlib_recv_performance_t *t, NDIlib_recv_performance_t *d)
{
    (void)p;
    memset(t, 0, sizeof *t);
    memset(d, 0, sizeof *d);
    t->video_frames = (int64_t)(now_ms() * 60 / 1000);
    d->video_frames = __atomic_load_n(&fake_dropped, __ATOMIC_RELAXED);
}

/* NDI outputs: what each sent last (luma at (100, 100) and (100, 540)), and how many. */
struct fsend { char name[32]; int y_top, y_mid, frames, w, h, audio; uint8_t *last; /* its last picture */ };
static struct fsend fsends[4];
static int nfsend;
static NDIlib_send_instance_t f_send_create(const NDIlib_send_create_t *c)
{
    pthread_mutex_lock(&flock);
    struct fsend *f = &fsends[nfsend++];
    snprintf(f->name, sizeof f->name, "%s", c->p_ndi_name);
    f->y_top = f->y_mid = -1;
    pthread_mutex_unlock(&flock);
    return (NDIlib_send_instance_t)f;
}
static void f_send_destroy(NDIlib_send_instance_t p) { (void)p; }
static int fsend_conns; /* receivers of every NDI output */
static int f_send_conns(NDIlib_send_instance_t p, uint32_t ms) { (void)p; (void)ms; return fsend_conns; }
static int ovl_receivers(void)
{
    int n = 0;
    pthread_mutex_lock(&flock);
    for (int i = 0; i < nfrecv; i++)
        n += frecvs[i]->alive && frecvs[i]->ovl && frecvs[i]->bw != NDIlib_recv_bandwidth_lowest;
    pthread_mutex_unlock(&flock);
    return n;
}
static void f_send_video(NDIlib_send_instance_t p, const NDIlib_video_frame_v2_t *v)
{
    struct fsend *f = (struct fsend *)p;
    pthread_mutex_lock(&flock);
    f->w = v->xres;
    f->h = v->yres;
    f->y_top = v->p_data[(size_t)100 * v->line_stride_in_bytes + 100 * 2 + 1];
    f->y_mid = v->p_data[(size_t)540 * v->line_stride_in_bytes + 100 * 2 + 1];
    f->frames++;
    if (v->xres == 1920 && v->yres == 1080 && v->line_stride_in_bytes == 3840 && (f->last || (f->last = malloc(NDI_OUT_SZ))))
        memcpy(f->last, v->p_data, NDI_OUT_SZ);
    pthread_mutex_unlock(&flock);
}
static void f_send_audio(NDIlib_send_instance_t p, const NDIlib_audio_frame_v3_t *a)
{
    (void)a;
    ((struct fsend *)p)->audio++;
}
static struct fsend fsend_get(const char *name)
{
    struct fsend r = { .y_top = -1, .y_mid = -1 };
    pthread_mutex_lock(&flock);
    for (int i = 0; i < nfsend; i++)
        if (!strcmp(fsends[i].name, name))
            r = fsends[i];
    pthread_mutex_unlock(&flock);
    return r;
}
/* Wait (up to ms) for NDI output name to send a picture of source k: the time it took, or -1. */
static int wait_send(const char *name, int k, int ms)
{
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < (uint64_t)ms) {
        if (src_of(fsend_get(name).y_top) == k)
            return (int)(now_ms() - t0);
        usleep(2000);
    }
    return -1;
}

static NDIlib_v6 fake;

/* ---- outputs in memory */
static void mem_output(struct output *o, int n)
{
    memset(o, 0, sizeof *o);
    o->n = n;
    pthread_mutex_init(&o->lock, NULL);
    o->has_uyvy = true;
    o->usable = true;
    o->active = true;
    o->audio_s = "off";
    o->rot_s = "0";
    o->mirror_s = "none";
    o->pw = 1920;
    o->ph = 1080;
    o->pfmt = DRM_FORMAT_UYVY;
    o->ready = o->ready2 = o->queued = o->scanout = o->last_video = -1;
    o->ov_ready = o->ov_queued = o->ov_scanout = o->ov_next = -1;
    o->ext_ready = o->ext_ready2 = o->ext_queued = o->ext_scanout = -1;
    for (int b = 0; b < NBUF; b++) {
        o->vid[b].w = 1920;
        o->vid[b].h = 1080;
        o->vid[b].pitch = 3840;
        o->vid[b].fmt = DRM_FORMAT_UYVY;
        o->vid[b].size = 3840 * 1080;
        o->vid[b].map = malloc(3840 * 1080);
        o->vstate[b] = B_FREE;
    }
}

/* What the display thread does when a receiver asks for buffers of another size or format (o->lock held): the
 * in-memory buffers are laid out again, UYVY or NV12, as far as their 1080p UYVY size goes. */
static void mem_realloc(struct output *o)
{
    if (!o->want_realloc)
        return;
    int w = o->ww, h = o->wh;
    uint32_t fmt = o->wfmt, pitch = fmt == DRM_FORMAT_UYVY ? (uint32_t)w * 2 : (uint32_t)w;
    uint64_t size = fmt == DRM_FORMAT_NV12 ? (uint64_t)pitch * h * 3 / 2 : (uint64_t)pitch * h;
    o->want_realloc = false;
    o->pw = w;
    o->ph = h;
    o->pfmt = fmt;
    o->cant_display = (fmt != DRM_FORMAT_UYVY && fmt != DRM_FORMAT_NV12) || size > 3840 * 1080;
    if (o->cant_display)
        return;
    o->ready = o->ready2 = -1;
    for (int b = 0; b < NBUF; b++) {
        o->vid[b].w = w;
        o->vid[b].h = h;
        o->vid[b].pitch = pitch;
        o->vid[b].fmt = fmt;
        o->vid[b].size = size;
        o->vid[b].uv_off = (uint64_t)pitch * h;
        o->vstate[b] = B_FREE;
    }
}

/* The display "shows" the newest ready frame: it is taken off the queue, its buffer freed. Returns a copy of its
 * first bytes' luma at (x, y), or -1 if none is ready. */
static int take_frame(struct output *o, int x, int y, uint8_t *copy)
{
    pthread_mutex_lock(&o->lock);
    mem_realloc(o);
    int idx = o->ready2 >= 0 ? o->ready2 : o->ready;
    int Y = -1;
    if (idx >= 0) {
        const struct buf *b = &o->vid[idx];
        Y = b->map[(size_t)y * b->pitch + (b->fmt == DRM_FORMAT_UYVY ? (size_t)x * 2 + 1 : (size_t)x)];
        if (copy)
            memcpy(copy, o->vid[idx].map, 3840 * 1080);
        ready_clear(o);
    }
    pthread_mutex_unlock(&o->lock);
    return Y;
}

static void ctl(const char *s)
{
    write_file_atomic(CTL_DIR "/mixer", s);
}

static int src_of(int Y)
{
    for (int i = 0; i < NSRC; i++)
        if (Y == src_y[i])
            return i + 1;
    return Y < 0 ? -1 : 0;
}

/* Wait (up to ms) for output o to get a frame from source k: the time it took, or -1. */
static int wait_for(struct output *o, int k, int ms)
{
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < (uint64_t)ms) {
        int Y = take_frame(o, 100, 100, NULL);
        if (Y >= 0 && src_of(Y) == k)
            return (int)(now_ms() - t0);
        usleep(2000);
    }
    return -1;
}

/* Whether output n's status file (RUN_DIR/out<n>.status) has this line. */
static bool status_has(int n, const char *line)
{
    char path[64], buf[2048] = "";
    snprintf(path, sizeof path, RUN_DIR "/out%d.status", n);
    FILE *f = fopen(path, "r");
    if (f) {
        buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
        fclose(f);
    }
    char want[256];
    snprintf(want, sizeof want, "\n%s\n", line);
    char text[2050];
    snprintf(text, sizeof text, "\n%s", buf);
    return strstr(text, want) != NULL;
}

/* Output n's status file, printed (after a check that failed). */
static void print_status(int n)
{
    char path[64], buf[2048] = "";
    snprintf(path, sizeof path, RUN_DIR "/out%d.status", n);
    FILE *f = fopen(path, "r");
    if (f) {
        buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
        fclose(f);
    }
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n"))
        printf("info   out%d.status: %s\n", n, line);
}

/* Wait (up to ms) until output n's status file has this line: the time it took, or -1. */
static int wait_status(int n, const char *line, int ms)
{
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < (uint64_t)ms) {
        if (status_has(n, line))
            return (int)(now_ms() - t0);
        usleep(20000);
    }
    return -1;
}

/* Wait (up to ms) for output o to show a frame with luma Y at (100, 100), or any frame (Y < 0): the time it took,
 * or -1. */
static int wait_luma(struct output *o, int Y, int ms)
{
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < (uint64_t)ms) {
        int got = take_frame(o, 100, 100, NULL);
        if (got >= 0 && (Y < 0 || got == Y))
            return (int)(now_ms() - t0);
        usleep(2000);
    }
    return -1;
}

/* A fake pindi-sender capture input (local_feed.h): 1080p 4:2:2, luma 150, while local_on. */
static volatile bool local_on;
static void *local_writer(void *arg)
{
    struct local_feed *lf = arg;
    size_t ysz = (size_t)1920 * 1080;
    for (uint64_t seq = 1; local_on; seq++) {
        int slot = (int)(seq % LOCAL_SLOTS);
        uint8_t *base = (uint8_t *)lf + LOCAL_DATA + (size_t)slot * lf->slot_size;
        memset(base, 150, ysz);
        memset(base + ysz, 128, ysz);
        STORE(lf->slot_seq[slot], seq);
        STORE(lf->seq, seq);
        STORE(lf->writer_ms, now_ms());
        usleep(33000);
    }
    return NULL;
}

/* Run a sender in the background (ffmpeg): H.264 test pictures to url, as fmt, for secs seconds. */
static void ffmpeg_send(const char *fmt, const char *url, int secs)
{
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "timeout %d ffmpeg -nostdin -loglevel error -re -f lavfi -i testsrc2=size=1920x1080:rate=25 -t %d "
             "-c:v libx264 -preset ultrafast -tune zerolatency -g 25 -pix_fmt yuv420p -x264-params repeat-headers=1 "
             "-f %s '%s' >/dev/null 2>&1 &", secs + 10, secs, fmt, url);
    if (system(cmd))
        printf("info cannot start ffmpeg\n");
}

static int tally_of(int src, int bw, bool program)
{
    int n = 0;
    pthread_mutex_lock(&flock);
    for (int i = 0; i < nfrecv; i++)
        if (frecvs[i]->alive && frecvs[i]->src == src && frecvs[i]->bw == bw &&
            (program ? frecvs[i]->tally.on_program : frecvs[i]->tally.on_preview))
            n++;
    pthread_mutex_unlock(&flock);
    return n;
}

static void dump_ppm(const uint8_t *uyvy, const char *path)
{
    FILE *f = fopen(path, "wb");
    fprintf(f, "P6\n1920 1080\n255\n");
    for (int i = 0; i < 1920 * 1080; i += 2) {
        const uint8_t *p = uyvy + i * 2;
        for (int j = 0; j < 2; j++) {
            double Y = 1.164 * (p[1 + j * 2] - 16), U = p[0] - 128, V = p[2] - 128;
            double rgb[3] = { Y + 1.793 * V, Y - 0.213 * U - 0.533 * V, Y + 2.112 * U };
            for (int c = 0; c < 3; c++)
                fputc(rgb[c] < 0 ? 0 : rgb[c] > 255 ? 255 : (int)rgb[c], f);
        }
    }
    fclose(f);
}

#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); fails++; } putchar('\n'); } while (0)
/* A check of timing (a delay, a rate) counts only natively: under emulation (arm64 on an amd64 host) it is
 * reported, not failed. */
static bool native_run;
#define TIMED(c, ...)                                                                                                  \
    do {                                                                                                               \
        bool c_ = (c);                                                                                                 \
        if (c_ || native_run)                                                                                          \
            CHECK(c_, __VA_ARGS__);                                                                                    \
        else {                                                                                                         \
            printf("skip " __VA_ARGS__);                                                                               \
            putchar('\n');                                                                                             \
        }                                                                                                              \
    } while (0)

/* Software scanout's conversion: 4 pixels of each video format to screen RGB (B, G, R, X), 2x scaled. */
static int test_soft_rows(void)
{
    int fails = 0, xm[4] = { 0, 0, 1, 1 };
    tables_init();
    uint32_t d[4];
    /* UYVY: white then black at BT.709 (720 lines and up). */
    uint8_t uyvy[4] = { 128, 235, 128, 16 };
    struct buf b = { .fmt = DRM_FORMAT_UYVY, .w = 2, .h = 720, .pitch = 4, .map = uyvy };
    row(&b, 0, xm, 4, d);
    CHECK(d[0] == 0xffffff && d[1] == 0xffffff && d[2] == 0 && d[3] == 0, "software scanout: UYVY white, black (%06x %06x)",
          d[0], d[2]);
    row(&b, 0, xm, 2, d); /* 1:1: two pixels per chroma pair */
    CHECK(d[0] == 0xffffff && d[1] == 0, "software scanout: UYVY 1:1 (%06x %06x)", d[0], d[1]);
    /* NV12 red (BT.601: SD) and XBGR8888 blue. */
    uint8_t nv12[6] = { 81, 81, 81, 81, 90, 240 }; /* two luma rows, one chroma row */
    b = (struct buf){ .fmt = DRM_FORMAT_NV12, .w = 2, .h = 2, .pitch = 2, .uv_off = 4, .map = nv12 };
    row(&b, 1, xm, 4, d);
    CHECK((d[0] >> 16) > 250 && (d[0] & 0xffff) < 0x0505 && d[3] == d[0], "software scanout: NV12 red (%06x)", d[0]);
    uint8_t xbgr[8] = { 0, 0, 255, 0, 0, 0, 255, 0 };
    b = (struct buf){ .fmt = DRM_FORMAT_XBGR8888, .w = 2, .h = 1, .pitch = 8, .map = xbgr };
    row(&b, 0, xm, 4, d);
    CHECK(d[0] == 0x0000ff && d[3] == 0x0000ff, "software scanout: XBGR8888 blue (%06x)", d[0]);
    /* The overlay over a blue row: clear, opaque red, half green; the pixel past it untouched. */
    static struct job j;
    uint32_t ovpx[3] = { 0x00ffffff, 0xffff0000, 0x8000ff00 };
    struct buf ov = { .fmt = DRM_FORMAT_ARGB8888, .w = 3, .h = 1, .pitch = 12, .map = (uint8_t *)ovpx };
    j.ov = &ov;
    j.ox = 0;
    j.ow = 3;
    for (int i = 0; i < 3; i++)
        j.oxm[i] = i;
    for (int i = 0; i < 4; i++)
        d[i] = 0x0000ff;
    blend_row(&j, 0, d);
    CHECK(d[0] == 0x0000ff && d[1] == 0xff0000 && d[2] == 0x00807f && d[3] == 0x0000ff,
          "software scanout: overlay blended (%06x %06x %06x %06x)", d[0], d[1], d[2], d[3]);
    /* A long 1:1 overlay row (4 pixels at a time where it can): as pixel by pixel, over clear, opaque and mixed
     * runs. */
    {
        enum { N = 203 };
        static uint32_t ovr[N], got[N + 8], want[N + 8];
        uint32_t seed = 99;
        for (int i = 0; i < N; i++) {
            seed = seed * 1103515245 + 12345;
            uint32_t a = i < 40 ? 0 : i < 80 ? 255 : i < 120 ? (seed >> 8) & 255 : i & 1 ? 255 : 0;
            ovr[i] = a << 24 | (seed >> 4 & 0xffffff);
        }
        for (int i = 0; i < N + 8; i++)
            got[i] = want[i] = 0x123456 + (uint32_t)i * 977;
        struct buf ovb = { .fmt = DRM_FORMAT_ARGB8888, .w = N, .h = 1, .pitch = N * 4, .map = (uint8_t *)ovr };
        j.ov = &ovb;
        j.ox = 5;
        j.ow = N;
        for (int i = 0; i < N; i++) {
            j.oxm[i] = i;
            blend_px(ovr[i], want + 5 + i);
        }
        blend_row(&j, 0, got);
        CHECK(!memcmp(got, want, sizeof got), "software scanout: a whole overlay row as pixel by pixel");
    }
    /* A long 1:1 UYVY row (the SIMD path, where there is one) gives what yuv_px gives, at BT.709 and BT.601. */
    {
        enum { N = 1926 };
        static uint8_t src[N * 2];
        static uint32_t out[N];
        uint32_t seed = 12345;
        for (int i = 0; i < N * 2; i++) {
            seed = seed * 1103515245 + 12345;
            src[i] = (uint8_t)(seed >> 16);
        }
        int bad = 0;
        for (int hd = 0; hd < 2; hd++) {
            struct buf u = { .fmt = DRM_FORMAT_UYVY, .w = N, .h = hd ? 1080 : 576, .pitch = N * 2, .map = src };
            const struct ytab *t = hd ? &T709 : &T601;
            row(&u, 0, NULL, N, out);
            for (int i = 0; i < N; i++) {
                const uint8_t *p = src + (i & ~1) * 2;
                bad += out[i] != yuv_px(t, p[1 + (i & 1) * 2], p[0], p[2]);
            }
        }
        CHECK(bad == 0, "software scanout: a whole UYVY row as pixel by pixel (%d differ)", bad);
    }
    /* Sender addresses: a self-assigned one is out of reach (this machine has none), others are fine; of two
     * copies of a stream, the reachable one is picked. */
    CHECK(!url_reachable("169.254.33.111:5962") && url_reachable("192.168.1.5:5961") && url_reachable(NULL),
          "sender address reachability");
    NDIlib_source_t two[2] = { { .p_ndi_name = "PC (CAM 9)", .p_url_address = "169.254.33.111:5961" },
                               { .p_ndi_name = "PC (CAM 9)", .p_url_address = "192.168.1.9:5961" } };
    const NDIlib_source_t *pick = mix_find_stream(two, 2, "CAM 9", "");
    CHECK(pick == &two[1], "the reachable copy of a stream is picked");
    pick = mix_find_stream(two, 1, "CAM 9", "");
    CHECK(pick == &two[0], "an unreachable copy is still picked when it is the only one");
    /* Asked for at an IP: an unreachable announcement is connected to there, on its port; a reachable one from
     * another host is not this source. */
    pick = mix_find_stream(two, 1, "CAM 9", "192.168.42.111");
    CHECK(pick && !strcmp(pick->p_url_address, "192.168.42.111:5961") && !strcmp(pick->p_ndi_name, "PC (CAM 9)"),
          "an unreachable announcement is reached at the source's IP (%s)", pick ? pick->p_url_address : "none");
    pick = mix_find_stream(two + 1, 1, "CAM 9", "192.168.42.111");
    CHECK(!pick, "a reachable stream from another host is not the source at that IP");
    pick = mix_find_stream(two + 1, 1, "CAM 9", "192.168.1.9");
    CHECK(pick == &two[1], "a stream announced at the source's IP is itself");
    char host[64];
    url_host("169.254.33.111:5962", host, sizeof host);
    CHECK(!strcmp(host, "169.254.33.111"), "the host part of a sender's address (%s)", host);
    return fails;
}

/* The graphics card's drawing (here Mesa's own, on the CPU) gives what soft_frame gives on the CPU, to the pixel: every
 * format, 1:1, scaled up and down, letterboxed, with and without an overlay. */
static int test_gpu(void)
{
    int fails = 0;
#ifdef HAVE_GPU
    const char *why = gpu_open(-1);
    CHECK(!why, "graphics card drawing starts (%s)", why ? why : (const char *)gl.GetString(GL_RENDERER));
    if (why)
        return fails;
    PFNGLREADPIXELSPROC read_px = (PFNGLREADPIXELSPROC)(void *)gpu.proc("glReadPixels");
    PFNGLRENDERBUFFERSTORAGEPROC storage = (PFNGLRENDERBUFFERSTORAGEPROC)(void *)gpu.proc("glRenderbufferStorage");
    enum { W = 1280, H = 1024 };
    static struct output o;
    static uint8_t px[W * H * 4];
    o.W = W;
    o.H = H;
    for (int i = 0; i < 2; i++)
        buf_create_cpu(W, H, DRM_FORMAT_XRGB8888, &o.scr[i]);
    GLuint rbo, fbo;
    gl.GenRenderbuffers(1, &rbo);
    gl.BindRenderbuffer(GL_RENDERBUFFER, rbo);
    storage(GL_RENDERBUFFER, GL_RGBA8, W, H);
    gl.GenFramebuffers(1, &fbo);
    gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    const uint32_t fmts[] = { DRM_FORMAT_UYVY, DRM_FORMAT_NV16, DRM_FORMAT_NV12, DRM_FORMAT_XRGB8888,
                              DRM_FORMAT_XBGR8888 };
    const int sizes[][2] = { { 1280, 720 }, { 1920, 1080 }, { 720, 576 } };
    uint32_t seed = 7;
    for (int f = 0; f < 5; f++)
        for (int z = 0; z < 3; z++)
            for (int over = 0; over < 2; over++) {
                struct buf b, ov = { 0 };
                gpu.ok = true;
                bool made = soft_buf_create(sizes[z][0], sizes[z][1], fmts[f], &b) && b.gpu &&
                            (!over || (soft_buf_create(960, 540, DRM_FORMAT_ARGB8888, &ov) && ov.gpu));
                gpu.ok = false; /* soft_frame: on the CPU */
                if (!made) {
                    CHECK(made, "picture memory on the card");
                    return fails;
                }
                for (uint64_t i = 0; i < b.size; i++)
                    b.map[i] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
                for (uint64_t i = 0; over && i < ov.size; i++)
                    ov.map[i] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
                double ar = z == 2 ? 4.0 / 3 : 16.0 / 9;
                const struct buf *s = soft_frame(&o, &b, ar, over ? &ov : NULL, 16.0 / 9);
                int r[4], ovr[4];
                fit_rect(&o, ar, &r[0], &r[1], &r[2], &r[3]);
                fit_rect(&o, 16.0 / 9, &ovr[0], &ovr[1], &ovr[2], &ovr[3]);
                bool drawn = s && gpu_draw(fbo, W, H, &b, r, over ? &ov : NULL, ovr);
                int bad = drawn ? 0 : W * H;
                read_px(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
                for (int y = 0; drawn && y < H; y++)
                    for (int x = 0; x < W; x++) {
                        const uint8_t *g = px + (y * W + x) * 4, *c = s->map + y * (size_t)s->pitch + x * 4;
                        bad += g[0] != c[2] || g[1] != c[1] || g[2] != c[0];
                    }
                CHECK(bad == 0, "graphics card as the CPU: %.4s %dx%d%s (%d differ)", (const char *)&fmts[f],
                      sizes[z][0], sizes[z][1], over ? " with an overlay" : "", bad);
                buf_destroy(&b);
                buf_destroy(&ov);
            }
    for (int i = 0; i < 2; i++)
        buf_destroy(&o.scr[i]);
#else
    printf("skip graphics card drawing (no Mesa headers)\n");
#endif
    return fails;
}

/* A grid's keys with the default layout. */
static void deck_lay(int rows, int cols, struct deck_look *l)
{
    struct deck_key keys[DECK_MAX_SLOTS];
    deck_keys_default(rows, cols, keys);
    deck_layout(keys, rows * cols, l);
}

/* The TV remote's buttons without a mapping, to the source's PiNDI (forward.c): what is sent, and over which way. */
static char fwd_text[200];
static int fwd_count, fwd_sock;
static bool f_recv_metadata(NDIlib_recv_instance_t r, const NDIlib_metadata_frame_t *m)
{
    (void)r;
    fwd_count++;
    snprintf(fwd_text, sizeof fwd_text, "%s", m->p_data);
    return true;
}
static void f_free_metadata(NDIlib_recv_instance_t r, const NDIlib_metadata_frame_t *m) { (void)r; (void)m; }
static int f_srt_send(int s, const char *buf, int len, void *ctl)
{
    (void)ctl;
    fwd_sock = s;
    snprintf(fwd_text, sizeof fwd_text, "%.*s", len, buf);
    return len;
}
#define FWD(m) "<pindi_cec version=\"1\" message=\"" m "\"/>"
#define FCHECK(c, what) \
    do { if (c) printf("ok   forward: %s\n", what); else { printf("FAIL forward: %s\n", what); bad++; } } while (0)
static int test_forward(void)
{
    static struct output o, f;
    static struct rx r;
    static struct rc_state rc = { .fd = -1, .la = 4, .last_ui = -1 };
    static struct rc_map map = { .nkeys = 1, .keys = { { .code = 0x03, .action = RC_BLANK } } };
    int bad = 0;
    char name[256];
    o.n = 9;
    o.cec_forward = f.cec_forward = true;
    pthread_mutex_init(&o.lock, NULL);
    const uint8_t up[] = { 0x44, 0x01 }, left[] = { 0x44, 0x03 }, power[] = { 0x44, 0x40 }, vol[] = { 0x44, 0x41 };
    FCHECK(forward_offered("<pindi_cec version=\"1\"/>") && !forward_offered(FWD("44:01")) && !forward_offered(NULL) &&
           !forward_offered("<ndi_product/>"), "an input that takes buttons is recognised");
    forward_new(&o, "RACK (STICK)");
    FCHECK(!forward_cec(&o, up, 2) && !forward_to(&o, name, sizeof name), "nothing to a source that didn't say so");
    r.recv = (NDIlib_recv_instance_t)&r;
    NDIlib_metadata_frame_t md = { .p_data = (char *)"<pindi_cec version=\"1\"/>" };
    capture_metadata(&o, &r, &md, now_ms());
    FCHECK(forward_to(&o, name, sizeof name) && !strcmp(name, "RACK (STICK)"), "its name for the web interface");
    rc_press(&o, &rc, &map, up, 2);
    FCHECK(!strcmp(fwd_text, FWD("44:01")) && fwd_count == 1, "a button without a mapping goes over NDI");
    rc_press(&o, &rc, &map, up, 2);
    FCHECK(fwd_count == 2 && rc.seq == 1, "held: its repeats too, counted as one press");
    struct cec_msg rel = { .len = 2, .msg = { 0x04, CEC_MSG_USER_CONTROL_RELEASED } };
    rc_receive(&o, &rc, &map, &rel);
    FCHECK(!strcmp(fwd_text, FWD("45")) && fwd_count == 3, "and its release");
    rc_press(&o, &rc, &map, left, 2);
    FCHECK(fwd_count == 3 && o.hold == HOLD_BLANK, "a mapped button acts here only");
    rc_receive(&o, &rc, &map, &rel);
    FCHECK(fwd_count == 3, "and so does its release");
    unsigned seq0 = rc.seq;
    char until[32];
    snprintf(until, sizeof until, "%lld\n", (long long)time(NULL) + 20);
    write_file_atomic(CTL_DIR "/out9.learn", until); /* Learn in the web interface is waiting */
    rc_press(&o, &rc, &map, up, 2);
    FCHECK(fwd_count == 3 && rc.seq == seq0 + 1 && rc.key == 0x01, "Learn: a button is reported, not passed on");
    rc_receive(&o, &rc, &map, &rel);
    rc_press(&o, &rc, &map, left, 2);
    FCHECK(fwd_count == 3 && o.hold == HOLD_BLANK && rc.key == 0x03, "Learn: a mapped one isn't acted on");
    rc_receive(&o, &rc, &map, &rel);
    FCHECK(fwd_count == 3, "Learn: nor is its release passed on");
    snprintf(until, sizeof until, "%lld\n", (long long)time(NULL) - 1);
    write_file_atomic(CTL_DIR "/out9.learn", until);
    FCHECK(!rc_learning(&o), "Learn: ends by itself when its time is up");
    unlink(CTL_DIR "/out9.learn");
    int ks = keys_open(&o); /* the web interface's remote */
    struct sockaddr_un ka = { .sun_family = AF_UNIX, .sun_path = RUN_DIR "/out9.keys" };
    struct stat kst;
    int kc = socket(AF_UNIX, SOCK_DGRAM, 0);
    FCHECK(ks >= 0 && !stat(ka.sun_path, &kst) && (kst.st_mode & 0777) == 0600, "web remote: its socket, root only");
    sendto(kc, "44:04", 5, 0, (struct sockaddr *)&ka, sizeof ka);
    keys_read(&o, &rc, &map, ks);
    FCHECK(fwd_count == 4 && !strcmp(fwd_text, FWD("44:04")) && rc.key == 0x04, "web remote: a button goes on");
    sendto(kc, "45", 2, 0, (struct sockaddr *)&ka, sizeof ka);
    sendto(kc, "44:03", 5, 0, (struct sockaddr *)&ka, sizeof ka);
    sendto(kc, "nonsense", 8, 0, (struct sockaddr *)&ka, sizeof ka);
    keys_read(&o, &rc, &map, ks);
    FCHECK(fwd_count == 5 && !strcmp(fwd_text, FWD("45")) && o.hold != HOLD_BLANK,
           "web remote: its release, then a mapped one acts here (Blank off again)");
    sendto(kc, "45", 2, 0, (struct sockaddr *)&ka, sizeof ka);
    keys_read(&o, &rc, &map, ks);
    FCHECK(fwd_count == 5, "web remote: a mapped one's release stays here");
    close(kc);
    close(ks);
    unlink(ka.sun_path);
    fwd_count = 3; /* (as the checks below expect) */
    FCHECK(!forward_cec(&o, power, 2) && !forward_cec(&o, vol, 2) && fwd_count == 3, "never power or volume");
    f.leader = &o;
    FCHECK(forward_cec(&f, up, 2) && fwd_count == 4, "from an output that shows another one's source");
    o.cec_forward = false;
    FCHECK(!forward_cec(&o, up, 2), "off: nothing");
    o.cec_forward = true;
    struct srt_lib keep = srt;
    srt.sendmsg2 = f_srt_send;
    forward_none(&o); /* the NDI connection closes, the offer over SRT is played */
    FCHECK(!forward_cec(&o, up, 2), "nothing while there is no connection");
    forward_srt(&o, 77);
    FCHECK(forward_cec(&o, up, 2) && fwd_sock == 77 && fwd_count == 4 && !strcmp(fwd_text, FWD("44:01")), "over SRT");
    forward_new(&o, "OTHER (CAM)");
    forward_srt(&o, 78);
    FCHECK(!forward_cec(&o, up, 2), "not over SRT to another source");
    srt = keep;
    unlink("/tmp/pindi-in1.cec");
    forward_local(&o, "/tmp/pindi-in1.local", "this device");
    FCHECK(!forward_to(&o, name, sizeof name) && !forward_cec(&o, up, 2), "an input here without an adapter: nothing");
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/tmp/pindi-in1.cec" };
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    char got[200] = "";
    bool ok = !bind(s, (struct sockaddr *)&a, sizeof a) && forward_to(&o, name, sizeof name) &&
              forward_cec(&o, up, 2) && recv(s, got, sizeof got - 1, 0) > 0;
    FCHECK(ok && !strcmp(got, FWD("44:01")), "with one: through its socket");
    close(s);
    unlink(a.sun_path);
    unlink(RUN_DIR "/out9.cec");
    return bad;
}

/* The source list (osd.c): where it rolls, and what it draws. */
#define OCHECK(c, ...) \
    do { if (c) printf("ok   source list: " __VA_ARGS__); else { printf("FAIL source list: " __VA_ARGS__); bad++; } \
         putchar('\n'); } while (0)
static void osd_rest(struct osd *s)
{
    for (int i = 0; i < 200 && osd_roll(s, 33); i++)
        ;
}
/* The brightest red in rows y0..y1 at the middle columns. */
static int osd_peak(const uint32_t *px, int y0, int y1)
{
    int m = 0;
    for (int y = y0; y <= y1; y++)
        for (int x = 200; x < 760; x++)
            if ((px[y * OSD_W + x] >> 24) > 0x80 && (int)((px[y * OSD_W + x] >> 16) & 255) > m)
                m = (px[y * OSD_W + x] >> 16) & 255;
    return m;
}
static int test_osd(void)
{
    int bad = 0;
    static struct rc_entry l[6];
    static struct osd s;
    const char *nm[] = { "Alpha", "Bravo", "Charlie", "Delta", "Echo", "Foxtrot" };
    for (int i = 0; i < 6; i++)
        snprintf(l[i].stream, sizeof l[i].stream, "%s", nm[i]);
    osd_aim(&s, l[0].stream, sizeof l[0], 5, 2, 1, 1000);
    OCHECK(s.active && s.n == 5 && !strcmp(s.names[4], "Echo") && s.target == 2 && s.pos == 1 && s.until == 6000,
           "a new list rolls in from a step away (%g -> %g)", s.pos, s.target);
    osd_rest(&s);
    OCHECK(s.pos == 2, "and comes to rest on the choice");
    osd_aim(&s, l[0].stream, sizeof l[0], 5, 3, 1, 2000);
    OCHECK(s.target == 3 && s.pos == 2 && s.until == 7000, "next: on from where it is, 5 s more");
    osd_rest(&s);
    s.target = s.pos = 0;
    osd_aim(&s, l[0].stream, sizeof l[0], 5, 4, -1, 2000);
    OCHECK(s.target == -1, "previous from the first: up to the last (%g)", s.target);
    osd_roll(&s, 33);
    OCHECK(s.target == 4 && s.pos > 4 && s.pos < 5, "kept near the list (%g -> %g)", s.pos, s.target);
    osd_aim(&s, l[0].stream, sizeof l[0], 6, 0, 1, 2000);
    OCHECK(s.n == 6 && s.target == 0 && s.pos == -1, "another list starts again");
    static struct osd two;
    osd_aim(&two, l[0].stream, sizeof l[0], 2, 1, 1, 0);
    osd_rest(&two);
    osd_aim(&two, l[0].stream, sizeof l[0], 2, 0, 1, 0);
    OCHECK(two.target == 2, "two sources: next always rolls down (%g)", two.target);

    FT_Library lib;
    FT_Face f = NULL;
    FT_Init_FreeType(&lib);
    FT_New_Face(lib, "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0, &f);
    uint32_t *px = malloc((size_t)OSD_W * OSD_H * 4);
    static struct osd d;
    osd_aim(&d, l[0].stream, sizeof l[0], 5, 2, 1, 0);
    osd_rest(&d);
    osd_draw(f, px, &d, 1);
    int c = osd_peak(px, 250, 290), u1 = osd_peak(px, 186, 222), d1 = osd_peak(px, 314, 350);
    int u2 = osd_peak(px, 122, 158), d2 = osd_peak(px, 378, 414);
    OCHECK(f && c > 240 && u1 > d2 && d1 > u2 && u1 < c && u2 > 0x30 && d2 > 0x30,
           "five names, fainter further out (%d %d %d %d %d)", u2, u1, c, d1, d2);
    OCHECK(!px[0] && !px[OSD_W * 60 + 480] && px[OSD_W * 270 + 186] >> 24 == 0xC0, "on a panel, clear around it");
    osd_draw(f, px, &d, 0.5);
    OCHECK(abs((int)(px[OSD_W * 270 + 186] >> 24) - 0x60) < 4, "fading: half as solid (%02x)",
           px[OSD_W * 270 + 186] >> 24);
    osd_draw(f, px, &two, 1);
    OCHECK(osd_peak(px, 186, 222) > 0x30 && osd_peak(px, 314, 350) < 0x30 && !(px[OSD_W * 345 + 480] >> 24),
           "two sources: each once, the other above");
    if (getenv("OSD")) { /* how it looks: at rest, rolling, with three sources, over grey */
        FILE *pf = fopen(getenv("OSD"), "wb");
        fprintf(pf, "P6\n%d %d\n255\n", OSD_W, OSD_H * 3);
        static struct osd three;
        osd_aim(&three, l[0].stream, sizeof l[0], 3, 1, 1, 0);
        osd_rest(&three);
        struct osd roll = d;
        roll.pos = 2.4;
        const struct osd *show[] = { &d, &roll, &three };
        for (int k = 0; k < 3; k++) {
            osd_draw(f, px, show[k], 1);
            for (int p = 0; p < OSD_W * OSD_H; p++) {
                unsigned a = px[p] >> 24, bg = 0x80 + ((p % OSD_W) / 40 + p / OSD_W / 40) % 2 * 0x30;
                for (int sh = 16; sh >= 0; sh -= 8)
                    fputc((((px[p] >> sh) & 255) * a + bg * (255 - a)) / 255, pf);
            }
        }
        fclose(pf);
    }
    char out[80];
    FT_Set_Pixel_Sizes(f, 0, 44);
    osd_fit(f, "A very long stream name that is far too wide for the list", out, sizeof out, 536);
    OCHECK(text_width_f(f, out) <= 536 && strstr(out, "\xE2\x80\xA6"), "a long name shortened: %s", out);
    free(px);
    FT_Done_Face(f);
    FT_Done_FreeType(lib);
    return bad;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *native = getenv("PINDI_TEST_NATIVE");
    native_run = native && *native;
    int fails = test_soft_rows();
    fails += test_gpu();
    fake.find_create_v2 = f_find_create;
    fake.find_destroy = f_find_destroy;
    fake.find_get_current_sources = f_find_sources;
    fake.find_wait_for_sources = f_find_wait;
    fake.recv_create_v3 = f_recv_create;
    fake.recv_destroy = f_recv_destroy;
    fake.recv_capture_v3 = f_capture;
    fake.recv_free_video_v2 = f_free_video;
    fake.recv_free_audio_v3 = f_free_audio;
    fake.recv_set_tally = f_set_tally;
    fake.recv_get_no_connections = f_conns;
    fake.recv_get_performance = f_perf;
    fake.recv_send_metadata = f_recv_metadata;
    fake.recv_free_metadata = f_free_metadata;
    fake.send_create = f_send_create;
    fake.send_destroy = f_send_destroy;
    fake.send_get_no_connections = f_send_conns;
    fake.send_send_video_v2 = f_send_video;
    fake.send_send_audio_v3 = f_send_audio;
    ndi = &fake;
    snprintf(serial, sizeof serial, "TEST");
    mkdir(RUN_DIR, 0755);
    mkdir(CTL_DIR, 0755);
    unlink(CTL_DIR "/mixer");
    unlink(RUN_DIR "/mixer"); /* (the run before) */
    mkdir("/run/avahi-daemon", 0755);
    fclose(fopen("/run/avahi-daemon/socket", "w"));
    start_ms = now_ms();
    if (pipe2(wake_pipe, O_CLOEXEC | O_NONBLOCK))
        return 1;
    fails += test_forward();
    fails += test_osd();

    setenv("PINDI_MIXER", "1", 1);
    setenv("PINDI_MIXER_SRC1", "CAM 1", 1);
    setenv("PINDI_MIXER_SRC1_LABEL", "Pulpit", 1);
    setenv("PINDI_MIXER_SRC2", "CAM 2", 1);
    setenv("PINDI_MIXER_SRC3", "HOSTC (CAM 3)", 1); /* the whole NDI name works too */
    setenv("PINDI_MIXER_SRC3_IP", "10.0.0.3", 1);
    setenv("PINDI_MIXER_SRC5", "Lower thirds", 1);
    setenv("PINDI_MIXER_SRC6", "Not on the network", 1);
    setenv("PINDI_MIXER_SRC10", "CAM 2", 1); /* source 10: the same stream as 2, on the last tile */
    setenv("PINDI_MIXER_OVERLAY", "Lower thirds", 1);
    setenv("PINDI_OUT1_MIXER", "program", 1);
    setenv("PINDI_OUT2_MIXER", "preview", 1);
    setenv("PINDI_OUT3_MIXER", "multiview", 1);
    nout = 4;
    for (int i = 0; i < nout; i++) {
        mem_output(&outs[i], i + 1);
        configure_output(&outs[i]);
        outs[i].audio_s = "off";
    }
    fsrc[3].p_ndi_name = "PROPRES (Lower thirds)";
    configure_mixer();
    struct output *P = &outs[0], *V = &outs[1], *M = &outs[2];
    CHECK(mix.on && P->mix_role == MIX_PROGRAM && V->mix_role == MIX_PREVIEW && M->mix_role == MIX_MULTIVIEW &&
          outs[3].mix_role == MIX_NONE, "roles from PINDI_OUT<n>_MIXER (output 4 has none)");
    bool composed = strcmp(cfg("PINDI_MIXER_COMPOSE", "1"), "0") != 0;
    CHECK(mix.composed == composed && !strcmp(P->ov_target, composed ? "" : "Lower thirds") && !*V->ov_target,
          "%s", composed ? "the overlay is in the pictures" : "overlay on program only");
    CHECK(__atomic_load_n(&P->ov_mute, __ATOMIC_RELAXED), "the overlay starts off");
    CHECK(mix.program == 1 && mix.preview == 2, "start: program 1, preview 2");

    /* A restart: the web UI last asked for program 2, then the keypad made it 1 (the state reached, newer). */
    ctl("program=2\npreview=1\noverlay=0\n");
    usleep(20000);
    write_file_atomic(RUN_DIR "/mixer", "program=1\npreview=2\noverlay=0\nblank=0\nfreeze=0\n");
    mix.ctl_mtime = mix.ctl_ino = 0; /* the web UI's state not taken yet, as at start */
    mix_restore();
    CHECK(mix.program == 1 && mix.preview == 2, "restart: the keypad's newer state kept (program %d, preview %d)",
          mix.program, mix.preview);

    mix_start();
    CHECK(mix.av_started && mix.mv_started, "threads started");
    CHECK(nfsend == 3 && mix.ndi[0].started && mix.ndi[1].started && mix.ndi[2].started,
          "NDI outputs PROGRAM, PREVIEW, MULTIVIEW (%d)", nfsend);

    int t = wait_for(P, 1, 3000);
    CHECK(t >= 0, "program output shows source 1 (after %d ms)", t);
    usleep(2500000);
    CHECK(ovl_receivers() == 1 && fsend_get("PROGRAM").frames == 0, /* the multiview shows PROGRAM: its overlay */
          "no one receives NDI PROGRAM: nothing sent (the overlay received for the multiview, %d)", ovl_receivers());
    fsend_conns = 1;
    uint64_t o0 = now_ms();
    while (!ovl_receivers() && now_ms() - o0 < 4000)
        usleep(10000);
    CHECK(ovl_receivers() == 1, "a receiver of NDI PROGRAM: the overlay received for it (after %llu ms)",
          (unsigned long long)(now_ms() - o0));
    t = wait_send("PROGRAM", 1, 2000);
    CHECK(t >= 0, "NDI PROGRAM sends source 1 (after %d ms)", t);
    t = wait_send("PREVIEW", 2, 2000);
    CHECK(t >= 0, "NDI PREVIEW sends source 2 (after %d ms)", t);
    struct fsend fs = fsend_get("PROGRAM");
    CHECK(fs.w == 1920 && fs.h == 1080, "NDI PROGRAM: 1920x1080 (%dx%d)", fs.w, fs.h);
    t = wait_for(V, 2, 3000);
    CHECK(t >= 0, "preview output shows source 2 (after %d ms)", t);
    usleep(300000);
    int full = n_created_full;
    CHECK(full == 2, "two full-quality receivers (%d)", full);
    CHECK(tally_of(0, NDIlib_recv_bandwidth_highest, true) == 1 && tally_of(1, NDIlib_recv_bandwidth_highest, false) == 1,
          "tally: source 1 program, source 2 preview");

    /* Cut: program and preview swap, no new receiver; the first program frame after it is source 2's. */
    take_frame(P, 0, 0, NULL);
    uint64_t t0 = now_ms();
    ctl("program=2\npreview=1\noverlay=0\n");
    t = wait_for(P, 2, 2000);
    int first_other = 0;
    TIMED(t >= 0 && t <= 60, "cut: program shows source 2 after %d ms (<= 60: one pass plus a frame)", t);
    t = wait_for(V, 1, 2000);
    CHECK(t >= 0, "cut: preview shows source 1");
    t = wait_send("PROGRAM", 2, 500);
    TIMED(t >= 0 && t <= 60, "cut: NDI PROGRAM sends source 2 after %d ms", t);
    CHECK(wait_send("PREVIEW", 1, 500) >= 0, "cut: NDI PREVIEW sends source 1");
    CHECK(n_created_full == full, "cut: no new receiver (%d made in all)", n_created_full);
    usleep(100000);
    CHECK(tally_of(1, NDIlib_recv_bandwidth_highest, true) == 1 && tally_of(0, NDIlib_recv_bandwidth_highest, false) == 1,
          "tally follows the cut");
    for (int i = 0; i < 20; i++) { /* no frame of the old program afterwards */
        int Y = take_frame(P, 100, 100, NULL);
        if (Y >= 0 && src_of(Y) != 2)
            first_other++;
        usleep(10000);
    }
    CHECK(!first_other, "cut: no frame of the old program after the new one (%llu ms checked)",
          (unsigned long long)(now_ms() - t0));

    /* A source that was not on preview: a new receiver; the preview stays where it is. */
    ctl("program=3\npreview=1\noverlay=0\n");
    t = wait_for(P, 3, 3000);
    CHECK(t >= 0, "program 3 (not preloaded) after %d ms", t);
    CHECK(n_created_full == full + 1, "one new receiver for it (%d)", n_created_full - full);
    CHECK(wait_for(V, 1, 1000) >= 0, "preview still source 1");

    /* Program = preview: one receiver, the preview output shows the program. */
    ctl("program=3\npreview=3\noverlay=0\n");
    usleep(200000);
    CHECK(wait_for(V, 3, 1000) >= 0, "program = preview: preview output shows source 3");
    int live = 0;
    pthread_mutex_lock(&flock);
    for (int i = 0; i < nfrecv; i++)
        live += frecvs[i]->alive && frecvs[i]->bw != NDIlib_recv_bandwidth_lowest && !frecvs[i]->ovl;
    pthread_mutex_unlock(&flock);
    CHECK(live == 1, "program = preview: one full receiver (%d)", live);

    /* A cut to a source of another size and pixel format that sends a still picture once a second (CAM 3 here:
     * 1280x720 BGRA): on air at once from the frame the preview kept, with no change of the output's buffers
     * (which puts the splash up). */
    ctl("program=1\npreview=3\noverlay=0\n");
    CHECK(wait_for(P, 1, 3000) >= 0, "program 1, preview 3 (the still picture)");
    usleep(1500000);
    take_frame(P, 0, 0, NULL);
    ctl("program=3\npreview=1\noverlay=0\n");
    t = wait_for(P, 3, 2000);
    pthread_mutex_lock(&P->lock);
    bool same_bufs = !P->want_realloc && P->pw == 1920 && P->ph == 1080 && P->pfmt == DRM_FORMAT_UYVY;
    pthread_mutex_unlock(&P->lock);
    TIMED(t >= 0 && t <= 60, "cut to a still picture: on air after %d ms (<= 60, not at its next frame)", t);
    CHECK(same_bufs, "cut to 1280x720 BGRA: shown as 1920x1080 UYVY, the output's buffers unchanged");
    ctl("program=1\npreview=3\noverlay=0\n");
    t = wait_for(P, 1, 2000);
    TIMED(t >= 0 && t <= 60, "and back: program 1 after %d ms", t);
    ctl("program=3\npreview=1\noverlay=0\n");
    CHECK(wait_for(P, 3, 2000) >= 0, "program 3 again");

    /* Overlay. */
    ctl("program=3\npreview=1\noverlay=1\n");
    usleep(100000);
    CHECK(!__atomic_load_n(&P->ov_mute, __ATOMIC_RELAXED), "overlay on: program overlay shown");
    ctl("program=7\npreview=99\noverlay=1\n");
    usleep(100000);
    CHECK(mix.program == 3 && mix.preview == 1, "sources not set up are ignored");

    /* State file. */
    char st[1024] = "";
    FILE *f = fopen(RUN_DIR "/mixer", "r");
    if (f) {
        st[fread(st, 1, sizeof st - 1, f)] = 0;
        fclose(f);
    }
    printf("---- " RUN_DIR "/mixer:\n%s----\n", st);
    CHECK(strstr(st, "program=3\npreview=1\noverlay=1\n") && strstr(st, "src1=live") &&
          strstr(st, "src6=not found"), "state file");
    char ost[1024] = "";
    f = fopen(RUN_DIR "/out1.status", "r");
    if (f) {
        ost[fread(ost, 1, sizeof ost - 1, f)] = 0;
        fclose(f);
    }
    printf("---- out1.status:\n%s----\n", ost);

    /* A cut to a source with no picture (not on the network): black at once, never the splash. */
    ctl("program=6\npreview=1\noverlay=1\n");
    usleep(100000);
    int by = take_frame(P, 960, 540, NULL);
    usleep(3500000);
    pthread_mutex_lock(&P->lock);
    bool splash = P->want_splash;
    pthread_mutex_unlock(&P->lock);
    TIMED(by == 16 && !splash, "program source missing: black at once (Y %d), no splash after 3 s", by);
    f = fopen(RUN_DIR "/out1.status", "r");
    if (f) {
        ost[fread(ost, 1, sizeof ost - 1, f)] = 0;
        fclose(f);
    }
    printf("---- out1.status:\n%s----\n", ost);
    pthread_mutex_lock(&P->lock);
    printf("splash text: %s\n", P->splash_msg);
    pthread_mutex_unlock(&P->lock);

    /* Multiview picture. */
    ctl("program=2\npreview=1\noverlay=1\n");
    usleep(500000);
    static uint8_t mv[3840 * 1080];
    take_frame(M, 0, 0, NULL);
    usleep(100000);
    int Y = take_frame(M, 960 + 100, 100, mv);
    CHECK(Y >= 0, "multiview frame");
    dump_ppm(mv, getenv("OUT") ? getenv("OUT") : "multiview.ppm");
    /* Program view (right, top) shows source 2's bars; its border is red. */
    const uint8_t *p = mv + (size_t)2 * 3840 + (size_t)(962 & ~1) * 2;
    CHECK(p[1] == 63 && p[2] == 240, "program view border red (Y %d V %d)", p[1], p[2]);
    p = mv + (size_t)2 * 3840 + 4 * 2;
    CHECK(p[1] == 173, "preview view border green (Y %d)", p[1]);
    /* Overlay on: the lower third's box (BGRA 200/60/30, alpha 200, in the middle third) over the large views; the
     * source that is the overlay (5) framed red. */
    int bx = 960 + 480, bg = mv[(size_t)100 * 3840 + (size_t)bx * 2 + 1], gY = ((47 * 30 + 157 * 60 + 16 * 200 + 128) >> 8) + 16;
    int want = (bg * 55 + gY * 200 + 127) / 255, got = mv[(size_t)270 * 3840 + (size_t)bx * 2 + 1];
    CHECK(abs(got - want) <= 2, "overlay over the program view (Y %d, %d expected; %d without)", got, want, bg);
    bx = 480;
    bg = mv[(size_t)100 * 3840 + (size_t)bx * 2 + 1];
    want = (bg * 55 + gY * 200 + 127) / 255;
    got = mv[(size_t)270 * 3840 + (size_t)bx * 2 + 1];
    CHECK(abs(got - want) <= 2, "overlay over the preview view, as on NDI PREVIEW (Y %d, %d expected)", got, want);
    /* The large views are NDI PROGRAM's and PREVIEW's very pictures, made smaller: pixel for pixel (inside the
     * border and above the label bar). */
    static uint8_t half[960 * 540 * 2];
    for (int b = 0; b < 2; b++) {
        const char *nm = b ? "PROGRAM" : "PREVIEW";
        uint8_t *sent = malloc(NDI_OUT_SZ);
        pthread_mutex_lock(&flock);
        bool have = false;
        for (int i = 0; i < nfsend; i++)
            if (!strcmp(fsends[i].name, nm) && fsends[i].last) {
                memcpy(sent, fsends[i].last, NDI_OUT_SZ);
                have = true;
            }
        pthread_mutex_unlock(&flock);
        int diff = -1;
        if (have) {
            uyvy_scale(sent, 1920, 1080, 3840, half, 960, 540, 1920);
            diff = 0;
            for (int y = 8; y < 540 - 46; y++)
                diff += memcmp(mv + (size_t)y * 3840 + (size_t)(b * 960 + 8) * 2, half + (size_t)y * 1920 + 16,
                               (960 - 16) * 2) != 0;
        }
        free(sent);
        CHECK(diff == 0, "multiview %s view = NDI %s's picture (%d rows differ)", nm, nm, diff);
    }
    /* With no one receiving them (made for the multiview alone, only the rows it takes): the same views. */
    static uint8_t mv2[3840 * 1080];
    fsend_conns = 0;
    usleep(300000);
    take_frame(M, 0, 0, NULL);
    usleep(100000);
    take_frame(M, 0, 0, mv2);
    fsend_conns = 1;
    int vdiff = 0;
    for (int y = 8; y < 540 - 46; y++)
        vdiff += memcmp(mv + (size_t)y * 3840 + 16, mv2 + (size_t)y * 3840 + 16, (1920 - 32) * 2) != 0;
    CHECK(vdiff == 0, "no one receiving NDI PROGRAM and PREVIEW: the same large views (%d rows differ)", vdiff);
    p = mv + (size_t)542 * 3840 + (size_t)(1536 + 100) * 2;
    CHECK(p[1] == 63 && p[2] == 240, "the overlay's own source (5) framed red (Y %d V %d)", p[1], p[2]);
    CHECK(tally_of(3, NDIlib_recv_bandwidth_highest, true) >= 1, "program tally to the overlay's sender");
    ctl("program=2\npreview=1\noverlay=0\n");
    usleep(300000);
    take_frame(M, 0, 0, NULL);
    usleep(100000);
    take_frame(M, 0, 0, mv);
    got = mv[(size_t)270 * 3840 + (size_t)(960 + 480) * 2 + 1];
    bg = mv[(size_t)100 * 3840 + (size_t)(960 + 480) * 2 + 1];
    CHECK(got == bg, "overlay off: none over the program view (Y %d, %d above)", got, bg);
    p = mv + (size_t)542 * 3840 + (size_t)(1536 + 100) * 2;
    CHECK(p[1] == 60, "overlay off: source 5 framed grey again (Y %d)", p[1]);
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 3000 && (tally_of(3, NDIlib_recv_bandwidth_lowest, true) ||
                                                        tally_of(3, NDIlib_recv_bandwidth_highest, true));)
        usleep(10000); /* (slow under emulation) */
    CHECK(tally_of(3, NDIlib_recv_bandwidth_lowest, true) == 0 && tally_of(3, NDIlib_recv_bandwidth_highest, true) == 0,
          "overlay off: no program tally to its sender");

    /* BLANK: program black (and silent), no program tally; and back. */
    CHECK(wait_for(P, 2, 1000) >= 0, "program 2 before BLANK");
    ctl("program=2\npreview=1\noverlay=1\nblank=1\n");
    usleep(150000);
    int Yb = -1;
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 300; usleep(5000)) {
        int y = take_frame(P, 100, 100, NULL);
        if (y >= 0)
            Yb = y;
    }
    CHECK(Yb == 16, "BLANK: program black (Y %d)", Yb);
    CHECK(fsend_get("PROGRAM").y_top == 16, "BLANK: NDI PROGRAM black (Y %d)", fsend_get("PROGRAM").y_top);
    int fr0 = fsend_get("PROGRAM").frames;
    usleep(500000);
    CHECK(fsend_get("PROGRAM").frames - fr0 >= 2, "BLANK: NDI PROGRAM sends black again while still (%d in 0.5 s)",
          fsend_get("PROGRAM").frames - fr0);
    CHECK(__atomic_load_n(&P->ov_mute, __ATOMIC_RELAXED), "BLANK: overlay off with it");
    CHECK(tally_of(1, NDIlib_recv_bandwidth_highest, true) == 0, "BLANK: no program tally");
    st[0] = 0;
    if ((f = fopen(RUN_DIR "/mixer", "r"))) {
        st[fread(st, 1, sizeof st - 1, f)] = 0;
        fclose(f);
    }
    CHECK(strstr(st, "blank=1\n") != NULL, "BLANK published");
    ctl("program=2\npreview=1\noverlay=0\nblank=0\n");
    t = wait_for(P, 2, 500);
    TIMED(t >= 0 && t <= 60, "BLANK off: program 2 again after %d ms", t);
    for (uint64_t q0 = now_ms(); tally_of(1, NDIlib_recv_bandwidth_highest, true) != 1 && now_ms() - q0 < 200;)
        usleep(1000); /* told in the loop that posts the picture: just after it */
    CHECK(tally_of(1, NDIlib_recv_bandwidth_highest, true) == 1, "BLANK off: program tally again");

    /* The overlay over NDI PROGRAM (the displays have it on a plane of their own). */
    ctl("program=2\npreview=1\noverlay=1\nblank=0\n");
    usleep(400000);
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 3000; usleep(10000)) { /* (slow under emulation) */
        struct fsend a = fsend_get("PROGRAM"), b = fsend_get("PREVIEW");
        if (a.y_mid != a.y_top && b.y_mid != b.y_top)
            break;
    }
    fs = fsend_get("PROGRAM");
    CHECK(src_of(fs.y_top) == 2 && fs.y_mid != fs.y_top && fs.y_mid > 0,
          "overlay on: over NDI PROGRAM's middle third (Y %d, %d above)", fs.y_mid, fs.y_top);
    fs = fsend_get("PREVIEW");
    CHECK(src_of(fs.y_top) == 1 && fs.y_mid != fs.y_top && fs.y_mid > 0,
          "overlay on: over NDI PREVIEW's middle third too (Y %d, %d above)", fs.y_mid, fs.y_top);
    if (composed) { /* the screens show the pictures NDI sends: compared whole, the sources' pictures being still */
        static uint8_t scr[3840 * 1080];
        for (int i = 0; i < 2; i++) {
            struct output *o = i ? V : P;
            const char *name = i ? "PREVIEW" : "PROGRAM";
            int y = -1;
            for (uint64_t t0 = now_ms(); y < 0 && now_ms() - t0 < 1000; usleep(2000))
                y = take_frame(o, 100, 100, scr);
            usleep(100000);
            CHECK(y >= 0 && !memcmp(scr, fsend_get(name).last, sizeof scr),
                  "composed: the %s screen's picture is NDI %s's, overlay and all", name, name);
        }
    }
    ctl("program=2\npreview=1\noverlay=0\nblank=0\n");
    usleep(300000);
    fs = fsend_get("PROGRAM");
    CHECK(fs.y_mid == fs.y_top, "overlay off: none over NDI PROGRAM (Y %d, %d)", fs.y_mid, fs.y_top);

    /* With a program display that receives the overlay (its overlay thread, played here), NDI PROGRAM takes its
     * pictures: no receiver of its own. */
    if (!composed) {
    CHECK(mix_ovl_out == P, "the program display's overlay receiver feeds NDI PROGRAM");
    P->ov_thr_started = true;
    ctl("program=2\npreview=1\noverlay=1\nblank=0\n");
    int ovr = -1;
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 1000 && !__atomic_load_n(&mix.ovl_want, __ATOMIC_RELAXED);)
        usleep(10000);
    usleep(100000);
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 3000 && ovl_receivers();)
        usleep(10000); /* its own receiver closes (slow under emulation) */
    ovr = ovl_receivers();
    struct frecv lt = { .src = 3, .bw = NDIlib_recv_bandwidth_highest };
    NDIlib_video_frame_v2_t lv;
    f_capture((NDIlib_recv_instance_t)&lt, &lv, NULL, NULL, 0); /* a lower third, 1920x1080 BGRA */
    mix_ovl_put(&lv);
    f_free_video(NULL, &lv);
    usleep(300000);
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 3000; usleep(10000)) { /* (slow under emulation) */
        struct fsend a = fsend_get("PROGRAM");
        if (a.y_mid != a.y_top)
            break;
    }
    fs = fsend_get("PROGRAM");
    CHECK(__atomic_load_n(&mix.ovl_want, __ATOMIC_RELAXED) && ovr == 0 && src_of(fs.y_top) == 2 &&
              fs.y_mid != fs.y_top,
          "shared overlay: over NDI PROGRAM (Y %d, %d above), %d receivers of its own", fs.y_mid, fs.y_top, ovr);
    ctl("program=2\npreview=1\noverlay=0\nblank=0\n");
    usleep(200000);
    CHECK(!__atomic_load_n(&mix.ovl_want, __ATOMIC_RELAXED), "shared overlay: not wanted while off");
    P->ov_thr_started = false;
    }
    fs = fsend_get("MULTIVIEW");
    CHECK(fs.frames > 10 && fs.w == 1920, "NDI MULTIVIEW sends (%d pictures)", fs.frames);
    int pv0 = fsend_get("PREVIEW").frames, pg0 = fsend_get("PROGRAM").frames;
    usleep(1000000);
    int pv = fsend_get("PREVIEW").frames - pv0, pg = fsend_get("PROGRAM").frames - pg0;
    TIMED(pv >= 25 && pv <= 34 && pg >= 50, "NDI PREVIEW at most 30 fps (%d in 1 s), PROGRAM in full (%d)", pv, pg);
    mix.preview_fps = 15; /* PINDI_MIXER_PREVIEW_FPS=15 */
    pv0 = fsend_get("PREVIEW").frames;
    int vf = 0;
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 1000; usleep(2000))
        vf += take_frame(V, 10, 10, NULL) >= 0;
    pv = fsend_get("PREVIEW").frames - pv0;
    TIMED(vf >= 12 && vf <= 17 && pv >= 12 && pv <= 17, "preview at 15 fps: the preview output %d in 1 s, NDI PREVIEW %d",
          vf, pv);
    mix.preview_fps = 30;
    mix.program_fps = 30; /* PINDI_MIXER_PROGRAM_FPS=30: 1080p30 of a 60p source */
    pg0 = fsend_get("PROGRAM").frames;
    int pf = 0;
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 1000; usleep(2000))
        pf += take_frame(P, 10, 10, NULL) >= 0;
    pg = fsend_get("PROGRAM").frames - pg0;
    TIMED(pf >= 26 && pf <= 34 && pg >= 26 && pg <= 34, "program at 30 fps: the program output %d in 1 s, NDI PROGRAM %d",
          pf, pg);
    mix.program_fps = 0;

    /* FREEZE: the program outputs keep their picture while the source goes on (sound too); a cut ends it. */
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=0\n");
    CHECK(wait_for(P, 2, 1000) >= 0, "program 2 before FREEZE");
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=1\n");
    usleep(150000);
    take_frame(P, 100, 100, NULL);
    usleep(300000);
    int fy = take_frame(P, 100, 100, NULL);
    CHECK(fy < 0 && mix.freeze, "FREEZE: no new program frames (%d)", fy);
    fs = fsend_get("PROGRAM");
    CHECK(src_of(fs.y_top) == 2, "FREEZE: NDI PROGRAM holds the frozen picture (Y %d)", fs.y_top);
    CHECK(tally_of(1, NDIlib_recv_bandwidth_highest, true) == 1, "FREEZE: program tally stays");
    {
        char sf[1024] = "";
        FILE *ff = fopen(RUN_DIR "/mixer", "r");
        if (ff) {
            sf[fread(sf, 1, sizeof sf - 1, ff)] = 0;
            fclose(ff);
        }
        CHECK(strstr(sf, "freeze=1\n") != NULL, "FREEZE published");
    }
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=0\n");
    t = wait_for(P, 2, 500);
    TIMED(t >= 0 && t <= 60, "FREEZE off: live again after %d ms", t);
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=1\n");
    usleep(150000);
    ctl("program=1\npreview=2\noverlay=0\nblank=0\nfreeze=1\n"); /* a cut */
    t = wait_for(P, 1, 500);
    CHECK(t >= 0 && !mix.freeze, "FREEZE: a cut ends it (program 1 after %d ms)", t);
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=0\n");
    CHECK(wait_for(P, 2, 500) >= 0, "program 2 again");

    /* FREEZE while BLANK: black stays, on the screens and over NDI; then BLANK off shows one held picture on both. */
    ctl("program=2\npreview=1\noverlay=0\nblank=1\nfreeze=0\n");
    usleep(300000);
    take_frame(P, 100, 100, NULL);
    ctl("program=2\npreview=1\noverlay=0\nblank=1\nfreeze=1\n");
    usleep(300000);
    fy = take_frame(P, 100, 100, NULL);
    fs = fsend_get("PROGRAM");
    CHECK(mix.blank && mix.freeze && fy < 0 && fs.y_top <= 20,
          "FREEZE while BLANK: the program stays black (screen %d, NDI PROGRAM Y %d)", fy, fs.y_top);
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=1\n");
    CHECK(wait_for(P, 2, 1000) >= 0, "FREEZE, then BLANK off: the picture is back");
    usleep(150000);
    take_frame(P, 100, 100, NULL);
    usleep(300000);
    fy = take_frame(P, 100, 100, NULL);
    fs = fsend_get("PROGRAM");
    CHECK(fy < 0 && mix.freeze && src_of(fs.y_top) == 2, "... and held (screen %d, NDI PROGRAM Y %d)", fy, fs.y_top);
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=0\n");
    CHECK(wait_for(P, 2, 500) >= 0, "FREEZE off after BLANK: live again");

    /* A preview source with no video: NDI PREVIEW (and the multiview's view of it) doesn't keep the one before. */
    ctl("program=2\npreview=6\noverlay=0\nblank=0\nfreeze=0\n");
    t = -1;
    for (uint64_t t0 = now_ms(); t < 0 && now_ms() - t0 < 5000; usleep(20000))
        if (fsend_get("PREVIEW").y_top == 16)
            t = (int)(now_ms() - t0);
    CHECK(t >= 0, "a preview source with no video: NDI PREVIEW black after %d ms", t);
    ctl("program=2\npreview=1\noverlay=0\nblank=0\nfreeze=0\n");
    CHECK(wait_send("PREVIEW", 1, 2000) >= 0, "preview 1 again over NDI");

    /* AUTO: a new transition number crossfades to the new program over PINDI_MIXER_FADE_MS (1 s). */
    ctl("program=1\npreview=2\noverlay=0\nblank=0\ntrans=1\n");
    uint64_t f0 = now_ms(), f_end = 0;
    int mids = 0, olds = 0, last = -1;
    while (now_ms() - f0 < 1500) {
        int y = take_frame(P, 100, 100, NULL);
        if (y >= 0) {
            last = y;
            if (y == src_y[1])
                olds++;
            else if (y > src_y[0] && y < src_y[1])
                mids++;
            else if (y == src_y[0] && !f_end)
                f_end = now_ms() - f0;
        }
        usleep(5000);
    }
    TIMED(mids >= 20, "AUTO: %d frames between the two sources", mids);
    TIMED(f_end >= 900 && f_end <= 1150, "AUTO: the new program alone after %llu ms (1 s fade)",
          (unsigned long long)f_end);
    CHECK(last == src_y[0], "AUTO: ends on source 1 (Y %d)", last);
    CHECK(tally_of(0, NDIlib_recv_bandwidth_highest, true) == 1, "AUTO: program tally to source 1");
    ctl("program=2\npreview=1\noverlay=0\nblank=0\ntrans=1\n");
    t = wait_for(P, 2, 500);
    TIMED(t >= 0 && t <= 60, "the same transition number: a cut (%d ms)", t);
    (void)olds;

    /* An interlaced source: its fields come apart in the "fastest" colour format, so it is received again as whole
     * frames, by program and multiview alike. */
    fields_src = 1; /* CAM 2: on program, and the multiview's tiles 2 and 10 (the same stream) */
    int fast = 0, frames = 0;
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 3000 && (fast || frames < 3); usleep(20000)) {
        fast = frames = 0;
        pthread_mutex_lock(&flock);
        for (int i = 0; i < nfrecv; i++)
            if (frecvs[i]->alive && frecvs[i]->src == 1 && !frecvs[i]->ovl) {
                fast += frecvs[i]->color == NDIlib_recv_color_format_fastest;
                frames += frecvs[i]->color == NDIlib_recv_color_format_UYVY_BGRA;
            }
        pthread_mutex_unlock(&flock);
    }
    CHECK(__atomic_load_n(&mix.fields[1], __ATOMIC_RELAXED) && !fast && frames == 3,
          "interlaced source: received again as whole frames (%d receivers, %d as fields)", frames, fast);
    t = wait_for(P, 2, 500);
    CHECK(t >= 0, "interlaced source: still on program (after %d ms)", t);
    fields_src = -1;

    /* Behind: the program's receiver drops frames. The preview and the multiview slow down, the program not. */
    for (uint64_t t0 = now_ms(); now_ms() - t0 < 5000 && !mix_is_behind(); usleep(100000))
        __atomic_add_fetch(&fake_dropped, 30, __ATOMIC_RELAXED); /* half of them */
    pv0 = fsend_get("PREVIEW").frames;
    pg0 = fsend_get("PROGRAM").frames;
    usleep(1000000);
    pv = fsend_get("PREVIEW").frames - pv0;
    pg = fsend_get("PROGRAM").frames - pg0;
    st[0] = 0;
    f = fopen(RUN_DIR "/mixer", "r");
    if (f) {
        st[fread(st, 1, sizeof st - 1, f)] = 0;
        fclose(f);
    }
    TIMED(mix_is_behind() && strstr(st, "behind=1\n") && mix_thumb_fps() == 5 && pv <= 17 && pg >= 50,
          "behind: NDI PREVIEW %d a second, PROGRAM %d, tiles at %d, published", pv, pg, mix_thumb_fps());
    __atomic_store_n(&mix.behind, false, __ATOMIC_RELAXED); /* (it would take 30 s without drops) */

    /* The program source stops sending: its last picture stays on air, no splash; then live again. */
    stall_src = 1;
    usleep(3600000);
    pthread_mutex_lock(&P->lock);
    splash = P->want_splash;
    pthread_mutex_unlock(&P->lock);
    int stale = take_frame(P, 960, 540, NULL);
    CHECK(!splash && (stale < 0 || src_of(stale) == 2), "program video stops: its last picture held, no splash (%d)", stale);
    stall_src = -1;
    t = wait_for(P, 2, 500);
    CHECK(t >= 0, "program video again after %d ms", t);

    /* Halving (the multiview's large views, a loop of its own) takes the same pixels as the general scaling's
     * formula. */
    {
        uint8_t *src = malloc(NDI_OUT_SZ), *fast = malloc((size_t)960 * 540 * 2);
        for (size_t i = 0; i < NDI_OUT_SZ; i++)
            src[i] = (uint8_t)(i * 2654435761u >> 13);
        uyvy_scale(src, 1920, 1080, 3840, fast, 960, 540, 1920);
        int bad = 0;
        for (int y = 0; y < 540; y++)
            for (int x = 0; x < 960; x += 2) {
                const uint8_t *sr = src + (size_t)(y * 1080 / 540) * 3840, *dr = fast + (size_t)y * 1920 + x * 2;
                int s0 = x * 1920 / 960, s1 = (x + 1) * 1920 / 960;
                const uint8_t *m = sr + (size_t)(s0 & ~1) * 2;
                bad += dr[0] != m[0] || dr[1] != sr[s0 * 2 + 1] || dr[2] != m[2] || dr[3] != sr[s1 * 2 + 1];
            }
        free(src);
        free(fast);
        CHECK(bad == 0, "halving: the same pixels as the general scaling (%d differ)", bad);
    }

    /* Frame rate limits: a 30p stream with jitter keeps all its pictures at 30; 60p at 30 gives every other
     * one; after a stall the schedule starts again; 0: all. */
    {
        uint64_t due = 0;
        int taken = 0;
        for (int i = 0; i < 300; i++) {
            uint64_t t = 1000 + (uint64_t)i * 1000 / 30 + (i % 3 == 1 ? 5 : i % 3 == 2 ? (uint64_t)-5 : 0);
            taken += rate_due(&due, t, 30);
        }
        int sixty = 0;
        due = 0;
        for (int i = 0; i < 600; i++)
            sixty += rate_due(&due, 1000 + (uint64_t)i * 1000 / 60, 30);
        due = 0;
        rate_due(&due, 1000, 30);
        bool stall = rate_due(&due, 5000, 30) && due > 5000000 && due <= 5033334 &&
                     !rate_due(&due, due / 1000 - 12, 30);
        int ticks = 0; /* a clock looked at every 5 ms (the multiview's): 30 a second, not more */
        due = 0;
        for (uint64_t t = 1000; t < 11000; t += 5)
            ticks += rate_due(&due, t, 30);
        due = 0;
        rate_due(&due, 9000, 30);
        bool back = rate_due(&due, 4000, 30) && due == 4033333; /* another sender's clock, behind */
        CHECK(taken == 300 && sixty == 300 && ticks >= 299 && ticks <= 301 && stall && back && rate_due(&due, 4001, 0),
              "frame rate limit (jittery 30p: %d of 300; 60p at 30: %d of 600; a clock: %d in 10 s)", taken, sixty,
              ticks);
    }

    /* The multiview's ticks on its screen's refreshes, from a loop that looks every 5 ms: the first at once, then
     * one every two refreshes of 60 Hz, also after a late one; the grid moving on with each refresh. */
    {
        const double per = 1e6 / 60, period = 2 * per;
        uint64_t last = 0, first = 0, prev = 0;
        int n = 0, bad = 0;
        for (uint64_t t = 1000000; t < 11000000; t += t == 5000000 ? 60000 : 5000) { /* (one slow loop) */
            double vbl = floor((double)t / per) * per; /* the latest refresh */
            uint64_t at = vbl_next(vbl, 4000, per, period, last, t);
            if (t < at)
                continue;
            if (!n++)
                first = t;
            else if (t < 5000000 || t > 5200000)
                bad += llabs((long long)(t - prev) - (long long)period) > 5000;
            prev = t;
            last = at;
        }
        CHECK(first - 1000000 <= 20000 && bad == 0 && n >= 297 && n <= 301,
              "multiview ticks on the screen's refreshes (first after %llu ms, %d in 10 s, %d uneven)",
              (unsigned long long)(first - 1000000) / 1000, n, bad);
    }

    /* The overlay's alpha: blended only between a row's first and last non-zero pixel. */
    {
        uint8_t row[40] = { 0 };
        int x0, x1, ok = 0;
        alpha_span(row, 40, &x0, &x1);
        ok += x0 == 0 && x1 == 0;
        row[0] = 1;
        alpha_span(row, 40, &x0, &x1);
        ok += x0 == 0 && x1 == 2;
        row[0] = 0;
        row[39] = 1;
        alpha_span(row, 40, &x0, &x1);
        ok += x0 == 38 && x1 == 40;
        row[13] = 1;
        alpha_span(row, 40, &x0, &x1);
        ok += x0 == 12 && x1 == 40;
        row[39] = 0;
        alpha_span(row, 40, &x0, &x1);
        ok += x0 == 12 && x1 == 14;
        CHECK(ok == 5, "overlay alpha spans (%d of 5)", ok);
    }

    /* The overlay blend for NDI PROGRAM (8 pixels at a time where it can) gives what the formula gives, over
     * clear, opaque and mixed runs. */
    {
        enum { W = 64 };
        uint8_t cv[MV_W * 2], ref[MV_W * 2], gy[W * 2], ga[W];
        uint32_t seed = 777;
        for (int i = 0; i < MV_W * 2; i++) {
            seed = seed * 1103515245 + 12345;
            cv[i] = (uint8_t)(seed >> 16);
        }
        for (int i = 0; i < W * 2; i++) {
            seed = seed * 1103515245 + 12345;
            gy[i] = (uint8_t)(seed >> 16);
        }
        for (int i = 0; i < W; i++) {
            seed = seed * 1103515245 + 12345;
            ga[i] = i < 8 ? 0 : i < 16 ? 255 : (uint8_t)(seed >> 16); /* also clear and opaque runs */
        }
        ga[0] = 1; /* a span from pixel 0 */
        ga[63] = 255;
        memcpy(ref, cv, sizeof cv);
        for (int x = 0; x < W; x += 2) {
            uint8_t *d = ref + x * 2;
            const uint8_t *g = gy + x * 2;
            unsigned a0 = ga[x], a1 = ga[x + 1], ac = (a0 + a1 + 1) / 2;
            d[0] = (uint8_t)((d[0] * (255 - ac) + g[0] * ac + 127) / 255);
            d[1] = (uint8_t)((d[1] * (255 - a0) + g[1] * a0 + 127) / 255);
            d[2] = (uint8_t)((d[2] * (255 - ac) + g[2] * ac + 127) / 255);
            d[3] = (uint8_t)((d[3] * (255 - a1) + g[3] * a1 + 127) / 255);
        }
        struct mv_view vw = { .x = 0, .y = 0, .w = W, .h = 1 };
        mv_ovl_blend(cv, &vw, gy, ga);
        int bad = 0;
        for (int i = 0; i < MV_W * 2; i++)
            bad += cv[i] != ref[i];
        CHECK(bad == 0, "overlay blend: as the formula (%d bytes differ)", bad);
    }

    /* A keyboard: its presses, as they come from the kernel; held keys and releases do nothing more. */
    ctl("program=1\npreview=2\noverlay=0\nblank=0\nfreeze=0\ntrans=1\n");
    usleep(200000);
    {
        int kp[2];
        if (pipe2(kp, O_NONBLOCK))
            return 1;
#define KEY(c, v) do { struct input_event e_ = { .type = EV_KEY, .code = (c), .value = (v) };                            \
        if (write(kp[1], &e_, sizeof e_) != sizeof e_ || !kb_read(kp[0])) fails++; } while (0)
        setenv("PINDI_MIXER_KEY_BLANK", "F5", 1);
        setenv("PINDI_MIXER_KEY_SRC2", "none", 1);
        kb_config();
        KEY(KEY_3, 1);
        KEY(KEY_3, 2);
        KEY(KEY_3, 0);
        CHECK(mix.preview == 3 && mix.program == 1, "keyboard: 3 selects the preview (%d)", mix.preview);
        KEY(KEY_KP5, 1);
        CHECK(mix.preview == 5, "keyboard: the number pad's 5 (%d)", mix.preview);
        KEY(KEY_2, 1);
        KEY(KEY_4, 1); /* no source 4 */
        CHECK(mix.preview == 5, "keyboard: a key taken away and one without a source do nothing (%d)", mix.preview);
        KEY(KEY_0, 1);
        CHECK(mix.preview == 10, "keyboard: 0 is source 10 (%d)", mix.preview);
        KEY(KEY_SPACE, 1);
        KEY(KEY_SPACE, 2); /* held: one cut */
        KEY(KEY_SPACE, 0);
        CHECK(mix.program == 10 && mix.preview == 1, "keyboard: Space cuts once (program %d)", mix.program);
        KEY(KEY_O, 1);
        KEY(KEY_F, 1);
        CHECK(mix.overlay && mix.freeze, "keyboard: O overlay, F freeze");
        KEY(KEY_B, 1);
        CHECK(!mix.blank, "keyboard: B does nothing once blank is on F5");
        KEY(KEY_F5, 1);
        CHECK(mix.blank, "keyboard: F5 blanks");
        KEY(KEY_F5, 1);
        KEY(KEY_T, 1);
        CHECK(!mix.blank && mix.program == 1 && mix.preview == 10, "keyboard: T transitions (program %d)", mix.program);
        KEY(KEY_PAUSE, 1);
        KEY(KEY_PAUSE, 2);
        KEY(KEY_PAUSE, 0);
        KEY(KEY_3, 1);
        KEY(KEY_SPACE, 1);
        CHECK(mix_locked() && mix.program == 1 && mix.preview == 10, "keyboard: Pause locks, keys do nothing (%d, %d)",
              mix.program, mix.preview);
        struct deck_look ll[15];
        deck_lay(3, 5, ll);
        bool all = ll[0].kind == DK_SRC;
        for (int i = 10; i < 15; i++)
            all &= ll[i].kind == DK_LOCKED;
        CHECK(all, "deck: locked, the bottom row says so");
        /* The padlock in the multiview's middle: its body (amber), gone once unlocked. */
        size_t at = (size_t)(540 + 10) * 3840 + (960 - 70) * 2;
        static uint8_t mvp[NDI_OUT_SZ];
        for (int lock = 1; lock >= 0; lock--) {
            bool amber = !lock;
            for (uint64_t q0 = now_ms(); amber != (lock == 1) && now_ms() - q0 < 3000; usleep(20000)) {
                pthread_mutex_lock(&flock);
                for (int i = 0; i < nfsend; i++)
                    if (!strcmp(fsends[i].name, "MULTIVIEW") && fsends[i].last)
                        memcpy(mvp, fsends[i].last, sizeof mvp);
                pthread_mutex_unlock(&flock);
                amber = mvp[at] == 58 && mvp[at + 1] == 170 && mvp[at + 2] == 162;
            }
            CHECK(amber == (lock == 1), "multiview: the padlock is %s (U %d, Y %d, V %d)", lock ? "shown" : "gone",
                  mvp[at], mvp[at + 1], mvp[at + 2]);
            if (lock)
                KEY(KEY_PAUSE, 1);
        }
        KEY(KEY_3, 1);
        deck_lay(3, 5, ll);
        CHECK(!mix_locked() && mix.preview == 3 && ll[11].kind == DK_CUT, "keyboard: Pause unlocks (preview %d)",
              mix.preview);
        close(kp[1]);
        CHECK(!kb_read(kp[0]), "keyboard: gone");
        close(kp[0]);
        CHECK(deck_known(0x1500, 0x3005) && !deck_known(0x413c, 0x2105), "keyboard: a keypad is not taken for one");
        usleep(1500000); /* the crossfade */
    }

    /* Keypads. The Mirabox driver: its key numbers, its key reports, its HID interface. */
    CHECK(mb_key_id(0) == 13 && mb_key_id(4) == 1 && mb_key_id(10) == 15 && mb_key_id(14) == 3 &&
          mb_key_id(15) == 16 && mb_key_id(17) == 18, "deck: Mirabox key numbers");
    {
        const uint8_t down13[11] = { 'A', 'C', 'K', 0, 0, 'O', 'K', 0, 0, 13, 1 };
        const uint8_t up3[11] = { 'A', 'C', 'K', 0, 0, 'O', 'K', 0, 0, 3, 0 };
        bool dn = false, dn2 = true;
        int s1 = mb_key(NULL, down13, sizeof down13, &dn), s2 = mb_key(NULL, up3, sizeof up3, &dn2);
        CHECK(s1 == 0 && dn && s2 == 14 && !dn2 && mb_key(NULL, (const uint8_t *)"xyz", 3, &dn) < 0,
              "deck: Mirabox key reports (slot %d down, slot %d up)", s1, s2);
        const uint8_t vendor[] = { 0x06, 0xa0, 0xff, 0x09, 0x01 }, kbd[] = { 0x05, 0x01, 0x09, 0x06 };
        CHECK(hid_usage_page(vendor, sizeof vendor) == 0xffa0 && hid_usage_page(kbd, sizeof kbd) == 1,
              "deck: HID usage pages");
    }

    /* The layout, on the Mirabox's 3 x 5 grid. */
    const struct deck_driver *mb = &deck_drivers[0];
    ctl("program=2\npreview=1\noverlay=1\nblank=0\ntrans=1\n");
    usleep(200000);
    struct deck_look looks[DECK_MAX_SLOTS];
    deck_lay(mb->rows, mb->cols, looks);
#define LK(r, c) looks[(r) * mb->cols + (c)]
    CHECK(LK(0, 1).kind == DK_SRC && LK(0, 1).program && LK(0, 0).preview && !LK(0, 2).program &&
          LK(2, 0).kind == DK_OVERLAY && LK(2, 0).on && LK(2, 3).kind == DK_BLANK && !LK(2, 3).on,
          "deck: tally and overlay on the keys");
    CHECK(LK(1, 4).kind == DK_SRC && LK(1, 4).k == 10 && LK(1, 3).kind == DK_NONE, "deck: source 10, row 2");
    deck_press(&LK(0, 3)); /* source 4: not set up */
    CHECK(mix.preview == 1, "deck: a key without a source does nothing (%d)", mix.preview);
    deck_press(&LK(0, 4)); /* source 5: preview */
    CHECK(mix.preview == 5, "deck: a source key sets the preview (%d)", mix.preview);
    deck_press(&LK(2, 1)); /* CUT */
    CHECK(mix.program == 5 && mix.preview == 2, "deck: CUT (program %d, preview %d)", mix.program, mix.preview);
    deck_press(&LK(2, 3)); /* BLANK */
    deck_lay(mb->rows, mb->cols, looks);
    CHECK(mix.blank && LK(2, 3).on && !LK(0, 4).program, "deck: BLANK on, no red frame");
    deck_press(&LK(2, 3));
    CHECK(!mix.blank, "deck: BLANK off");
    deck_press(&LK(2, 4)); /* FREEZE */
    deck_lay(mb->rows, mb->cols, looks);
    CHECK(mix.freeze && LK(2, 4).kind == DK_FREEZE && LK(2, 4).on, "deck: FREEZE on, the key lit");
    deck_press(&LK(2, 1)); /* CUT */
    CHECK(!mix.freeze, "deck: CUT ends FREEZE");

    /* Any grid: a 4 x 8 keypad has the sources in its first rows, the controls in its last. */
    {
        struct deck_look big[32];
        deck_lay(4, 8, big);
        CHECK(big[0].kind == DK_SRC && big[0].k == 1 && big[9].kind == DK_SRC && big[9].k == 10 &&
              big[10].kind == DK_NONE && big[24].kind == DK_OVERLAY && big[28].kind == DK_FREEZE &&
              big[29].kind == DK_NONE, "deck: a 4 x 8 grid");
        struct deck_look small[6];
        deck_lay(2, 3, small); /* 3 sources, 3 controls */
        CHECK(small[0].k == 1 && small[2].k == 3 && small[3].kind == DK_OVERLAY && small[5].kind == DK_AUTO,
              "deck: a 2 x 3 grid");
    }

    /* A layout from the settings: for the model it is set for, the default one for any other or a wrong one. */
    {
        struct deck_key keys[15], def[15];
        struct deck_look l[15];
        char text[256];
        const char *set = "cut,SRC10,none,src2,src2,blank,freeze,overlay,auto,src4,src1,none,none,none,cut";
        struct deck_driver other = *mb;
        other.pid = 0x3006;
        deck_keys_default(3, 5, def);
        deck_keys_text(def, 15, text, sizeof text);
        CHECK(!strcmp(text, "src1,src2,src3,src4,src5,src6,src7,src8,src9,src10,overlay,cut,auto,blank,freeze"),
              "deck: the default layout (%s)", text);
        CHECK(deck_keys_parse(text, 15, keys) && !memcmp(keys, def, sizeof def), "deck: it reads back the same");
        setenv("PINDI_MIXER_DECK_1500_3005", set, 1);
        deck_keys_load(mb, keys);
        deck_layout(keys, 15, l);
        CHECK(l[0].kind == DK_CUT && l[1].k == 10 && l[2].kind == DK_NONE && l[3].k == 2 && l[4].k == 2 &&
              l[5].kind == DK_BLANK && l[6].kind == DK_FREEZE && l[7].kind == DK_OVERLAY && l[8].kind == DK_AUTO &&
              l[9].kind == DK_NONE && l[10].k == 1 && l[14].kind == DK_CUT, "deck: a layout from the settings");
        int was = mix.preview;
        deck_press(&l[1]);
        CHECK(mix.preview == 10, "deck: its first row's source 10 (%d)", mix.preview);
        mix_set(0, was, -1, -1, -1, false);
        __atomic_store_n(&mix.locked, true, __ATOMIC_RELAXED);
        deck_layout(keys, 15, l);
        __atomic_store_n(&mix.locked, false, __ATOMIC_RELAXED);
        CHECK(l[0].kind == DK_LOCKED && l[1].kind == DK_SRC && l[2].kind == DK_NONE && l[8].kind == DK_LOCKED,
              "deck: locked, its controls say so wherever they are");
        deck_keys_load(&other, keys);
        CHECK(!memcmp(keys, def, sizeof def), "deck: another model starts with the default layout");
        static const char *const bad[] = { "cut", "src11,,,,,,,,,,,,,,", "cut,cut,cut,cut,cut,cut,cut,cut,cut,cut,cut,"
                                           "cut,cut,cut,cut,cut" };
        for (int i = 0; i < 3; i++) {
            setenv("PINDI_MIXER_DECK_1500_3005", bad[i], 1);
            deck_keys_load(mb, keys);
            CHECK(!memcmp(keys, def, sizeof def), "deck: a wrong layout (%d) is not used", i);
        }
        unsetenv("PINDI_MIXER_DECK_1500_3005");
        deck_report(mb);
        char line[512] = "", want[512];
        FILE *kf = fopen(RUN_DIR "/keypads", "r");
        if (kf) {
            if (!fgets(line, sizeof line, kf))
                line[0] = 0;
            fclose(kf);
        }
        snprintf(want, sizeof want, "1500_3005\tMirabox StreamDock 15-key\t3\t5\t1\t%s\n", text);
        CHECK(!strcmp(line, want), "deck: what the web interface is told");
    }

    struct deck_side side[DECK_SIDE_STATS];
    deck_side_stats(side, now_ms());
    usleep(300000);
    deck_side_stats(side, now_ms());
    CHECK(!strcmp(side[0].title, "CPU") && side[0].value[0] && side[1].sub[0] == 'R' &&
              !strcmp(side[2].title, "NET") && (!side[2].value[0] || strchr(side[2].value, '%')),
          "deck: side screen stats (%s %s | %s %s %s | %s %s)", side[0].title, side[0].value, side[1].title,
          side[1].value, side[1].sub, side[2].title, side[2].value[0] ? side[2].value : "-");
    if (getenv("DECK")) { /* the Mirabox as seen from the front */
        FT_Library dl;
        FT_Face df = NULL;
        FT_Init_FreeType(&dl);
        FT_New_Face(dl, "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0, &df);
        deck_press(&LK(2, 2)); /* AUTO: program 2, preview 5 */
        usleep(1200000);
        deck_lay(mb->rows, mb->cols, looks);
        const int K = mb->key_px, SP = mb->side_px, G = 8;
        const int W = mb->cols * K + (mb->cols + 1) * G + SP + G, H = mb->rows * K + (mb->rows + 1) * G;
        uint8_t *img = calloc((size_t)W * H * 3, 1);
        for (int slot = 0; slot < mb->rows * mb->cols + mb->side; slot++) {
            bool sd = slot >= mb->rows * mb->cols;
            int i = slot - mb->rows * mb->cols, n = sd ? SP : K;
            if (sd) {
                if (i == 1)
                    side[1].level = 1; /* as it looks when getting hot */
                deck_draw_side(df, deck_px, n, &side[i]);
            } else {
                deck_draw(df, deck_px, n, &looks[slot]);
            }
            int x0 = sd ? G + mb->cols * (K + G) : G + (slot % mb->cols) * (K + G);
            int y0 = sd ? G + i * (K + G) + (K - SP) / 2 : G + (slot / mb->cols) * (K + G);
            for (int y = 0; y < n; y++)
                for (int x = 0; x < n; x++) {
                    uint32_t v = deck_px[y * n + x];
                    uint8_t *d = img + ((size_t)(y0 + y) * W + x0 + x) * 3;
                    d[0] = v >> 16; d[1] = v >> 8; d[2] = v;
                }
        }
        FILE *pf = fopen(getenv("DECK"), "wb");
        fprintf(pf, "P6\n%d %d\n255\n", W, H);
        fwrite(img, 1, (size_t)W * H * 3, pf);
        fclose(pf);
        uint8_t rgb[95 * 95 * 3];
        for (int i = 0; i < 95 * 95; i++) {
            rgb[i * 3] = img[i * 3];
            rgb[i * 3 + 1] = img[i * 3 + 1];
            rgb[i * 3 + 2] = img[i * 3 + 2];
        }
        unsigned long jl = 0;
        unsigned char *j = deck_jpeg(rgb, 95, 95, &jl);
        CHECK(j && jl > 300 && jl < 65536, "deck: a key's JPEG (%lu bytes)", jl);
        free(j);
        free(img);
    }
#undef LK

    /* An output without a mixer role plays its own stream (receiver.c): it finds it and shows its frames, switches
     * live (the web UI's switch file, the TV remote), falls back to its backup when the main stream is not there,
     * and goes back to searching for a stream that is not on the network. */
    struct output *R = &outs[3];
    R->has_nv12 = true; /* as a Pi's display: software-decoded H.264 (4:2:0) goes on it as NV12 */
    set_target(R, "CAM 1", "", "");
    pthread_t rx_thr;
    pthread_create(&rx_thr, NULL, receiver, R);
    int rt = wait_for(R, 1, 10000);
    CHECK(rt >= 0, "receiver: output 4 shows CAM 1 (after %d ms)", rt);
    rt = wait_status(4, "state=playing", 2000);
    CHECK(rt >= 0 && status_has(4, "source=HOSTA (CAM 1)"), "receiver: its status says playing HOSTA (CAM 1)");
    write_file_atomic(CTL_DIR "/out4.source", "stream=CAM 2\nsource_ip=\nbackup=\n");
    rt = wait_for(R, 2, 8000);
    CHECK(rt >= 0, "receiver: a live switch to CAM 2 (after %d ms)", rt);
    write_file_atomic(CTL_DIR "/out4.source", "stream=Not on the network\nsource_ip=\nbackup=CAM 1\n");
    rt = wait_for(R, 1, 10000);
    CHECK(rt >= 2500, "receiver: the backup (CAM 1) after the main stream had 3 s to appear (after %d ms)", rt);
    CHECK(wait_status(4, "state=playing (backup)", 2000) >= 0, "receiver: its status says playing (backup)");
    pthread_mutex_lock(&R->lock);
    snprintf(R->rc_stream, sizeof R->rc_stream, "CAM 1");
    snprintf(R->rc_ip, sizeof R->rc_ip, "10.0.0.1");
    R->rc_backup[0] = 0;
    R->rc_pending = true;
    pthread_mutex_unlock(&R->lock);
    rt = wait_status(4, "state=playing", 8000); /* the main stream now, not "playing (backup)" */
    CHECK(rt >= 0 && status_has(4, "source=HOSTA (CAM 1)") && wait_for(R, 1, 3000) >= 0,
          "receiver: the TV remote's switch to CAM 1 from 10.0.0.1 (after %d ms)", rt);
    write_file_atomic(CTL_DIR "/out4.source", "stream=Not on the network\nsource_ip=\nbackup=\n");
    rt = wait_status(4, "state=searching", 3000);
    CHECK(rt >= 0, "receiver: a stream that is not there: searching (after %d ms)", rt);
    take_frame(R, 100, 100, NULL); /* the last one before the switch */
    usleep(500000);
    CHECK(take_frame(R, 100, 100, NULL) < 0, "receiver: nothing new shown while searching");
    write_file_atomic(CTL_DIR "/out4.source", "stream=CAM 2\nsource_ip=\nbackup=\n");
    rt = wait_for(R, 2, 8000);
    CHECK(rt >= 0, "receiver: and back to CAM 2 (after %d ms)", rt);

    /* One of this device's own capture inputs (local_input.c, local_play.c): pindi-sender's shared memory. */
    size_t lsz = LOCAL_DATA + (size_t)1920 * 1080 * 2 * LOCAL_SLOTS;
    int lfd = open(RUN_DIR "/in1.local", O_RDWR | O_CREAT | O_TRUNC, 0644);
    struct local_feed *lf = lfd >= 0 && !ftruncate(lfd, (off_t)lsz)
                                ? mmap(NULL, lsz, PROT_READ | PROT_WRITE, MAP_SHARED, lfd, 0) : MAP_FAILED;
    CHECK(lf != MAP_FAILED, "receiver: a local feed made");
    if (lf != MAP_FAILED) {
        snprintf(lf->name, sizeof lf->name, "Test input");
        lf->w = 1920;
        lf->h = 1080;
        lf->fps_n = 30;
        lf->fps_d = 1;
        lf->fmt = LOCAL_422P;
        lf->slot_size = 1920 * 1080 * 2;
        lf->magic = LOCAL_MAGIC;
        local_on = true;
        pthread_t lw;
        pthread_create(&lw, NULL, local_writer, lf);
        write_file_atomic(CTL_DIR "/out4.source", "stream=Test input\nsource_ip=\nbackup=\n");
        rt = wait_luma(R, 150, 8000);
        CHECK(rt >= 0, "receiver: this device's own input, straight from its shared memory (after %d ms)", rt);
        if (rt < 0)
            print_status(4);
        CHECK(wait_status(4, "state=playing", 2000) >= 0 && status_has(4, "source=this device (Test input)"),
              "receiver: its status says playing this device (Test input)");
        local_on = false;
        pthread_join(lw, NULL);
        rt = wait_status(4, "state=searching", 8000);
        CHECK(rt >= 0, "receiver: the input stopped: searching again (after %d ms)", rt);
        munmap(lf, lsz);
    }
    if (lfd >= 0)
        close(lfd);
    unlink(RUN_DIR "/in1.local");

    /* H.264 over SRT and RTP (srt_play.c, rtp_play.c), from ffmpeg, decoded with libavcodec. */
    if (native_run) {
        write_file_atomic(CTL_DIR "/out4.source", "stream=srt://:9000\nsource_ip=\nbackup=\n");
        usleep(500000);
        ffmpeg_send("mpegts", "srt://127.0.0.1:9000?mode=caller", 6);
        rt = wait_status(4, "state=playing", 15000);
        CHECK(rt >= 0, "receiver: an SRT stream (listening; H.264 in MPEG-TS) playing (after %d ms)", rt);
        if (rt < 0)
            print_status(4);
        CHECK(wait_luma(R, -1, 3000) >= 0, "receiver: its pictures shown");
        rt = wait_status(4, "state=searching", 20000);
        CHECK(rt >= 0, "receiver: the SRT sender stopped: searching again (after %d ms)", rt);

        write_file_atomic(CTL_DIR "/out4.source", "stream=rtp://:5004\nsource_ip=\nbackup=\n");
        usleep(500000);
        ffmpeg_send("rtp", "rtp://127.0.0.1:5004", 12);
        rt = wait_status(4, "state=playing", 15000);
        CHECK(rt >= 0, "receiver: an RTP stream (H.264) playing (after %d ms)", rt);
        if (rt < 0)
            print_status(4);
        CHECK(wait_luma(R, -1, 3000) >= 0, "receiver: its pictures shown");
        write_file_atomic(CTL_DIR "/out4.source", "stream=CAM 2\nsource_ip=\nbackup=\n");
        rt = wait_for(R, 2, 8000);
        CHECK(rt >= 0, "receiver: switched from the RTP stream to CAM 2 (after %d ms)", rt);
    } else {
        printf("info SRT and RTP streams not tested (only natively, on amd64)\n");
    }

    /* Timing of the multiview's drawing. */
    uint64_t c0 = clock_us(CLOCK_MONOTONIC);
    struct mv_view tv = { .w = 480, .h = 270 };
    tv.px = malloc(480 * 270 * 2);
    NDIlib_video_frame_v2_t fr;
    struct frecv dummy = { .bw = NDIlib_recv_bandwidth_lowest };
    for (int i = 0; i < 300; i++) {
        dummy.next = 0;
        f_capture((NDIlib_recv_instance_t)&dummy, &fr, NULL, NULL, 0);
        mv_take(&tv, &fr);
        free(fr.p_data);
    }
    printf("info scaling 640x360 -> 480x270 (with making the test frame): %.0f us each\n",
           (double)(clock_us(CLOCK_MONOTONIC) - c0) / 300);

    running = 0;
    pthread_join(mix.av_thr, NULL);
    pthread_join(mix.mv_thr, NULL);
    pthread_join(rx_thr, NULL);
    if (mix.deck_started)
        pthread_join(mix.deck_thr, NULL);
    if (mix.keys_started)
        pthread_join(mix.keys_thr, NULL);
    for (int i = 0; i < 3; i++)
        ndi_out_stop(&mix.ndi[i]);
    printf("%s: %d failure%s\n", fails ? "FAILED" : "PASSED", fails, fails == 1 ? "" : "s");
    return fails != 0;
}
