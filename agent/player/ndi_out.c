/* The mixer's NDI outputs (PROGRAM, PREVIEW, MULTIVIEW). */
#include "ndi_out.h"
#include "mix_state.h"
#include "uyvy.h"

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



/* The mixer thread: is a picture wanted now? */
bool ndi_out_wants(struct ndi_out *o, uint64_t now)
{
    if (!o->started)
        return false;
    if (__atomic_load_n(&o->conns, __ATOMIC_RELAXED) <= 0)
        return now - o->last_put >= 200;
    return !o->max_fps || now - o->last_put >= (uint64_t)(1000 / o->max_fps - 3); /* 60p -> every other one */
}

/* The mixer thread: the buffer to draw the next picture in (1920x1080 UYVY, 3840 bytes a row). */
uint8_t *ndi_out_buf(struct ndi_out *o)
{
    return o->buf[o->spare];
}

/* The mixer thread: the picture in ndi_out_buf is ready, at frame rate n/d. */
void ndi_out_commit(struct ndi_out *o, int n, int d, uint64_t now)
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
void ndi_out_put(struct ndi_out *o, const uint8_t *uyvy, int n, int d, uint64_t now)
{
    memcpy(ndi_out_buf(o), uyvy, NDI_OUT_SZ);
    ndi_out_commit(o, n, d, now);
}

/* Sound (the program's), passed on as received, while someone receives it. */
void ndi_out_audio(struct ndi_out *o, const NDIlib_audio_frame_v3_t *a)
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
void ndi_out_start(struct ndi_out *o)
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

void ndi_out_stop(struct ndi_out *o)
{
    if (!o->started)
        return;
    pthread_join(o->thr, NULL);
    ndi->send_destroy(o->send);
    for (int i = 0; i < 3; i++)
        free(o->buf[i]);
    o->started = false;
}
