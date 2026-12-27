/* Tally from a switcher over the network (TSL UMD), for every input. */
#ifndef SENDER_TALLY_NET_H
#define SENDER_TALLY_NET_H

#include "common.h"

struct input;

bool tally_net_start(struct input *ins, int nin);
void tally_net_stop(void);

#endif
