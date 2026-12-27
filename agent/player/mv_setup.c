/* The multiview thread's state from start to end: its displays, canvas, views, font and receivers. */
#include "mv_state.h"
#include "audio_out.h"
#include "mix_sources.h"
#include "uyvy.h"

/* The multiview's receiver r closed, with the picture it holds. */
void mv_rx_close(struct mv_rx *r)
{
    if (r->held)
        ndi->recv_free_video_v2(r->recv, &r->last);
    r->held = false;
    ndi->recv_destroy(r->recv);
    r->recv = NULL;
}

/* PREVIEW and PROGRAM large on top, the sources in two rows of five below. */
static void mv_layout(struct mv *s)
{
    for (int i = 0; i < MV_VIEWS; i++) {
        struct mv_view *v = &s->vw[i];
        v->w = i < 2 ? MV_W / 2 : MV_W / 5;
        v->h = i < 2 ? MV_H / 2 : MV_H / 4;
        v->x = i < 2 ? i * MV_W / 2 : ((i - 2) % 5) * MV_W / 5;
        v->y = i < 2 ? 0 : MV_H / 2 + ((i - 2) / 5) * MV_H / 4;
        v->k = i < 2 ? 0 : i - 1;
        v->px = malloc((size_t)v->w * v->h * 2);
        if (v->px)
            uyvy_fill(v->px, v->w * 2, 0, 0, v->w, v->h, MV_Y_EMPTY, 128, 128);
        v->dirty = true;
    }
}

/* False: nothing for this thread to do, or no memory for it. */
bool mv_init(struct mv *s)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < nout; i++)
        if (!outs[i].disabled && outs[i].mix_role == MIX_MULTIVIEW)
            s->M[s->nm++] = &outs[i];
    s->NM = &mix.ndi[2];
    if (!s->nm && !s->NM->started)
        return false;
    s->cv = malloc((size_t)MV_W * MV_H * 2);
    mv_layout(s);
    bool ok = s->cv != NULL;
    for (int i = 0; i < MV_VIEWS; i++)
        ok &= s->vw[i].px != NULL;
    const char *font = cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
    if (ok && (FT_Init_FreeType(&s->lib) || FT_New_Face(s->lib, font, 0, &s->face))) {
        LOG("mixer: multiview: font not available, no labels");
        s->face = NULL;
    }
    if (s->cv)
        uyvy_fill(s->cv, MV_W * 2, 0, 0, MV_W, MV_H, MV_Y_BLACK, 128, 128);
    s->publish_sources = mix_sources_owner(MIX_MULTIVIEW);
    for (int i = 0; i < s->nm; i++) {
        snprintf(s->M[i]->target, sizeof s->M[i]->target, "Multiview");
        audio_info(s->M[i], "off (multiview)");
    }
    for (int k = 0; k < MIX_SRC; k++)
        s->rx[k].tally = -1;
    return ok;
}

void mv_cleanup(struct mv *s)
{
    for (int k = 0; k < MIX_SRC; k++)
        if (s->rx[k].recv)
            mv_rx_close(&s->rx[k]);
    if (s->find)
        ndi->find_destroy(s->find);
    for (int i = 0; i < MV_VIEWS; i++) {
        free(s->vw[i].px);
        free(s->vw[i].label.a);
        free(s->vw[i].note.a);
    }
    if (s->face)
        FT_Done_Face(s->face);
    if (s->lib)
        FT_Done_FreeType(s->lib);
    free(s->cv);
    free(s->lk);
}
