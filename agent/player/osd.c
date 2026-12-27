/* The list of sources on the screen while the TV remote changes source. */
#include "osd.h"
#include "output.h"
#include "share.h"
#include "text.h"

/* ------------------------------------------------------------------ source list
 *
 * Next / Previous on the TV remote: up to five source names, the one chosen in the middle, the ones before it
 * above and after it below, fainter further out. The list rolls up or down to each new choice and goes 5 s
 * after the last press. Drawn by a thread of its own into the output's overlay pictures (an output with an
 * overlay of its own shows that instead), straight alpha at OSD_W x OSD_H, scaled to the screen. */

#define OSD_W 960
#define OSD_H 540
#define OSD_MAX 64      /* names kept (RC_MAX_CHANNELS) */
#define OSD_SHOW_MS 5000
#define OSD_FADE_MS 300
#define OSD_ROW 64      /* pixels between rows */
#define OSD_PANEL_W 600

struct osd {
    char names[OSD_MAX][64];
    int n;
    double pos, target; /* where the list is and where it rolls to: indices, not wrapped (target in [0, n)) */
    uint64_t until;     /* shown until (then it fades) */
    bool active, dirty;
};

static struct osd osd_state[MAX_OUT];
static pthread_mutex_t osd_mu = PTHREAD_MUTEX_INITIALIZER; /* before o->lock */
static pthread_cond_t osd_cv = PTHREAD_COND_INITIALIZER;
static bool osd_started;

/* osd_mu held: the list for a new choice. The same list rolls on from where it is, in the direction pressed;
 * a new one starts a step away, so it rolls in. */
static void osd_aim(struct osd *s, const char *names, size_t stride, int n, int cur, int dir, uint64_t now)
{
    if (n > OSD_MAX)
        n = OSD_MAX;
    if (n <= 0 || cur < 0 || cur >= n)
        return;
    bool same = s->active && s->n == n;
    for (int i = 0; i < n && same; i++)
        same = !strncmp(s->names[i], names + (size_t)i * stride, sizeof s->names[i] - 1);
    if (!same) {
        s->n = n;
        for (int i = 0; i < n; i++)
            snprintf(s->names[i], sizeof s->names[i], "%s", names + (size_t)i * stride);
        s->target = cur;
        s->pos = n > 1 ? cur - (dir < 0 ? -1 : 1) : cur;
    } else {
        int at = (int)lround(s->target) % n;
        int delta = ((cur - at) % n + n) % n;
        if (dir < 0 && delta)
            delta -= n;
        s->target += delta;
    }
    s->until = now + OSD_SHOW_MS;
    s->active = s->dirty = true;
}

/* osd_mu held: one step of the roll (dt ms); whether the picture changed. Kept near [0, n). */
static bool osd_roll(struct osd *s, double dt)
{
    if (s->pos == s->target)
        return false;
    s->pos += (s->target - s->pos) * (1 - exp(-dt / 70.0));
    if (fabs(s->target - s->pos) < 0.003)
        s->pos = s->target;
    double k = floor(s->target / s->n) * s->n;
    s->target -= k;
    s->pos -= k;
    return true;
}

/* Over: rgb at alpha a (0..255) onto a straight-alpha pixel. */
static void osd_put(uint32_t *d, uint32_t rgb, unsigned a)
{
    unsigned da = *d >> 24, oa = a + da * (255 - a) / 255;
    if (!oa)
        return;
    uint32_t out = oa << 24;
    for (int sh = 0; sh < 24; sh += 8) {
        unsigned sc = (rgb >> sh) & 255, dc = (*d >> sh) & 255;
        out |= ((sc * a + dc * da * (255 - a) / 255) / oa) << sh;
    }
    *d = out;
}

/* A rectangle with round corners (radius r). */
static void osd_rect(uint32_t *px, int x0, int y0, int w, int h, int r, uint32_t rgb, unsigned a)
{
    for (int y = y0 < 0 ? 0 : y0; y < y0 + h && y < OSD_H; y++)
        for (int x = x0 < 0 ? 0 : x0; x < x0 + w && x < OSD_W; x++) {
            int dx = x < x0 + r ? x0 + r - x : x >= x0 + w - r ? x - (x0 + w - r - 1) : 0;
            int dy = y < y0 + r ? y0 + r - y : y >= y0 + h - r ? y - (y0 + h - r - 1) : 0;
            double out = dx && dy ? sqrt((double)dx * dx + (double)dy * dy) - r : -1; /* past the corner's arc */
            if (out < 0.5)
                osd_put(&px[(size_t)y * OSD_W + x], rgb, out < -0.5 ? a : (unsigned)(a * (0.5 - out)));
        }
}

