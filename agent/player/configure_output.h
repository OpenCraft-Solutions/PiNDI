/* An output's settings. */
#ifndef PLAYER_CONFIGURE_OUTPUT_H
#define PLAYER_CONFIGURE_OUTPUT_H

#include "common.h"

struct output;

void set_target(struct output *o, const char *stream, const char *source_ip, const char *backup);
void configure_output(struct output *o);

#endif
