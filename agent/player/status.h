/* Status files: what each output shows, its outputs and sources. */
#ifndef PLAYER_STATUS_H
#define PLAYER_STATUS_H

#include "common.h"

struct output;

void stream_shown(const char *s, char *buf, size_t n);
void status_set(struct output *o, const char *state, const char *source, const char *url, const char *video);
void outputs_publish(void);
void sources_publish(const NDIlib_source_t *srcs, uint32_t count);
bool sources_owner(const struct output *o);

#endif
