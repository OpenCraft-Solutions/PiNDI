/* The keypad's layout and what its keys do. */
#include "deck_layout.h"
#include "deck_draw.h"
#include "mix_state.h"
#include "text.h"

/* ---- the layout */

/* The keys' functions as the settings name them (the web interface's: MIXER_DECK_ACTIONS in web/mixer.py); a source
 * is "src" and its number. */
static const struct { const char *name; int kind; } deck_names[] = {
    { "none", DK_NONE }, { "overlay", DK_OVERLAY }, { "cut", DK_CUT }, { "auto", DK_AUTO }, { "blank", DK_BLANK },
    { "freeze", DK_FREEZE },
};

/* The layout of a keypad not set up otherwise, row by row (keys: rows * cols of them): the controls on the bottom
 * row, the sources in order on the rows above, as many as fit. */
void deck_keys_default(int rows, int cols, struct deck_key *keys)
{
    static const int controls[] = { DK_OVERLAY, DK_CUT, DK_AUTO, DK_BLANK, DK_FREEZE };
    int src_keys = (rows - 1) * cols;
    memset(keys, 0, sizeof(struct deck_key) * (size_t)(rows * cols));
    for (int i = 0; i < MIX_SRC && i < src_keys; i++)
        keys[i] = (struct deck_key){ DK_SRC, i + 1 };
    for (int c = 0; c < cols && c < (int)(sizeof controls / sizeof controls[0]); c++)
        keys[src_keys + c].kind = controls[c];
}

/* A layout from the settings: n functions, separated by commas. False: list has another number of them, or one
 * that doesn't exist (keys is then not to be used). */
bool deck_keys_parse(const char *list, int n, struct deck_key *keys)
{
    const char *p = list;
    for (int i = 0; i < n; i++) {
        size_t len = strcspn(p, ",");
        bool found = false;
        for (size_t a = 0; a < sizeof deck_names / sizeof deck_names[0] && !found; a++)
            if (len == strlen(deck_names[a].name) && !strncasecmp(p, deck_names[a].name, len)) {
                keys[i] = (struct deck_key){ deck_names[a].kind, 0 };
                found = true;
            }
        for (int k = 1; k <= MIX_SRC && !found; k++) {
            char src[8];
            snprintf(src, sizeof src, "src%d", k);
            if (len == strlen(src) && !strncasecmp(p, src, len)) {
                keys[i] = (struct deck_key){ DK_SRC, k };
                found = true;
            }
        }
        p += len;
        if (!found || (*p == ',') != (i < n - 1))
            return false;
        p += *p == ',';
    }
    return true;
}

/* The reverse of deck_keys_parse. */
void deck_keys_text(const struct deck_key *keys, int n, char *out, size_t sz)
{
    size_t at = 0;
    *out = 0;
    for (int i = 0; i < n && at < sz; i++) {
        const char *sep = i ? "," : "";
        if (keys[i].kind == DK_SRC) {
            at += (size_t)snprintf(out + at, sz - at, "%ssrc%d", sep, keys[i].k);
            continue;
        }
        for (size_t a = 0; a < sizeof deck_names / sizeof deck_names[0]; a++)
            if (deck_names[a].kind == keys[i].kind)
                at += (size_t)snprintf(out + at, sz - at, "%s%s", sep, deck_names[a].name);
    }
}

/* What each of a keypad's n keys shows now. */
void deck_layout(const struct deck_key *keys, int n, struct deck_look *l)
{
    memset(l, 0, sizeof(struct deck_look) * (size_t)n);
    pthread_mutex_lock(&mix.lock);
    int prog = mix.program, prev = mix.preview, fade_ms = mix.fade_ms;
    bool ovl = mix.overlay, blank = mix.blank, frozen = mix.freeze;
    bool live[MIX_SRC];
    for (int k = 0; k < MIX_SRC; k++)
        live[k] = (mix.lvl_av[k] > mix.lvl_mv[k] ? mix.lvl_av[k] : mix.lvl_mv[k]) == MS_LIVE;
    pthread_mutex_unlock(&mix.lock);
    for (int i = 0; i < n; i++) {
        struct deck_look *s = &l[i];
        int k = keys[i].k;
        if (keys[i].kind == DK_NONE || (keys[i].kind == DK_SRC && !mix.src[k - 1].set))
            continue; /* dark */
        if (keys[i].kind == DK_SRC) {
            s->kind = DK_SRC;
            s->k = k;
            s->live = live[k - 1];
            s->program = k == prog && !blank;
            s->preview = k == prev && !s->program;
            snprintf(s->label, sizeof s->label, "%s", mix_label(k));
            continue;
        }
        s->kind = mix_locked() ? DK_LOCKED : keys[i].kind;
        s->on = s->kind == DK_OVERLAY ? ovl : s->kind == DK_BLANK ? blank : s->kind == DK_FREEZE && frozen;
        s->dim = s->kind == DK_OVERLAY && !*mix.ovl;
        s->k = s->kind == DK_AUTO ? fade_ms : 0;
    }
}

