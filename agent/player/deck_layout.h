/* The keypad's layout and what its keys do. */
#ifndef PLAYER_DECK_LAYOUT_H
#define PLAYER_DECK_LAYOUT_H

#include "common.h"

#include <ft2build.h>
#include FT_FREETYPE_H

/* What a key does. */
enum { DK_NONE, DK_SRC, DK_OVERLAY, DK_CUT, DK_AUTO, DK_BLANK, DK_FREEZE, DK_LOCKED };

/* What a key is set to do: its place in the layout. */
struct deck_key { int kind, k; /* k: DK_SRC: the source */ };

/* What a key shows, and so what it does: drawn again only when this changes. */
struct deck_look {
    int kind, k;     /* k: DK_SRC: the source; DK_AUTO: the crossfade's length (ms) */
    bool live, program, preview, on, dim;
    char label[64];
};

void deck_keys_default(int rows, int cols, struct deck_key *keys);
bool deck_keys_parse(const char *list, int n, struct deck_key *keys);
void deck_keys_text(const struct deck_key *keys, int n, char *out, size_t sz);
void deck_layout(const struct deck_key *keys, int n, struct deck_look *l);
void deck_press(const struct deck_look *l);
void deck_draw(FT_Face f, uint32_t *px, int n, const struct deck_look *l);

#endif
