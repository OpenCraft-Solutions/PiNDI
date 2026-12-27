/* The TV remote's buttons: mappings and actions. */
#ifndef PLAYER_REMOTE_H
#define PLAYER_REMOTE_H

#include "common.h"

#include <linux/cec.h>

struct output;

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
    bool fwd;          /* the button went to the source: its release goes there too */
    uint64_t last_ms;
    unsigned seq;      /* buttons received */
    int key;           /* the last one, -1 = none yet */
    char state[160], shown[640];
};

void rc_load(const struct output *o, struct rc_map *m);
void rc_publish(struct output *o, struct rc_state *r);
void rc_state_set(struct output *o, struct rc_state *r, const char *state);
void rc_receive(struct output *o, struct rc_state *r, const struct rc_map *m, const struct cec_msg *msg);
/* A button from the web interface's remote (out<n>.keys): "44:01" (pressed), "45" (released), as from the TV. */
bool rc_inject(struct output *o, struct rc_state *r, const struct rc_map *m, const char *text);

#endif
