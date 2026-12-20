/* JPEG pictures: loading, and fitting the splash image to a screen. */
#ifndef PLAYER_IMAGE_H
#define PLAYER_IMAGE_H

#include "common.h"

/* ------------------------------------------------------------------ splash image */

struct image { int w, h; uint32_t *px; }; /* XRGB8888 */

bool load_jpeg(const char *path, struct image *im);
uint32_t image_bg(const struct image *im);
void trim_edges(struct image *im, uint32_t bg);
void render_fit(uint32_t *dst, int W, int H, const struct image *im);

#endif
