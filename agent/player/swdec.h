/* Software H.264 decoding with libavcodec, loaded at run time. */
#ifndef PLAYER_SWDEC_H
#define PLAYER_SWDEC_H

#include "common.h"

struct output;

/* FFmpeg's libavcodec, loaded at run time as the NDI Advanced SDK does (no build dependency): only the
 * calls below, and the first fields of AVFrame and AVPacket, which have kept their places since FFmpeg 1. */
struct av_frame_head {
    uint8_t *data[8];
    int linesize[8];
    uint8_t **extended_data;
    int width, height, nb_samples, format;
};
struct av_packet_head { void *buf; int64_t pts, dts; uint8_t *data; int size; };

struct av_lib {
    pthread_mutex_t mu;
    bool tried, ok;
    char name[32];
    const void *(*find_decoder)(int id);
    void *(*alloc_context)(const void *codec);
    int (*open)(void *ctx, const void *codec, void **opts);
    int (*send_packet)(void *ctx, const void *pkt);
    int (*receive_frame)(void *ctx, void *frame);
    void (*free_context)(void **ctx);
    void *(*packet_alloc)(void);
    void (*packet_free)(void **pkt);
    void *(*frame_alloc)(void);
    void (*frame_free)(void **frame);
    int (*dict_set)(void **dict, const char *key, const char *value, int flags);
    void (*dict_free)(void **dict);
};
extern struct av_lib av;

bool av_load(void);

struct swdec { void *ctx, *pkt, *frm; uint64_t decoded, fed; };

void swdec_close(struct swdec *s);
bool swdec_open(struct output *o, struct swdec *s);
bool swdec_decode(struct output *o, struct swdec *s, uint8_t *au, size_t len, int64_t sent, uint64_t recv_us);

#endif
