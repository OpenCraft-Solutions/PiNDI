/* The keypad's thread. */
#include "deck_thread.h"
#include "deck.h"
#include "deck_draw.h"
#include "deck_layout.h"
#include "deck_side.h"
#include "mix_state.h"

#include <ft2build.h>
#include FT_FREETYPE_H

/* ---- the keypad thread: finds a keypad (every 2 s while there is none), keeps its keys up to date (side screens
 * every 2 s), acts on its key presses. */

void *mix_deck_thread(void *arg)
{
    (void)arg;
    FT_Library lib = NULL;
    FT_Face f = NULL;
    if (FT_Init_FreeType(&lib) ||
        (FT_New_Face(lib, "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0, &f) &&
         FT_New_Face(lib, cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), 0, &f)))
        f = NULL;
    struct deck d = { .fd = -1 };
    struct deck_look looks[DECK_MAX_SLOTS], shown[DECK_MAX_SLOTS];
    struct deck_side side_shown[DECK_SIDE_STATS];
    bool known[DECK_MAX_SLOTS];
    bool denied_logged = false;
    uint64_t next_scan = 0, alive = 0, side_at = 0;
    while (running) {
        uint64_t now = now_ms();
        if (d.fd < 0) {
            if (now < next_scan) {
                usleep(200000);
                continue;
            }
            next_scan = now + 2000;
            bool denied;
            if (!deck_open(&d, &denied)) {
                if (denied && !denied_logged)
                    LOG("mixer: a keypad is plugged in, but %s is not open to the player (90-pindi-deck.rules)",
                        d.path);
                denied_logged = denied;
                continue;
            }
            const struct deck_driver *drv = d.drv;
            if (drv->rows * drv->cols + drv->side > DECK_MAX_SLOTS || drv->key_px > DECK_MAX_PX ||
                drv->side_px > DECK_MAX_PX || !drv->init(&d)) {
                close(d.fd);
                d.fd = -1;
                continue;
            }
            LOG("mixer: keypad %s on %s", drv->name, d.path);
            memset(known, 0, sizeof known);
            alive = now;
            side_at = 0;
        }
        const struct deck_driver *drv = d.drv;
        int keys = drv->rows * drv->cols;
        bool lost = false;

        /* Key presses. */
        struct pollfd pf = { .fd = d.fd, .events = POLLIN };
        int pr = poll(&pf, 1, 40);
        if (pr > 0 && (pf.revents & (POLLERR | POLLHUP | POLLNVAL)))
            lost = true;
        else if (pr > 0 && (pf.revents & POLLIN)) {
            uint8_t in[1024];
            ssize_t n;
            while ((n = read(d.fd, in, sizeof in)) > 0) {
                bool down = false;
                int slot = drv->key(&d, in, (size_t)n, &down);
                if (slot >= 0 && slot < keys && down && known[slot] && !mix_locked())
                    deck_press(&shown[slot]); /* what the key showed when pressed */
            }
            if (n < 0 && errno != EAGAIN && errno != EINTR)
                lost = true;
        }

        /* The keys whose picture changed. */
        bool sent = false;
        deck_layout(drv->rows, drv->cols, looks);
        for (int slot = 0; slot < keys && !lost; slot++) {
            if (known[slot] && !memcmp(&looks[slot], &shown[slot], sizeof looks[slot]))
                continue;
            deck_draw(f, deck_px, drv->key_px, &looks[slot]);
            if (!drv->image(&d, slot, deck_px, drv->key_px)) {
                lost = true;
                break;
            }
            shown[slot] = looks[slot];
            known[slot] = true;
            sent = true;
        }
        /* The side screens, every 2 s. */
        if (!lost && drv->side && now - side_at >= 2000) {
            struct deck_side side[DECK_SIDE_STATS];
            deck_side_stats(side, now);
            side_at = now;
            for (int i = 0; i < drv->side && i < DECK_SIDE_STATS && !lost; i++) {
                int slot = keys + i;
                if (known[slot] && !memcmp(&side[i], &side_shown[i], sizeof side[i]))
                    continue;
                deck_draw_side(f, deck_px, drv->side_px, &side[i]);
                if (!drv->image(&d, slot, deck_px, drv->side_px)) {
                    lost = true;
                    break;
                }
                side_shown[i] = side[i];
                known[slot] = true;
                sent = true;
            }
        }
        if (!lost && sent && drv->commit)
            lost = !drv->commit(&d);
        if (!lost && drv->keepalive_ms && now - alive >= (uint64_t)drv->keepalive_ms) {
            lost = !drv->keepalive(&d);
            alive = now;
        }
        if (lost) {
            LOG("mixer: keypad on %s gone", d.path);
            close(d.fd);
            d.fd = -1;
            next_scan = now + 1000;
        }
    }
    if (d.fd >= 0) {
        if (d.drv->close)
            d.drv->close(&d);
        close(d.fd);
    }
    if (f)
        FT_Done_Face(f);
    if (lib)
        FT_Done_FreeType(lib);
    return NULL;
}