static void osd_text(FT_Face f, uint32_t *px, int x, int base, const char *s, unsigned a)
{
    while (*s) {
        if (FT_Load_Char(f, utf8_next(&s), FT_LOAD_RENDER))
            continue;
        FT_GlyphSlot g = f->glyph;
        int gx = x + g->bitmap_left, gy = base - g->bitmap_top;
        for (int r = 0; r < (int)g->bitmap.rows; r++) {
            int y = gy + r;
            if (y < 0 || y >= OSD_H)
                continue;
            const uint8_t *row = g->bitmap.buffer + r * g->bitmap.pitch;
            for (int c = 0; c < (int)g->bitmap.width; c++)
                if (row[c] && gx + c >= 0 && gx + c < OSD_W)
                    osd_put(&px[(size_t)y * OSD_W + gx + c], 0xFFFFFF, row[c] * a / 255);
        }
        x += g->advance.x >> 6;
    }
}

/* name, shortened with "…" to fit max pixels. */
static void osd_fit(FT_Face f, const char *name, char *out, size_t size, int max)
{
    snprintf(out, size, "%s", name);
    if (text_width_f(f, out) <= max)
        return;
    size_t len = strlen(out);
    while (len > 0) {
        do
            len--;
        while (len > 0 && ((unsigned char)out[len] & 0xC0) == 0x80); /* whole characters */
        snprintf(out + len, size - len, "\xE2\x80\xA6");
        if (text_width_f(f, out) <= max)
            return;
    }
}

/* The picture of list s, fade 0..1 (going). The middle row is the choice; rows further than two away are not
 * drawn, nor, with fewer than five names, any name twice. */
static void osd_draw(FT_Face f, uint32_t *px, const struct osd *s, double fade)
{
    memset(px, 0, (size_t)OSD_W * OSD_H * 4);
    if (!f || s->n <= 0 || fade <= 0)
        return;
    /* Rows first..last at rest (the middle one 0, the choice); with fewer names, one more above than below. */
    int rows = s->n < 5 ? s->n : 5, first = -(rows / 2), last = first + rows - 1;
    int ph = rows * OSD_ROW + 32, px0 = (OSD_W - OSD_PANEL_W) / 2;
    int py0 = (int)lround(OSD_H / 2 + (first + last) / 2.0 * OSD_ROW) - ph / 2;
    osd_rect(px, px0, py0, OSD_PANEL_W, ph, 24, 0x101418, 0xC0);
    osd_rect(px, px0 + 14, OSD_H / 2 - OSD_ROW / 2 + 4, OSD_PANEL_W - 28, OSD_ROW - 8, 14, 0x2D6CDF, 0xE0);
    /* While it rolls, a name comes in at one end as another goes out at the other: rows names at most. */
    double lo = first - 0.5, hi = last + 0.5;
    for (int i = (int)floor(s->pos + lo); i <= (int)ceil(s->pos + hi); i++) {
        double d = i - s->pos, ad = fabs(d);
        if (d < lo || d >= hi)
            continue;
        double look = ad <= 1 ? 1 - 0.45 * ad : 0.55 - 0.3 * (ad - 1); /* 1, 0.55, 0.25 */
        look = fmax(0, fmin(look, fmin(d - lo, hi - d) * 3));
        int size = (int)lround(ad >= 2 ? 24 : 44 - 12 * fmin(ad, 1) - 8 * fmax(ad - 1, 0));
        FT_Set_Pixel_Sizes(f, 0, (FT_UInt)size);
        char label[sizeof s->names[0] + 4];
        osd_fit(f, s->names[((i % s->n) + s->n) % s->n], label, sizeof label, OSD_PANEL_W - 64);
        int x = (OSD_W - text_width_f(f, label)) / 2, base = (int)lround(OSD_H / 2 + d * OSD_ROW + size * 0.36);
        osd_text(f, px, x, base, label, (unsigned)lround(255 * look));
    }
    if (fade < 1)
        for (size_t p = 0; p < (size_t)OSD_W * OSD_H; p++)
            px[p] = (px[p] & 0xFFFFFF) | (uint32_t)lround((px[p] >> 24) * fade) << 24;
}

/* Straight alpha -> premultiplied (a plane without the Coverage blend mode); 32-bit stores, as overlay_rx.c. */
static void osd_premult(const uint32_t *s, uint32_t *d, int w)
{
    for (int x = 0; x < w; x++) {
        uint32_t p = s[x], a = p >> 24;
        d[x] = a << 24 | (((p >> 16) & 255) * a + 127) / 255 << 16 | (((p >> 8) & 255) * a + 127) / 255 << 8 |
               ((p & 255) * a + 127) / 255;
    }
}

