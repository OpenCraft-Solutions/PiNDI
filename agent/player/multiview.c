/* The multiview's thread. Its steps are in mv_setup.c, mv_receive.c, mv_frames.c and mv_draw.c, its state in
 * mv_state.h. */
#include "multiview.h"
#include "mv_state.h"

void *mix_mv_thread(void *arg)
{
    (void)arg;
    struct mv st, *s = &st;
    bool ok = mv_init(s);
    while (running && ok) {
        uint64_t now = now_ms();
        mix_poll();
        pthread_mutex_lock(&mix.lock);
        s->prog = mix.program;
        s->prev = mix.preview;
        s->blank = mix.blank;
        s->ovl = mix.overlay && !mix.blank;
        s->frozen = mix.freeze;
        pthread_mutex_unlock(&mix.lock);
        if (!mv_usable(s)) {
            mv_idle(s, now);
            continue;
        }
        if (!s->was_usable) { /* a monitor came: everything onto the canvas again */
            for (int i = 0; i < MV_VIEWS; i++)
                s->vw[i].sig[0] = 0;
            s->last_post = 0;
            s->was_usable = true;
        }
        if (mv_ensure_finder(s, now) || mv_connect(s, now))
            continue;
        /* The large views: labelled with the preview and program; their pictures are NDI PREVIEW's and PROGRAM's
         * (mix_ndi_video), taken in mv_take_pictures. */
        s->vw[0].k = s->prev;
        s->vw[1].k = s->prog;
        mv_receive(s, now);
        if (now < s->next_tick) {
            usleep(5000);
            continue;
        }
        s->next_tick = now + 1000 / MV_FPS;
        mv_take_pictures(s, now);
        mv_draw(s, now);
    }
    mv_cleanup(s);
    return NULL;
}
