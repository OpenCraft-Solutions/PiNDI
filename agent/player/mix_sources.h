/* The mixer's sources: finding them, what is known of each. */
#ifndef PLAYER_MIX_SOURCES_H
#define PLAYER_MIX_SOURCES_H

#include "common.h"

#include "swdec.h"

void mix_source_state(bool av, int k, int lvl, const char *vid);
bool mix_unreachable(int k, const char *src, const char *url);
const NDIlib_source_t *mix_find_stream(const NDIlib_source_t *srcs, uint32_t count, const char *want,
                                              const char *ip);
const NDIlib_source_t *mix_find(const NDIlib_source_t *srcs, uint32_t count, int k);
void mix_visible(const NDIlib_source_t *srcs, uint32_t count);
NDIlib_find_instance_t mix_find_create(void);
bool mix_sources_owner(int role);

#endif
