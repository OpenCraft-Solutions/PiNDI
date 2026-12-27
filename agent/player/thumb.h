/* Web preview thumbnails and Identify. */
#ifndef PLAYER_THUMB_H
#define PLAYER_THUMB_H

#include "common.h"

void identify_poll(const char *ip);
void *thumb_thread(void *arg);

#endif
