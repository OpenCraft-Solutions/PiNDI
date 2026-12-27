/* Finding which codec a source sends. */
#include "codec_probe.h"
#include "device.h"
#include "output.h"

/* Which codec a sender uses (SpeedHQ or NDI|HX) is hidden by the decoding receiver. With the
 * Advanced SDK, a second receiver asking for compressed frames gets them undecoded, and the
 * FourCC names the codec. It connects once per stream, reads one frame and goes away. */
struct codec_probe {
    struct output *o;
    NDIlib_recv_bandwidth_e bandwidth;
    char name[256], url[128];
};

static const char *codec_name(uint32_t cc)
{
    cc &= ~0x80808080u; /* protected variants set the top bit of each byte */
    char c[5] = { (char)toupper(cc & 0xff), (char)toupper(cc >> 8 & 0xff), (char)toupper(cc >> 16 & 0xff),
                  (char)toupper(cc >> 24 & 0xff), 0 };
    if (!strcmp(c, "SHQ0")) return "Full NDI (SpeedHQ 4:2:0)";
    if (!strcmp(c, "SHQ2")) return "Full NDI (SpeedHQ 4:2:2)";
    if (!strcmp(c, "SHQ7")) return "Full NDI (SpeedHQ 4:2:2:4)";
    if (!strcmp(c, "H264") || !strcmp(c, "A264")) return "NDI|HX (H.264)";
    if (!strcmp(c, "HEVC") || !strcmp(c, "AEVC")) return "NDI|HX (HEVC)";
    return NULL; /* uncompressed video (e.g. from the SDK's own decoder) tells nothing */
}

bool codec_is_h264(uint32_t cc)
{
    const char *c = codec_name(cc);
    return c && !strcmp(c, "NDI|HX (H.264)");
}

static void *codec_probe_thread(void *arg)
{
    struct codec_probe *p = arg;
    NDIlib_source_t src = { .p_ndi_name = p->name, .p_url_address = *p->url ? p->url : NULL };
    NDIlib_recv_create_v3_t rc = {
        .source_to_connect_to = src,
        .color_format = (NDIlib_recv_color_format_e)307, /* NDIlib_recv_color_format_compressed_v5 */
        .bandwidth = p->bandwidth,
        .allow_video_fields = false,
        .p_ndi_recv_name = "PiNDI format check",
    };
    NDIlib_recv_instance_t r = ndi->recv_create_v3(&rc);
    const char *codec = NULL;
    /* Its own connection waits for the sender's next keyframe: an HX sender (e.g. NDI Bridge re-encoding)
     * can take several seconds. */
    uint64_t until = now_ms() + 12000;
    while (r && running && !codec && now_ms() < until) {
        NDIlib_video_frame_v2_t v;
        if (ndi->recv_capture_v3(r, &v, NULL, NULL, 500) == NDIlib_frame_type_video) {
            codec = codec_name((uint32_t)v.FourCC);
            if (!codec)
                codec = "";
            ndi->recv_free_video_v2(r, &v);
        }
    }
    if (r)
        ndi->recv_destroy(r);
    if (codec && *codec) {
        char buf[512], path[64];
        snprintf(buf, sizeof buf, "source=%s\ncodec=%s\n", p->name, codec);
        snprintf(path, sizeof path, RUN_DIR "/out%d.codec", p->o->n);
        write_file_atomic(path, buf);
        LOG("ndi: output %d: %s sends %s", p->o->n, p->name, codec);
    }
    pthread_mutex_lock(&p->o->lock);
    if (codec) /* a picture came: the source is checked, even if its format told nothing (no retries) */
        snprintf(p->o->probe_src, sizeof p->o->probe_src, "%s", p->name);
    if (codec && *codec)
        p->o->probe_codec = codec;
    p->o->probing = false;
    pthread_mutex_unlock(&p->o->lock);
    free(p);
    return NULL;
}

/* One check at a time. min_gap_ms: skip it if the last one started more recently than that - the
 * check's own connection to the sender briefly takes the receiver's down when it ends (the NDI library
 * shares it), which would otherwise look like "the sender came back" and start the next one, endlessly,
 * cutting the audio each time. False: skipped for that reason (ask again later). */
bool codec_probe_start(struct output *o, NDIlib_recv_bandwidth_e bandwidth, const char *name,
                              const char *url, uint64_t min_gap_ms)
{
    uint64_t now = now_ms();
    pthread_mutex_lock(&o->lock);
    bool running_now = o->probing, too_soon = !running_now && o->probe_ms && now - o->probe_ms < min_gap_ms;
    if (!running_now && !too_soon) {
        o->probing = true;
        o->probe_ms = now;
        o->probe_codec = NULL;
        o->probe_src[0] = 0; /* only a check that sees a picture marks the source as known (retries) */
    }
    pthread_mutex_unlock(&o->lock);
    if (running_now || too_soon)
        return !too_soon;
    struct codec_probe *p = calloc(1, sizeof *p);
    pthread_t t;
    if (!p) {
        pthread_mutex_lock(&o->lock);
        o->probing = false;
        pthread_mutex_unlock(&o->lock);
        return true;
    }
    p->o = o;
    p->bandwidth = bandwidth;
    snprintf(p->name, sizeof p->name, "%s", name);
    snprintf(p->url, sizeof p->url, "%s", url);
    if (pthread_create(&t, NULL, codec_probe_thread, p) == 0) {
        pthread_detach(t);
    } else {
        free(p);
        pthread_mutex_lock(&o->lock);
        o->probing = false;
        pthread_mutex_unlock(&o->lock);
    }
    return true;
}
