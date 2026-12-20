/* Compressed sound decoding with libavcodec. */
#include "adec.h"
#include "swdec.h"

void adec_close(struct adec *a)
{
    if (a->ctx)
        av.free_context(&a->ctx);
    if (a->pkt)
        av.packet_free(&a->pkt);
    if (a->frm)
        av.frame_free(&a->frm);
    memset(a, 0, sizeof *a);
}

bool adec_open(struct adec *a)
{
    if (a->tried)
        return a->ctx != NULL;
    a->tried = true;
    if (!av_load())
        return false;
    const void *codec = av.find_decoder(0x15002); /* AV_CODEC_ID_AAC */
    a->ctx = codec ? av.alloc_context(codec) : NULL;
    a->pkt = av.packet_alloc();
    a->frm = av.frame_alloc();
    if (!a->ctx || !a->pkt || !a->frm || av.open(a->ctx, codec, NULL) < 0) {
        adec_close(a);
        a->tried = true;
        return false;
    }
    return true;
}

/* ADTS frames to planar float: frames per channel decoded, *ch and *rate from the headers. */
int adec_decode(struct adec *a, uint8_t *p, size_t n, float *out, size_t cap, int *ch, int *rate)
{
    static const int rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000 };
    size_t got = 0;
    while (n >= 7 && p[0] == 0xff && (p[1] & 0xf6) == 0xf0) {
        size_t fl = (size_t)(p[3] & 3) << 11 | (size_t)p[4] << 3 | p[5] >> 5;
        int ri = p[2] >> 2 & 15, cfg = (p[2] & 1) << 2 | p[3] >> 6;
        if (fl < 7 || fl > n || ri >= 12 || !cfg)
            break;
        int c = cfg == 7 ? 8 : cfg;
        if (got && (c != *ch || rates[ri] != *rate))
            break; /* the format changed: the rest is lost (it hardly ever does) */
        *ch = c;
        *rate = rates[ri];
        struct av_packet_head *pk = a->pkt;
        pk->data = p;
        pk->size = (int)fl;
        if (av.send_packet(a->ctx, a->pkt) >= 0)
            while (av.receive_frame(a->ctx, a->frm) == 0) {
                const struct av_frame_head *f = a->frm;
                if (f->format != 8 /* AV_SAMPLE_FMT_FLTP */)
                    continue;
                size_t k = (size_t)f->nb_samples < cap - got ? (size_t)f->nb_samples : cap - got;
                for (int i = 0; i < c && i < 8; i++)
                    memcpy(out + (size_t)i * cap + got, f->data[i], k * sizeof(float));
                got += k;
            }
        p += fl;
        n -= fl;
    }
    return (int)got;
}
