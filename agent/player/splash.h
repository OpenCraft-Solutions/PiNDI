/* The splash screen: its text and the Identify picture. */
#ifndef PLAYER_SPLASH_H
#define PLAYER_SPLASH_H

#include "common.h"

struct output;

void splash_update_text(struct output *o, const char *ip, bool force);

#endif
