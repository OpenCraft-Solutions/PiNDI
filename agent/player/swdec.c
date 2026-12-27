/* Software H.264 decoding with libavcodec, loaded at run time. */
#include "swdec.h"
#include "frame.h"
#include "output.h"

#include <dlfcn.h>

enum { AV_CODEC_H264 = 27, AV_YUV420P = 0, AV_YUV422P = 4, AV_YUVJ420P = 12, AV_YUVJ422P = 13 };

struct av_lib av = { .mu = PTHREAD_MUTEX_INITIALIZER };

bool av_load(void)
{
    pthread_mutex_lock(&av.mu);
    if (!av.tried) {
        av.tried = true;
        static const char *const libs[] = { "libavcodec.so.61", "libavcodec.so.62", "libavcodec.so.60",
                                            "libavcodec.so.59" };
        void *lib = NULL;
        for (size_t i = 0; i < sizeof libs / sizeof *libs && !lib; i++)
            if ((lib = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL)))
                snprintf(av.name, sizeof av.name, "%s", libs[i]);
#define AV_SYM(f, s) (*(void **)&av.f = lib ? dlsym(lib, s) : NULL)
        av.ok = AV_SYM(find_decoder, "avcodec_find_decoder") && AV_SYM(alloc_context, "avcodec_alloc_context3") &&
                AV_SYM(open, "avcodec_open2") && AV_SYM(send_packet, "avcodec_send_packet") &&
                AV_SYM(receive_frame, "avcodec_receive_frame") && AV_SYM(free_context, "avcodec_free_context") &&
                AV_SYM(packet_alloc, "av_packet_alloc") && AV_SYM(packet_free, "av_packet_free") &&
                AV_SYM(frame_alloc, "av_frame_alloc") && AV_SYM(frame_free, "av_frame_free") &&
                AV_SYM(dict_set, "av_dict_set") && AV_SYM(dict_free, "av_dict_free");
#undef AV_SYM
        LOG("video: software H.264 decoding %s%s", av.ok ? "with " : "not available", av.ok ? av.name : "");
    }
    bool ok = av.ok;
    pthread_mutex_unlock(&av.mu);
    return ok;
}

void swdec_close(struct swdec *s)
{
    if (s->ctx)
        av.free_context(&s->ctx);
    if (s->pkt)
        av.packet_free(&s->pkt);
    if (s->frm)
        av.frame_free(&s->frm);
    memset(s, 0, sizeof *s);
}

bool swdec_open(struct output *o, struct swdec *s)
{
    memset(s, 0, sizeof *s);
    if (!av_load())
        return false;
    const void *codec = av.find_decoder(AV_CODEC_H264);
    void *opts = NULL;
    s->ctx = codec ? av.alloc_context(codec) : NULL;
    s->pkt = av.packet_alloc();
    s->frm = av.frame_alloc();
    /* Each picture out as soon as it is decoded: no frame threads (each adds a frame of delay), no
     * reordering (live senders use no B-frames). */
    av.dict_set(&opts, "threads", "auto", 0);
    av.dict_set(&opts, "thread_type", "slice", 0);
    av.dict_set(&opts, "flags", "low_delay", 0);
    bool ok = s->ctx && s->pkt && s->frm && av.open(s->ctx, codec, &opts) == 0;
    av.dict_free(&opts);
    if (!ok) {
        LOG("video: output %d: software H.264 decoder setup failed", o->n);
        swdec_close(s);
        return false;
    }
    LOG("video: output %d: software H.264 decoding (%s)", o->n, av.name);
    return true;
}

/* One picture (Annex B, padded). False if the display can't show the decoded format. */
bool swdec_decode(struct output *o, struct swdec *s, uint8_t *au, size_t len, int64_t sent, uint64_t recv_us)
{
    struct av_packet_head *pk = s->pkt;
    pk->data = au;
    pk->size = (int)len;
    s->fed++;
    if (av.send_packet(s->ctx, s->pkt) < 0)
        return true; /* a damaged picture: the decoder says so and carries on */
    bool shown = true;
    while (av.receive_frame(s->ctx, s->frm) == 0) {
        const struct av_frame_head *f = s->frm;
        bool is420 = f->format == AV_YUV420P || f->format == AV_YUVJ420P;
        if (is420 || f->format == AV_YUV422P || f->format == AV_YUVJ422P)
            shown = post_planar(o, f->data[0], f->data[1], f->data[2], f->linesize[0], f->linesize[1], f->width,
                                f->height, is420, sent, recv_us);
        else
            shown = false; /* 10-bit, 4:4:4... */
        s->decoded++;
    }
    return shown;
}
