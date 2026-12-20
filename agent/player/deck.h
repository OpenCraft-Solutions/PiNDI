/* Control surfaces (keypads): drivers and opening one. */
#ifndef PLAYER_DECK_H
#define PLAYER_DECK_H

#include "common.h"

/* ------------------------------------------------------------------ mixer: control surfaces (Stream Deck-style keypads)
 *
 * A keypad with a screen in each key runs the mixer while plugged in (PINDI_MIXER_DECK=0: left alone). Three parts:
 *
 * - Drivers (deck_drivers[]): one per keypad model: its USB ID and HID interface, its grid, the size of its key
 *   pictures and side screens, and how to talk to it. Keys are addressed by slot: 0 .. rows * cols - 1 row by row
 *   from the top left as seen from the front, then the side screens top to bottom. Adding a model is adding a
 *   driver (and its USB ID to 90-pindi-deck.rules); nothing else changes.
 * - The layout (deck_layout.c): what each key shows and does, for any grid. It is set for each model on the web
 *   interface's Mixer tab (PINDI_MIXER_DECK_<USB vendor>_<product>: the keys' functions row by row); a model not
 *   set up has the controls on its bottom row (Overlay, CUT, AUTO, BLANK, FREEZE, as many as fit) and the sources in
 *   order on the rows above (a source key sets the preview). Source keys are framed red on program and green on preview, like the multiview; Overlay, BLANK and
 *   FREEZE light up while on. Side screens show the device's state (deck_side_stats).
 * - Drawing (deck_draw, deck_draw_side): pictures of any size, 0xRRGGBB, drawn again only when what they show
 *   changes. Drivers turn them into what their keypad takes.
 *
 * The keypad is found through /sys/class/hidraw, and used through its /dev/hidraw* (open to pindi-media by
 * 90-pindi-deck.rules), so no library is needed. */

#define DECK_MAX_SLOTS 64 /* keys and side screens of the largest keypad supported */
#define DECK_MAX_PX 128   /* the largest picture */

struct deck;

struct deck_driver {
    const char *name;
    uint16_t vid, pid;
    uint16_t usage_page;      /* the HID interface to use: its report descriptor's usage page (0: any) */
    int rows, cols, key_px;   /* the grid of keys, and their pictures' size (square) */
    int side, side_px;        /* screens in a column right of the keys, and their size (0: none) */
    int keepalive_ms;         /* how often keepalive() is needed (0: never) */
    bool (*init)(struct deck *d);                                 /* wake it up, clear it */
    bool (*image)(struct deck *d, int slot, const uint32_t *px, int n); /* a picture for a slot (n x n) */
    bool (*commit)(struct deck *d);                               /* show the pictures sent (NULL: at once) */
    bool (*keepalive)(struct deck *d);
    /* An input report: the slot pressed (or released: *down false), or -1 if it isn't a key. */
    int (*key)(struct deck *d, const uint8_t *in, size_t n, bool *down);
    void (*close)(struct deck *d);                                /* clear it, before letting go */
};

struct deck {
    const struct deck_driver *drv;
    int fd;
    char path[32];
};

unsigned char *deck_jpeg(const uint8_t *rgb, int w, int h, unsigned long *len);
bool deck_open(struct deck *d, bool *denied);
const struct deck_driver *deck_driver_at(size_t i);
bool deck_known(uint16_t vid, uint16_t pid);

#endif