/* Cut (or crossfade) between program and preview: they swap. */
static void mix_cut(bool fade)
{
    pthread_mutex_lock(&mix.lock);
    int p = mix.program, v = mix.preview;
    pthread_mutex_unlock(&mix.lock);
    mix_set(v, p, -1, -1, -1, fade);
}

/* A key showing l was pressed (a keypad's, or a keyboard's: mix_keys.c). */
void deck_press(const struct deck_look *l)
{
    pthread_mutex_lock(&mix.lock);
    bool g = mix.overlay, b = mix.blank, z = mix.freeze;
    pthread_mutex_unlock(&mix.lock);
    switch (l->kind) {
    case DK_SRC: mix_set(0, l->k, -1, -1, -1, false); break;
    case DK_OVERLAY:
        if (*mix.ovl)
            mix_set(0, 0, !g, -1, -1, false);
        break;
    case DK_CUT: mix_cut(false); break;
    case DK_AUTO: mix_cut(true); break;
    case DK_BLANK: mix_set(0, 0, -1, !b, -1, false); break;
    case DK_FREEZE: mix_set(0, 0, -1, -1, !z, false); break;
    default: break;
    }
}

/* Draw key l, n x n. */
void deck_draw(FT_Face f, uint32_t *px, int n, const struct deck_look *l)
{
    const uint32_t red = 0xe0281e, green = 0x1fb83f, white = 0xffffff, muted = 0x8a9aa8;
    int m = DS(6); /* margin */
    switch (l->kind) {
    case DK_SRC: {
        deck_fill(px, n, 0, 0, n, n, l->live ? 0x1a232d : 0x101418);
        if (l->program || l->preview)
            deck_frame(px, n, DS(7), l->program ? red : green);
        if (f) {
            char num[8];
            snprintf(num, sizeof num, "%d", l->k);
            FT_Set_Pixel_Sizes(f, 0, (FT_UInt)DS(14));
            draw_text_f(f, px, n, n, DS(11), DS(24), num, l->program || l->preview ? white : muted);
            deck_label(f, px, n, l->label, DS(24), DS(10), n - DS(10), DS(55), l->live ? white : 0x707a84);
            if (!l->live)
                deck_line(f, px, n, "no video", DS(11), DS(10), n - DS(10), DS(78), 0xd0a020);
        }
        break;
    }
    case DK_OVERLAY:
        deck_fill(px, n, 0, 0, n, n, l->on ? 0xe0a000 : 0x2a3644);
        if (f)
            deck_label(f, px, n, "OVERLAY", DS(18), m, n - m, DS(47), l->dim ? 0x505a64 : l->on ? 0x000000 : white);
        break;
    case DK_CUT:
        deck_fill(px, n, 0, 0, n, n, 0x8e2c27);
        if (f)
            deck_label(f, px, n, "CUT", DS(28), m, n - m, DS(47), white);
        break;
    case DK_AUTO:
        deck_fill(px, n, 0, 0, n, n, 0x6b3a1e);
        if (f) {
            char t[24];
            snprintf(t, sizeof t, "fade %g s", l->k / 1000.0);
            deck_label(f, px, n, "AUTO", DS(26), m, n - m, DS(40), white);
            deck_line(f, px, n, t, DS(13), m, n - m, DS(70), 0xe8c8b0);
        }
        break;
    case DK_BLANK:
        deck_fill(px, n, 0, 0, n, n, l->on ? 0x000000 : 0x2a3644);
        if (l->on)
            deck_frame(px, n, DS(7), red);
        if (f)
            deck_label(f, px, n, "BLANK", DS(22), DS(8), n - DS(8), DS(47), l->on ? red : white);
        break;
    case DK_LOCKED:
        deck_fill(px, n, 0, 0, n, n, 0x101418);
        if (f)
            deck_label(f, px, n, "LOCKED", DS(20), m, n - m, DS(47), 0xd0a020);
        break;
    case DK_FREEZE:
        deck_fill(px, n, 0, 0, n, n, l->on ? 0xe0c000 : 0x2a3644);
        if (f)
            deck_label(f, px, n, l->on ? "FROZEN" : "FREEZE", DS(20), m, n - m, DS(47), l->on ? 0x000000 : white);
        break;
    default:
        deck_fill(px, n, 0, 0, n, n, 0x000000);
    }
}
