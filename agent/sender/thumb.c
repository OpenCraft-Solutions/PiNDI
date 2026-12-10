/* Web preview thumbnails. */
#include "thumb.h"
#include "capture_mode.h"
#include "input.h"
#include "local_feed.h"

#include <linux/videodev2.h>
#include <turbojpeg.h>

/* ------------------------------------------------------------------ preview */

/* While the web UI asks for it (touches in<n>.thumbreq), in<n>.jpg is made every 2 s from a captured frame: by
 * a decode worker, or by the capture loop while nothing is decoded (no receivers). */
bool thumb_due(struct input *in)
{
    uint64_t now = now_ms(), last = LOAD(in->thumb_ms);
    if (now - last < 2000 ||
        !__atomic_compare_exchange_n(&in->thumb_ms, &last, now, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false; /* not yet, or another worker has it */
    char path[64];
    struct stat st;
    snprintf(path, sizeof path, WEB_RUN "/in%d.thumbreq", in->n);
    return !stat(path, &st) && time(NULL) - st.st_mtime <= 15;
}

void thumb_unlink(int n)
{
    char path[64];
    snprintf(path, sizeof path, RUN_DIR "/in%d.jpg", n);
    unlink(path);
}

/* MJPEG: decoded at the largest of libjpeg-turbo's n/8 sizes up to THUMB_W wide (its own decompressor: the
 * workers' may be busy). Packed 4:2:2: sampled, as BT.709 video range. */
void thumb_frame(struct input *in, const struct mode *m, const uint8_t *src, size_t len)
{
    int tw = THUMB_W, th = (int)((long)THUMB_W * m->h / m->w);
    if (m->fourcc == V4L2_PIX_FMT_MJPEG) {
        int nsf = 0;
        tjscalingfactor *sf = tjGetScalingFactors(&nsf), best = { 0, 0 };
        for (int i = 0; sf && i < nsf; i++)
            if (TJSCALED(m->w, sf[i]) <= THUMB_W && (!best.denom || TJSCALED(m->w, sf[i]) > TJSCALED(m->w, best)))
                best = sf[i];
        if (!best.denom)
            return;
        tw = TJSCALED(m->w, best);
        th = TJSCALED(m->h, best);
    }
    if (th < 16 || th > THUMB_W * 2)
        return;
    uint8_t *rgb = malloc((size_t)tw * th * 3);
    if (!rgb)
        return;
    bool ok;
    if (m->fourcc == V4L2_PIX_FMT_MJPEG) {
        tjhandle dec = tjInitDecompress();
        ok = dec && (!tjDecompress2(dec, src, (unsigned long)len, rgb, tw, tw * 3, th, TJPF_RGB, TJFLAG_FASTDCT) ||
                     tjGetErrorCode(dec) == TJERR_WARNING); /* a damaged frame is still a preview */
        if (dec)
            tjDestroy(dec);
    } else {
        bool uyvy = m->fourcc == V4L2_PIX_FMT_UYVY;
        ok = len >= (size_t)m->bpl * (m->h - 1) + (size_t)m->w * 2;
        for (int y = 0; ok && y < th; y++) {
            const uint8_t *row = src + (size_t)((y * m->h + m->h / 2) / th) * m->bpl;
            for (int x = 0; x < tw; x++) {
                int sx = (x * m->w + m->w / 2) / tw;
                const uint8_t *p = row + (size_t)(sx & ~1) * 2; /* the pair: U Y0 V Y1 or Y0 U Y1 V */
                int Y = uyvy ? p[sx & 1 ? 3 : 1] : p[sx & 1 ? 2 : 0], U = uyvy ? p[0] : p[1], V = uyvy ? p[2] : p[3];
                int c = Y - 16, d = U - 128, e = V - 128;
                int r = (298 * c + 459 * e + 128) >> 8, g = (298 * c - 55 * d - 136 * e + 128) >> 8,
                    b = (298 * c + 541 * d + 128) >> 8;
                uint8_t *o = rgb + ((size_t)y * tw + x) * 3;
                o[0] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
                o[1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
                o[2] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
            }
        }
    }
    tjhandle enc = ok ? tjInitCompress() : NULL;
    unsigned char *jpg = NULL;
    unsigned long jlen = 0;
    if (enc && !tjCompress2(enc, rgb, tw, tw * 3, th, TJPF_RGB, &jpg, &jlen, TJSAMP_420, 75, TJFLAG_FASTDCT)) {
        char path[64], tmp[72];
        snprintf(path, sizeof path, RUN_DIR "/in%d.jpg", in->n);
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            bool written = fwrite(jpg, 1, jlen, f) == jlen;
            if (!fclose(f) && written)
                rename(tmp, path);
            else
                unlink(tmp);
        }
    }
    tjFree(jpg);
    if (enc)
        tjDestroy(enc);
    free(rgb);
}
