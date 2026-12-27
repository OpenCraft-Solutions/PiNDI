/* An output's receiver (receiver.c): its state, and the steps its loop takes (rx_*.c). */
#ifndef PLAYER_RX_H
#define PLAYER_RX_H

#include "common.h"
#include "hwdec.h"
#include "srt_offer.h"

struct output;

struct rx {
    /* Settings, fixed when the thread starts. */
    NDIlib_recv_bandwidth_e bandwidth;
    int frame_timeout; /* many senders (screen capture, static graphics) only send frames on change */
    int stats_ms;
    const char *extra;   /* PINDI_EXTRA_IPS */
    char extra_ips[512]; /* those, and a fixed source IP: discovery asks it directly, so it works across subnets */
    char recv_name[128];
    NDIlib_recv_color_format_e color; /* YUV straight through if the plane can, else RGB from the SDK */
    bool audio_on;
    int transport; /* TR_* */
    bool offer_ok; /* SRT where the sender offers it */

    uint64_t switch_seen, switch_check;

    /* A PiNDI sender's offer of H.264 over SRT. */
    char offer_src[256], offer_url[96];
    uint64_t offer_retry_at, offer_said;
    bool offer_warned;
    int offer_fails; /* in a row: each doubles the wait before the next try (auto: 1 min to 16 min) */
    struct offer_probe probe;

    NDIlib_find_instance_t find;
    NDIlib_recv_instance_t recv;
    uint64_t find_created, last_match, recv_start, last_alive, last_frame;
    bool find_no_ip; /* the finder was made while the device had no IPv4 address */
    uint64_t ip_check;
    uint64_t last_stats, last_sources;
    uint32_t last_count;
    char cur_src[256], cur_url[128], failed_src[256], last_src[256];
    /* The address stream left_src was last found to have moved away from (for 2 min). */
    char left_url[128], left_src[256];
    uint64_t left_at;
    bool got_frame, on_backup;
    uint64_t search_since, primary_check, splash_at;

    /* NDI|HX H.264 through the hardware decoder (see hwdec_*): the receiver then gets compressed frames. */
    struct hwdec hw;
    bool hx_mode;
    char hw_failed[256]; /* the source the hardware decoder failed on: the NDI library decodes it */
    int last_w, last_h;
    uint64_t key_asked;
    int prev_conns;     /* connections to the sender at the last check; -1: none yet */
    bool recheck;       /* the sender reconnected: check its codec once the last check is a minute old */
    uint64_t drop_check; /* when the dropped-frame count was last looked at (0: not yet) */
    int64_t drops_seen;  /* the receiver's dropped video frames then */

    bool following;   /* showing another output's receiver (decode once) */
    bool follow_lost; /* following: the leader has no picture (its share_lost), the splash is up */
    uint64_t codec_copy_at;
    char codec_copied[512]; /* the leader's out<n>.codec as last copied to ours */

    int rtp_probe; /* display in standby, RTP stream: a socket to notice its packets */
};

/* rx_common.c: small steps the others share. */
void rx_init(struct output *o, struct rx *r);
void rx_cleanup(struct output *o, struct rx *r);
void rx_set_extra_ips(struct output *o, struct rx *r);
void rx_new_finder(struct output *o, struct rx *r);
void rx_make_finder(struct rx *r, uint64_t now);
void rx_recv_close(struct output *o, struct rx *r);
void rx_disconnect(struct output *o, struct rx *r);
void rx_audio_reset(struct output *o, struct rx *r);
void rx_wake(struct output *o);
void rx_switched(struct output *o, struct rx *r, int sw, uint64_t now);

/* rx_follow.c */
void rx_follow(struct output *o, struct rx *r, uint64_t now);

/* rx_standby.c */
void rx_standby_switch(struct output *o, struct rx *r, uint64_t now);
void rx_standby(struct output *o, struct rx *r, uint64_t now, bool rtp, bool srt_, uint32_t rtp_group,
                int rtp_port);

/* rx_discover.c */
void rx_no_monitor(struct output *o, struct rx *r, uint64_t now);
void rx_live_switch(struct output *o, struct rx *r, uint64_t now);
void rx_ip_check(struct output *o, struct rx *r, uint64_t now);
bool rx_ensure_finder(struct output *o, struct rx *r, uint64_t now);

/* rx_sources.c */
bool rx_watch_sources(struct output *o, struct rx *r, uint64_t now);
bool rx_backup_return(struct output *o, struct rx *r, uint64_t now);

/* rx_search.c */
void rx_play_stream(struct output *o, struct rx *r, bool rtp);
void rx_search(struct output *o, struct rx *r, uint64_t now);

/* rx_connect.c */
void rx_connect(struct output *o, struct rx *r, uint64_t now, const NDIlib_source_t *pick, bool backup);

/* rx_capture.c */
NDIlib_frame_type_e rx_capture(struct output *o, struct rx *r, uint64_t *now, bool *hx_leave);

/* rx_offer.c */
bool rx_offer(struct output *o, struct rx *r, uint64_t now);

/* rx_hx.c */
bool rx_hx(struct output *o, struct rx *r, uint64_t now, bool hx_leave);

/* rx_health.c */
int rx_health(struct output *o, struct rx *r, uint64_t now);
void rx_stats(struct output *o, struct rx *r, uint64_t now, int conns);
void rx_lost(struct output *o, struct rx *r, uint64_t now, NDIlib_frame_type_e t);

#endif
