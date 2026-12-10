/* Outputs showing the same source: frames decoded once, shown by each. */
#ifndef PLAYER_SHARE_H
#define PLAYER_SHARE_H

#include "common.h"

struct output;

void wake(void);
void ext_release(struct output *owner, int idx);

/* Two frames waiting at this many refreshes in a row is not a burst but a standing backlog (a sender
 * at exactly the display rate never drains it): one frame is skipped, saving a refresh of delay. */
#define BACKLOG_DROP 30

void ready_push(struct output *o, int idx);
void ready_clear(struct output *o);
void ext_clear_ready(struct output *f);
void share_publish(struct output *L, int idx);
void share_release(struct output *o);
void share_leave(struct output *o);
struct output *share_claim(struct output *o, const char *name, const char *url, const char *ip, int bw);
void share_set_lost(struct output *o, bool lost);
void share_forget(struct output *o);
void share_audio(struct output *o, const NDIlib_audio_frame_v3_t *a);

#endif
