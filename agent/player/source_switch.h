/* Stream names, live switching between sources, and the primary output. */
#ifndef PLAYER_SOURCE_SWITCH_H
#define PLAYER_SOURCE_SWITCH_H

#include "common.h"

struct output;

const char *stream_part(const char *name, size_t *len);
bool name_matches(const char *ndi_name, const char *target, const char *alt);
bool url_has_ip(const char *url, const char *ip);
bool url_reachable(const char *url);
const NDIlib_source_t *source_at_ip(const NDIlib_source_t *src, const char *ip);
void url_host(const char *url, char *out, size_t n);

extern uint64_t start_ms;

int switch_poll(struct output *o, uint64_t *seen);
const NDIlib_source_t *find_primary(struct output *o, const NDIlib_source_t *srcs, uint32_t count,
                                           const char *failed_src, const char *left_url);

#endif
