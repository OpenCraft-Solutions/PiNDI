/* Outputs showing the same source: frames decoded once, shown by each. */
#include "share.h"
#include "audio_play.h"
#include "buffer.h"
#include "output.h"

void wake(void)
{
    char c = 1;
    if (write(wake_pipe[1], &c, 1) < 0) { /* pipe full: main thread is awake anyway */ }
}

/* share_mu held: o no longer uses buffer idx of owner. */
void ext_release(struct output *owner, int idx)
{
    if (owner && idx >= 0 && owner->vuse[idx] > 0)
        owner->vuse[idx]--;
}

/* o->lock held: frame idx is complete. Up to two frames wait to be shown, so a frame that arrives
 * right after another (decoders work in bursts) waits one refresh instead of replacing it; with
 * both waiting, the oldest is dropped (at most one refresh of delay). */
void ready_push(struct output *o, int idx)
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
void ready_clear(struct output *o)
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

void ext_clear_ready(struct output *f)
{
    ext_release(f->ext_ready_of, f->ext_ready);
    ext_release(f->ext_ready2_of, f->ext_ready2);
    f->ext_ready = f->ext_ready2 = -1;
    f->ext_ready_of = f->ext_ready2_of = NULL;
}

/* Leader thread: buffer idx of L is its newest frame - make it the next one on its followers too. */
void share_publish(struct output *L, int idx)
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
void share_release(struct output *o)
{
    pthread_mutex_lock(&share_mu);
    share_drop_followers(o);
    pthread_mutex_unlock(&share_mu);
}

/* Receiver thread: stop following. */
void share_leave(struct output *o)
{
    pthread_mutex_lock(&share_mu);
    o->leader = NULL;
    ext_clear_ready(o);
    pthread_mutex_unlock(&share_mu);
}

/* Receiver thread: about to connect to source name (accepted from ip only, "" = any): the output already
 * receiving it (then follow it), or NULL after claiming the source for o (then connect). */
struct output *share_claim(struct output *o, const char *name, const char *url, const char *ip, int bw)
{
    struct output *L = NULL;
    pthread_mutex_lock(&share_mu);
    share_drop_followers(o); /* they followed what o received before */
    for (int i = 0; i < nout && !L; i++)
        if (&outs[i] != o && outs[i].share_bw == bw && !strcmp(outs[i].share_src, name) &&
            !strcmp(outs[i].share_ip, ip) && outs[i].has_uyvy == o->has_uyvy && outs[i].has_nv16 == o->has_nv16 &&
            outs[i].has_nv12 == o->has_nv12 && outs[i].sw == o->sw)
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
void share_set_lost(struct output *o, bool lost)
{
    pthread_mutex_lock(&share_mu);
    o->share_lost = lost;
    pthread_mutex_unlock(&share_mu);
}

/* Main thread: o's buffers go away (display off, reallocation): forget them wherever they are shown,
 * and give back the other outputs' buffers o itself held. */
void share_forget(struct output *o)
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

/* Leader thread: an audio frame for the outputs following o (each plays it with its own settings). */
void share_audio(struct output *o, const NDIlib_audio_frame_v3_t *a)
{
    pthread_mutex_lock(&share_mu);
    for (int i = 0; i < nout; i++)
        if (outs[i].leader == o && strcasecmp(outs[i].audio_s, "off"))
            audio_play(&outs[i], a);
    pthread_mutex_unlock(&share_mu);
}