/* The picture into a free overlay buffer, next on screen (as overlay_rx.c's ov_post); false: not now. */
static bool osd_post(struct output *o, const uint32_t *px)
{
    pthread_mutex_lock(&o->lock);
    if (!o->usable || o->ov_broken) {
        pthread_mutex_unlock(&o->lock);
        return true; /* (never will) */
    }
    if (o->ov_pw != OSD_W || o->ov_ph != OSD_H) { /* the main thread makes a pool of this size */
        if (!o->ov_want_realloc || o->ov_ww != OSD_W || o->ov_wh != OSD_H) {
            o->ov_ww = OSD_W;
            o->ov_wh = OSD_H;
            o->ov_want_realloc = true;
        }
        pthread_mutex_unlock(&o->lock);
        wake();
        return false;
    }
    int idx = -1;
    for (int b = 0; b < OV_NBUF && idx < 0; b++)
        if (o->ovstate[b] == B_FREE)
            idx = b;
    if (idx < 0 && o->ov_ready >= 0) {
        idx = o->ov_ready;
        o->ov_ready = -1;
    }
    if (idx < 0) {
        pthread_mutex_unlock(&o->lock);
        return false;
    }
    o->ovstate[idx] = B_WRITING;
    bool premult = o->ov_premult;
    pthread_mutex_unlock(&o->lock);
    struct buf *b = &o->ov[idx];
    for (int y = 0; y < OSD_H; y++) {
        const uint32_t *s = px + (size_t)y * OSD_W;
        uint32_t *d = (uint32_t *)(b->map + (size_t)y * b->pitch);
        if (premult)
            osd_premult(s, d, OSD_W);
        else
            memcpy(d, s, (size_t)OSD_W * 4);
    }
    pthread_mutex_lock(&o->lock);
    bool ok = o->ovstate[idx] == B_WRITING;
    if (ok) {
        if (o->ov_ready >= 0)
            o->ovstate[o->ov_ready] = B_FREE;
        o->ovstate[idx] = B_READY;
        o->ov_ready = idx;
        o->ovaspect[idx] = (double)OSD_W / OSD_H;
        o->ov_on = o->osd_on = true;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
    return ok;
}

/* The list off the screen. */
static void osd_off(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->ov_on = o->osd_on = false;
    if (o->ov_ready >= 0) {
        o->ovstate[o->ov_ready] = B_FREE;
        o->ov_ready = -1;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
}

/* The thread: asleep while no list is up; else about 30 pictures a second while one rolls or fades. */
static void *osd_thread(void *arg)
{
    (void)arg;
    FT_Library lib = NULL;
    FT_Face f = NULL;
    if (FT_Init_FreeType(&lib) ||
        (FT_New_Face(lib, "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0, &f) &&
         FT_New_Face(lib, cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), 0, &f)))
        f = NULL;
    uint32_t *px = malloc((size_t)OSD_W * OSD_H * 4);
    static struct osd copy;
    uint64_t last = now_ms();
    pthread_mutex_lock(&osd_mu);
    while (running && px) {
        bool any = false;
        for (int i = 0; i < MAX_OUT; i++)
            any |= osd_state[i].active;
        if (!any) {
            pthread_cond_wait(&osd_cv, &osd_mu);
            last = now_ms();
            continue;
        }
        uint64_t now = now_ms();
        double dt = (double)(now - last);
        last = now;
        for (int i = 0; i < nout && i < MAX_OUT; i++) {
            struct osd *s = &osd_state[i];
            if (!s->active)
                continue;
            struct output *o = &outs[i];
            if (now >= s->until + OSD_FADE_MS) {
                s->active = false;
                pthread_mutex_unlock(&osd_mu);
                osd_off(o);
                pthread_mutex_lock(&osd_mu);
                continue;
            }
            bool fading = now > s->until;
            if (!osd_roll(s, dt) && !fading && !s->dirty)
                continue;
            s->dirty = false;
            copy = *s;
            pthread_mutex_unlock(&osd_mu);
            osd_draw(f, px, &copy, fading ? 1 - (double)(now - copy.until) / OSD_FADE_MS : 1);
            bool shown = osd_post(o, px);
            pthread_mutex_lock(&osd_mu);
            if (!shown)
                s->dirty = true; /* again next time */
        }
        pthread_mutex_unlock(&osd_mu);
        usleep(33000);
        pthread_mutex_lock(&osd_mu);
    }
    pthread_mutex_unlock(&osd_mu);
    free(px);
    if (f)
        FT_Done_Face(f);
    if (lib)
        FT_Done_FreeType(lib);
    return NULL;
}

void osd_sources(struct output *o, const char *names, size_t stride, int n, int cur, int dir)
{
    /* Not where the overlay plane shows something else: an overlay of its own, the mixer's pictures. */
    if ((!o->ov_plane && !o->ov_soft) || *o->ov_target || o->mix_role != MIX_NONE ||
        __atomic_load_n(&o->ov_broken, __ATOMIC_RELAXED))
        return;
    int i = (int)(o - outs);
    if (i < 0 || i >= MAX_OUT)
        return;
    pthread_mutex_lock(&osd_mu);
    osd_aim(&osd_state[i], names, stride, n, cur, dir, now_ms());
    if (!osd_started) {
        pthread_t t;
        osd_started = !pthread_create(&t, NULL, osd_thread, NULL);
        if (osd_started)
            pthread_detach(t);
        else
            LOG("source list: cannot start its thread");
    }
    pthread_cond_signal(&osd_cv);
    pthread_mutex_unlock(&osd_mu);
}
