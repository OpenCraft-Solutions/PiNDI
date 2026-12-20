/* Driver: Mirabox StreamDock 293. */
#ifndef PLAYER_DECK_MIRABOX_H
#define PLAYER_DECK_MIRABOX_H

#include "common.h"

struct deck;

bool mb_init(struct deck *d);
bool mb_image(struct deck *d, int slot, const uint32_t *px, int n);
bool mb_commit(struct deck *d);
bool mb_keepalive(struct deck *d);
int mb_key(struct deck *d, const uint8_t *in, size_t n, bool *down);
void mb_close(struct deck *d);

#endif
