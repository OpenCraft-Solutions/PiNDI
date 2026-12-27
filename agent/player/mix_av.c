/* The mixer's program/preview thread. Its steps are in mav_*.c, its state in mav.h. */
#include "mix_av.h"
#include "mav.h"
#include "mix_state.h"

void *mix_av_thread(void *arg)
{
    (void)arg;
    struct mav st, *s = &st;
    if (!mav_init(s))
        return NULL;
    while (running) {
        uint64_t now = now_ms();
        mix_poll();
        mav_read(s, now);
        if (!mav_usable(s)) {
            mav_idle(s, now);
            continue;
        }
        if (mav_ensure_finder(s, now))
            continue;
        mav_assign(s);
        mav_program(s, now);
        mav_preview(s, now);
        mav_tally(s);
        if (mav_connect(s, now))
            continue;
        mav_capture(s, &now);
        mav_fade(s, now);
        mav_overlay(s, now);
        mav_lost(s, now);
        mav_status(s, now);
        mav_behind(s, now);
        mav_stats(s, now);
    }
    mav_cleanup(s);
    return NULL;
}
